/*
 * CapSure firmware: recorder + HTTP API (docs/api.md v1) + Wi-Fi benchmarks.
 *
 *   camera + PDM mic -> PSRAM queue -> 2 s CAPS1SEG segments on SD,
 *   button / 's' saves the last 60 s as a manifest that protects its segments.
 * New on the recording side:
 *   - every closed segment also gets /caps/idx/XXXXXXXX.idx (one entry per
 *     packet) so the server can build a clip without rescanning the segment
 *   - manifests are written to .tmp and renamed, so a listing never sees half
 *   - writer task moved to core 1 (WRITER_CORE) so Wi-Fi on core 0 can't starve it
 *
 * Radio side (core 0):
 *   port 80   esp_http_server  the real API + /bench/ram + /admin/*
 *   port 8080 Arduino WebServer /ram + /clip?id=   (for the comparison only)
 *
 * Clip bodies are CAPS1 containers synthesized on the fly from the segment
 * files: 32-byte header, then each packet with a 12-byte header and the
 * payload read straight from SD. Exact Content-Length, Range supported.
 */

#include "esp_camera.h"
#include "img_converters.h"
#include "esp_sleep.h"
#include "driver/rtc_io.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include <ESP_I2S.h>
#include "FS.h"
#include "SD.h"
#include "SPI.h"
#include <WiFi.h>
#include <WebServer.h>
#include <esp_wifi.h>
#include <esp_http_server.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <vector>
#include <map>
#include <memory>
#include <algorithm>
#include "capsure_types.h"
#include "live_page.h"

// ------------------------- configuration -------------------------
#define SEG_US        2000000LL        // 2-s segments
#define WINDOW_US     60000000LL       // a clip is whatever was recorded in the 60 s before the press
#define GAP_US        500000LL         // a jump this big between packets is a pause (no table), not footage
#define SAVE_MARGIN   200000LL         // wait until data past T+200 ms is written
#define MAX_UNPROT    34               // rolling buffer: 34 x 2 s = 68 s
#define QUEUE_BYTES   (4 * 1024 * 1024)
#define WBUF_SIZE     (32 * 1024)
#define AUDIO_GAIN    4.0f
// Pin assignments (see the team's pin table)
#define SAVE_PIN      D0               // GPIO1: momentary button to GND, pull-up, LOW = pressed
#define LED_PIN       D4               // GPIO5: recording LED, ON while camera + mic are running
#define WIFI_SW_PIN   D1               // GPIO2: permanently wired to GND, LOW = Wi-Fi ON
#define SHUTDOWN_PIN  D3               // GPIO4: reserved, input from power control (polarity TBD, Clarence)
#define PWR_HOLD_PIN  D5               // GPIO6: reserved, output to power control (polarity TBD, Clarence)
// Both power-control pins are deliberately left unconfigured until the circuit
// and polarity are confirmed: driving PWR_HOLD the wrong way could cut power mid-write.

#define LED_ENABLED         1          // external recording LED is installed
#define WIFI_SWITCH_ENABLED 0          // 0 = ignore D1, AP always on (no strap wired); 1 = D1 to GND turns Wi-Fi on
#define ENABLE_WEB8080      0          // Arduino WebServer on :8080, only for the server comparison (~40 KB RAM)

// ---- pool table detection: >= GREEN_ON_PCT of the frame is green -> table ----
#define DETECT_PERIOD_MS   500         // 2 checks/s; JPEG decoding heats the ESP and detection is advisory
#define GREEN_ON_PCT       10          // spec: at least 10% of the frame
#define GREEN_OFF_PCT      7           // must drop below this to switch off (hysteresis)
#define TABLE_LOST_MS      1000        // no green for longer than this -> stop recording
#define TABLE_GATES_RECORDING 0        // 0 = record all the time; detection is only reported. 0 for testing (12/3): detection was too weak
// What counts as a green pixel, in HSV. Keep the hue range symmetric around 120
// (pure green) and inside 60-180, so it only matches pixels where green is the
// largest channel, and the result does not depend on the decoder's R/B order.
#define GREEN_HUE_MIN      58          // degrees (tuned 11/9 on the color-tuning page); green must
#define GREEN_HUE_MAX      167         //   also be the largest channel, so the effective floor is 60
#define GREEN_SAT_MIN_PCT  16          // rejects grey/white/skin tones with a faint green tint
#define GREEN_VAL_MIN      42          // 0-255; rejects near-black pixels, whose hue is noise

// Blue cloth counts too: our table is a cyan-blue (measured hue ~200, 84% sat
// in a phone photo). The camera shows it less saturated and can shift the hue
// a little, hence the band. The 35% floor keeps out denim and grey-blue shadows.
#define TABLE_BLUE         1           // 0 = green cloth only
#define BLUE_HUE_MIN       165         // degrees; 180 = cyan, 240 = pure blue. The OV2640 renders our
#define BLUE_HUE_MAX       225         //   cyan felt as teal (~172) in warm, dim light, so start below cyan
#define BLUE_SAT_MIN_PCT   25
#define BLUE_VAL_MIN       42

// ---- color correction (tuned 11/9; same math as the color-tuning page and caps2mp4.py) ----
// The OV2640's output has its blacks lifted to ~25-30%, which greys everything
// out. The detector corrects its 80x60 frame with these before the green test,
// so the thresholds above mean the same thing as on the page.
// SENSOR_COLOR 1: the OV2640's own processor corrects color before JPEG
// compression, so recorded frames, the detector, the app and the MP4s all start
// from corrected color. Its controls are coarse (-2..2); tune them live with
// GET /admin/camera?brightness=..&contrast=..&saturation=..&ae=.. and copy the
// values here. SENSOR_COLOR 0: raw sensor output, corrected in software by the
// detector (CC_* below) and by caps2mp4.py.
#define SENSOR_COLOR       1
// Tuned 11/10 in the pool room with /live (dim, warm overhead lights): the
// table reads ~32% table colour. The earlier brightness -2 / gain cap 8x
// crushed this room to near black.
// 12/3: all 0 ("raw"). The +2 values were tuned while a gain bug kept the
// OV5640 at 1x; with gain working they wash the picture out. Raw looked best.
// 12/5: gain ceiling 16x alongside the OV5640 heat fix (was 32x).
#define CAM_BRIGHTNESS     0           // -2..2; 2 is the sensor's maximum
#define CAM_CONTRAST       0
#define CAM_SATURATION     0
#define CAM_AE_LEVEL       0           // AE target bias, not a manual shutter
#define CAM_GAIN_X         16          // gain ceiling: 2, 4, 8, 16, 32, 64 or 128 (more = brighter + noisier).
                                       // 64x (128 on the OV5640) gave grainy frames over 180 KB -> FB-OVF drops
// Sensor clock. 10 MHz brightened 640x480 on the assumption of a ~60 fps
// sensor, but at 1280x720 the OV3660 then only managed ~9 fps (measured 11/10).
// 20 MHz is the full-speed clock. Check "sensor .. fps" in the status line:
// it needs to stay above ~26 for us to keep 24.
#define CAM_XCLK_HZ        20000000
// Frame-rate controls. Tune them live on /live (Speed section), then copy the
// block it prints here. 0 = keep the camera driver's own value. OV5640 only,
// except CAM_JPEG_Q. Sweep 11/23 (pool room): 20 MHz, x240, HTS 2200 gave
// 32.7 sensor fps, vs 14.6 with the driver's 2644-clock lines.
#define CAM_PLL_MUL        168         // sensor PLL multiplier; driver: 200. Higher = faster sensor clock = more fps but
                                       // more heat. 240 gave 33 fps, but a hot OV5640 glows bright on one side of the
                                       // frame. 168 keeps a little margin above 24 fps while reducing heat.
#define CAM_PCLK_DIV       0           // pixel-clock divider; driver: 4. Lower = faster output to the ESP
#define CAM_MAX_EXP        680         // four 1/120 s bands; fits inside the 744-line frame
#define CAM_HTS            2200        // line length in sensor clocks; driver: 2644 at 1280x720. Shorter lines = shorter
                                       // frames = more fps at the same clock (Linux's OV5640 driver uses 1892 for 720p30)
#define CAM_VTS            0           // frame length in lines; 0 = driver's 744 at 1280x720. Longer frames give exposure
                                       // more time but fewer fps; max exposure follows it (VTS - 8) unless CAM_MAX_EXP is
                                       // set. With the 60 Hz filter on, exposure moves in 1/120 s steps, so 4 steps
                                       // (33 ms) is the most that fits under 24 fps. Rather than a fast clock plus long
                                       // frames (hot), we slow the clock while retaining margin for 24 fps.
// Thermal throttle. A hot OV5640 adds a bright glow on one side of the image.
// The camera has no thermometer we can read, so the ESP32-S3's own die
// temperature (same board, same heat) is the proxy. Above THERM_HOT_C the
// sensor clock drops to THERM_PLL_MUL (~24-25 fps, cooler) and Wi-Fi transmit
// power drops; below THERM_COOL_C it goes back. Watch "chip temp" on /live and
// in the serial status line, and tune these to where the glow appears.
#define THERM_HOT_C        62
#define THERM_COOL_C       56
#define THERM_PLL_MUL      160
#define CAM_BAND           60          // flicker filter: 60 = US mains lights, 50, -1 = off, 0 = driver (50 Hz).
                                       // Its step is worked out from the line time, so it stays right after clock changes.
#define CAM_JPEG_Q         12          // JPEG quality 8..30: lower = sharper but bigger frames
#define CC_EV              0.05f       // exposure, stops
#define CC_TEMP            0.15f       // + warmer
#define CC_TINT            0.20f       // + magenta (frames lean green)
#define CC_BLACK           0.23f       // black point
#define CC_WHITE           0.99f       // white point
#define CC_CONTRAST        1.10f
#define CC_GAMMA           1.15f       // > 1 lifts midtones
#define CC_SAT             1.55f
#define WRITER_CORE   1                // was 0 in sdwriteandviewtest
#define SD_MAX_FILES  10               // open files at once (default 5). Each slot costs ~4 KB of internal RAM:
                                       // recorder 1 + download workers 4 + indexing/thumb/ack/sum 2-3

#define TARGET_FPS    24               // design choice; the sensor free-runs at ~60 at VGA
// Orientation depends on the module, so it's picked by the sensor found at
// boot. Toggle live on /live (Flip / Mirror) and copy the values back.
#define CAM_VFLIP     0                // OV5640 (12/3, set on /live)
#define CAM_HMIRROR   1
#define CAM_VFLIP_OV3660    1          // OV3660: known good from November
#define CAM_HMIRROR_OV3660  0
// Recording resolution. OV3660 on our board (max 2048x1536). 1280x720 JPEGs
// are ~3x the size of 640x480 ones (~1.7 MB/s at 24 fps): fine for the SD
// card, slower to transfer. Keep CLIP_W/CLIP_H in step with CAM_FRAMESIZE.
#define CAM_FRAMESIZE FRAMESIZE_VGA    // lower SD write load while testing card stability
#define CLIP_W        640
#define CLIP_H        480
#define AUDIO_RATE    16000

const char *AP_SSID = "CapSure-1234";
const char *AP_PASS = "capsure123";
#define AP_CHANNEL_DEFAULT 6


enum : uint8_t { PKT_JPEG = 1, PKT_PCM = 2 };


// ------------------------- shared state -------------------------
I2SClass i2s;
QueueHandle_t pktQ;
portMUX_TYPE qMux = portMUX_INITIALIZER_UNLOCKED, saveMux = portMUX_INITIALIZER_UNLOCKED;
volatile size_t queuedBytes = 0, peakQueued = 0;
volatile uint32_t sensorFrames = 0;      // every frame the camera delivered, kept or not
volatile uint32_t dropped = 0, framesCaptured = 0, audioBlocks = 0, worstWrite = 0, writeErrors = 0, writeRetries = 0;
volatile int unprotCount = 0;
volatile bool listReq = false;
volatile int64_t btnT = 0; volatile bool btnFlag = false;
volatile uint32_t btnIrqs = 0; volatile bool btnDebug = false;

int64_t pendingT[8]; int nPending = 0;

// wall clock, set by POST /api/time
volatile bool clockSet = false;
volatile int64_t clockOffsetMs = 0;    // unix_ms - esp_timer_get_time()/1000
uint32_t bootId = 0;
volatile bool bufferHealthy = true;
volatile int ledFeedback = 0;            // blinks to show on the LED (1 = press seen, 3 = nothing saved)

// The wall clock survives deep sleep ('x'): the ESP32's RTC keeps counting,
// and this flag lives in RTC memory. It does not survive losing power.
// Set once the phone has given us the time. RTC_NOINIT survives every reset
// that keeps power (crash, watchdog, re-upload, deep sleep); a cold power-on
// leaves it random, hence the magic value instead of a bool.
#define RTC_CLOCK_MAGIC 0xC10CC10Cu
RTC_NOINIT_ATTR uint32_t rtcClockMagic;

// safe shutdown ('x'): capture stops, writer drains and closes, then deep sleep
volatile bool captureStop = false, writerStop = false, writerDone = false;

// table detection: detector asks, camera task copies the next frame
volatile bool detWant = false;
SemaphoreHandle_t detReady;
uint8_t *detBuf = nullptr; volatile size_t detLen = 0;
volatile bool tableDetected = false;
volatile uint32_t greenPermille = 0;    // last check, tenths of a percent
volatile uint32_t detectMs = 0, detectChecks = 0;
volatile bool detVerbose = false;
volatile bool detEnabled = true;          // 'd' on serial toggles it
// Live camera tuning (/admin/camera). sensorColor decides whether the detector
// still corrects in software and what the clip manifest records.
volatile bool sensorColor = SENSOR_COLOR;
int camBrightness = CAM_BRIGHTNESS, camContrast = CAM_CONTRAST, camSaturation = CAM_SATURATION, camAe = CAM_AE_LEVEL;
int camGainX = CAM_GAIN_X;
int camVflip = CAM_VFLIP, camHmirror = CAM_HMIRROR;
// frame-rate settings (see CAM_PLL_MUL above) and what they achieve
int camXclkMhz = CAM_XCLK_HZ / 1000000, camPllMul = CAM_PLL_MUL, camPclkDiv = CAM_PCLK_DIV;
int camHts = CAM_HTS, camVts = CAM_VTS;
volatile int thermalLevel = 0;                     // 1 = throttled for heat (see THERM_HOT_C)
volatile float chipTempC = 0;
volatile int32_t detEdgeGlow = 0;                  // mean luma of the left quarter minus the right quarter
// Heat test: put the sensor in standby to cool, then wake it for one snapshot,
// to tell heat glow/streaks from other causes. Serial c/p/r or /live buttons.
#define SNAP_SLOTS      3
#define SNAP_SETTLE_MS  1500                       // after waking, let auto-exposure settle before the shot
struct Snap { uint8_t *buf; size_t len; uint32_t id; bool cooled; uint32_t standbySec; float tempC;
              float gainX; int expo; int luma; int glow; uint32_t atMs; };
Snap snaps[SNAP_SLOTS];
uint32_t snapCount = 0;                            // snapshots finished; newest is in slot (snapCount-1) % SNAP_SLOTS
volatile bool camStandby = false;                  // sensor powered down, camera task idle
volatile int64_t snapAfterUs = -1;                 // >= 0: copy the first frame taken at or after this time
volatile int snapSlot = 0; volatile bool snapDone = false;
bool snapCooled = false; uint32_t snapStandbySec = 0; float snapTempC = 0;
uint32_t standbySinceMs = 0;
uint8_t *snap565 = nullptr;
void camCool(); void takeSnapshot(); void camResume();
int camMaxExp = CAM_MAX_EXP, camBand = CAM_BAND, camJpegQ = CAM_JPEG_Q;
bool isOV5640 = false;
bool hasStandby = false;                           // OV5640/OV3660: software standby via 0x3008 (heat test)
void applySpeed();
volatile float rateSensorFps = 0, rateRecFps = 0, rateFrameKB = 0;   // over the last second
volatile uint32_t detContrast = 0, detClipPm = 0, detDarkPm = 0;  // luma std dev; per mille >= 250 / <= 8
volatile uint32_t detLuma = 0;                                        // mean brightness 0..255 of the last detector frame
// Footage is only kept while the table is in view. Starts off: nothing is
// recorded until the first green frame.
volatile bool recordingActive = !TABLE_GATES_RECORDING;
volatile int64_t detFrameTs = 0;          // capture time of the frame the detector is checking
volatile int64_t lastGreenTs = 0;         // capture time of the last frame that had the table
volatile uint32_t storageFreeMb = 0, storageTotalMb = 0;

// writer-only state
std::vector<SegInfo> segs;              // closed segments, oldest first
File segFile; bool segOpen = false;
SegInfo cur; uint32_t curPackets = 0;
std::vector<SegPkt> curIdx;
uint8_t *wbuf; size_t wlen = 0;
uint32_t nextSegId = 1, nextClipId = 1;

QueueHandle_t cmdQ;                     // HTTP -> writer commands (clip delete)

// preview: HTTP asks, camera task copies the next frame
volatile bool previewWant = false;
SemaphoreHandle_t previewReady;
uint8_t *previewBuf = nullptr; volatile size_t previewLen = 0;
#define PREVIEW_MAX (256 * 1024)

int64_t nowUnixMs() { return clockSet ? clockOffsetMs + esp_timer_get_time() / 1000 : 0; }

// ------------------------- CRC32 (zlib-compatible) -------------------------
static uint32_t crcTab[256];
void crcInit() {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320 ^ (c >> 1) : c >> 1;
    crcTab[i] = c;
  }
}
uint32_t crcUpdate(uint32_t crc, const uint8_t *p, size_t n) {
  crc = ~crc;
  while (n--) crc = crcTab[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

// ------------------------- paths -------------------------
String segPath(uint32_t id) { char b[40]; snprintf(b, sizeof b, "/caps/seg/%08lu.cap", (unsigned long)id); return String(b); }
String idxPath(uint32_t id) { char b[40]; snprintf(b, sizeof b, "/caps/idx/%08lu.idx", (unsigned long)id); return String(b); }
String clipPath(uint32_t id, const char *ext) { char b[48]; snprintf(b, sizeof b, "/caps/clips/clip_%04lu.%s", (unsigned long)id, ext); return String(b); }

// tiny JSON helpers for our own manifests (no ArduinoJson dependency)
long long jnum(const String &s, const char *key, long long def) {
  String k = String("\"") + key + "\"";
  int i = s.indexOf(k); if (i < 0) return def;
  i = s.indexOf(':', i); if (i < 0) return def;
  return atoll(s.c_str() + i + 1);
}
std::vector<uint32_t> manifestSegIds(const String &txt) {
  std::vector<uint32_t> ids;
  for (int i = txt.indexOf("\"id\": "); i >= 0; i = txt.indexOf("\"id\": ", i + 1))
    ids.push_back(txt.substring(i + 6).toInt());
  return ids;
}

// ------------------------- capture side -------------------------
bool pushPacket(uint8_t type, int64_t ts, const uint8_t *src, uint32_t len) {
  size_t total = sizeof(Packet) + len;
  portENTER_CRITICAL(&qMux);
  bool ok = queuedBytes + total <= QUEUE_BYTES;
  if (ok) { queuedBytes += total; if (queuedBytes > peakQueued) peakQueued = queuedBytes; }
  portEXIT_CRITICAL(&qMux);
  if (!ok) { dropped++; return false; }

  Packet *p = (Packet *)ps_malloc(total);
  if (p) {
    p->h.type = type; memset(p->h.rsv, 0, 3); p->h.ts = ts; p->h.len = len;
    memcpy(p->data, src, len);
    if (xQueueSend(pktQ, &p, 0) == pdTRUE) return true;
    free(p);
  }
  portENTER_CRITICAL(&qMux); queuedBytes -= total; portEXIT_CRITICAL(&qMux);
  dropped++;
  return false;
}

void cameraTask(void *) {
  for (;;) {
    if (captureStop) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    if (camStandby) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }    // heat test: sensor is off
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) continue;
    sensorFrames++;
    int64_t now = esp_timer_get_time();
    int64_t ts = (int64_t)fb->timestamp.tv_sec * 1000000LL + fb->timestamp.tv_usec;
    if (ts <= 0 || ts > now || now - ts > 500000) ts = now;
    {                                                        // rolling 1 s rates for /admin/speed
      static int64_t w0 = 0; static uint32_t wn = 0, wRec0 = 0; static uint64_t wBytes = 0;
      if (!w0) { w0 = now; wRec0 = framesCaptured; }
      wn++; wBytes += fb->len;
      if (now - w0 >= 1000000) {
        float sec = (now - w0) / 1e6f;
        rateSensorFps = wn / sec; rateRecFps = (framesCaptured - wRec0) / sec; rateFrameKB = wBytes / 1024.0f / wn;
        w0 = now; wn = 0; wBytes = 0; wRec0 = framesCaptured;
      }
    }

    if (snapAfterUs >= 0 && ts >= snapAfterUs && !snapDone && fb->len <= PREVIEW_MAX && snaps[snapSlot].buf) {
      memcpy(snaps[snapSlot].buf, fb->buf, fb->len);        // heat-test snapshot
      snaps[snapSlot].len = fb->len;
      snapAfterUs = -1; snapDone = true;
    }
    if (previewWant && previewBuf && fb->len <= PREVIEW_MAX) {   // preview may use any frame
      memcpy(previewBuf, fb->buf, fb->len);
      previewLen = fb->len;
      previewWant = false;
      xSemaphoreGive(previewReady);
    }
    if (detWant && detBuf && fb->len <= PREVIEW_MAX) {           // so does the table detector
      memcpy(detBuf, fb->buf, fb->len);
      detLen = fb->len;
      detFrameTs = ts;
      detWant = false;
      xSemaphoreGive(detReady);
    }

    // Keep frames on a 24 fps schedule. A plain "at least 41.7 ms apart" rule
    // would give 20 fps from a 60 fps sensor (every 3rd frame), so track when
    // the next frame is due and accept one that lands within half a sensor
    // frame of it.
    if (!recordingActive) { esp_camera_fb_return(fb); continue; }   // no table: not recorded

    static int64_t nextDue = 0;
    const int64_t period = 1000000 / TARGET_FPS;
    if (ts + 8000 < nextDue) { esp_camera_fb_return(fb); continue; }
    nextDue += period;
    if (ts - nextDue > period) nextDue = ts + period;          // resync after a stall

    pushPacket(PKT_JPEG, ts, fb->buf, fb->len);
    framesCaptured++;
    esp_camera_fb_return(fb);
  }
}

void audioTask(void *) {
  int16_t raw[320], out[320];                              // 20 ms at 16 kHz
  int64_t anchorTs = -1;
  uint64_t samples = 0;
  float hpX = 0, hpY = 0;
  const float a = 0.9695f;                                  // ~80 Hz high-pass

  for (;;) {
    if (captureStop) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
    size_t n = i2s.readBytes((char *)raw, sizeof(raw)) / 2;
    if (!n) continue;
    int64_t now = esp_timer_get_time();
    int64_t ts = anchorTs + (int64_t)(samples * 1000000ULL / AUDIO_RATE);
    if (anchorTs < 0 || llabs((ts + (int64_t)n * 1000000 / AUDIO_RATE) - now) > 40000) {
      anchorTs = now - (int64_t)n * 1000000 / AUDIO_RATE;
      samples = 0;
      ts = anchorTs;
    }
    for (size_t i = 0; i < n; i++) {
      float x = raw[i];
      float y = a * (hpY + x - hpX);
      hpX = x; hpY = y;
      float v = y * AUDIO_GAIN;
      if (v > 32767.f) v = 32767.f;
      if (v < -32768.f) v = -32768.f;
      out[i] = (int16_t)v;
    }
    samples += n;
    if (!recordingActive) continue;                          // no table: not recorded
    pushPacket(PKT_PCM, ts, (uint8_t *)out, n * 2);
    audioBlocks++;
  }
}

// ------------------------- table detection -------------------------
// Integer HSV test. Only pixels whose largest channel is green can have a hue
// in 60-180, so check that first; then hue = 120 + 60 * (b - r) / (max - min).
// Does this pixel look like table cloth? Green (GREEN_*) or, with TABLE_BLUE,
// blue (BLUE_*). Hue, saturation and brightness as in HSV.
static inline bool isTableColor(uint8_t r, uint8_t g, uint8_t b) {
  int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
  int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
  int d = mx - mn;
  if (d == 0) return false;
  float h;                                                           // 0..360
  if (mx == r)      h = 60.0f * ((int)g - (int)b) / d;
  else if (mx == g) h = 60.0f * ((int)b - (int)r) / d + 120.0f;
  else              h = 60.0f * ((int)r - (int)g) / d + 240.0f;
  if (h < 0) h += 360.0f;
  int satPct = d * 100 / mx;
  if (mx >= GREEN_VAL_MIN && satPct >= GREEN_SAT_MIN_PCT && h >= GREEN_HUE_MIN && h <= GREEN_HUE_MAX)
    return true;
  if (TABLE_BLUE && mx >= BLUE_VAL_MIN && satPct >= BLUE_SAT_MIN_PCT && h >= BLUE_HUE_MIN && h <= BLUE_HUE_MAX)
    return true;
  return false;
}

// jpg2rgb565 output byte order differs between esp32-camera versions;
// calibrateDecoder() measures it at boot.
bool rgb565HighByteFirst = true;
uint8_t *det565 = nullptr;
#define DET_W (CLIP_W / 8)
#define DET_H (CLIP_H / 8)

// Exposure + white balance, then levels, then contrast/gamma on luma and
// saturation on chroma. Matches the page and the ffmpeg chain in caps2mp4.py.
static float ccLut[1024];
void ccInit() {
  for (int i = 0; i < 1024; i++) {
    float y = (i / 1023.0f - 0.5f) * CC_CONTRAST + 0.5f;
    ccLut[i] = powf(y < 0 ? 0 : y > 1 ? 1 : y, 1.0f / CC_GAMMA);
  }
}
static inline uint8_t cc8(float v) { v *= 255.0f; return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f); }
static inline void colorCorrect(uint8_t &r8, uint8_t &g8, uint8_t &b8) {
  static const float g = powf(2.0f, CC_EV);
  static const float gr = g * (1 + 0.1f * CC_TEMP), gg = g * (1 - 0.1f * CC_TINT), gb = g * (1 - 0.1f * CC_TEMP);
  static const float span = CC_WHITE - CC_BLACK;
  auto lv = [](float v) { v = (v > 1 ? 1 : v) - CC_BLACK; v /= span; return v < 0 ? 0.0f : v > 1 ? 1.0f : v; };
  float r = lv(r8 / 255.0f * gr), gn = lv(g8 / 255.0f * gg), b = lv(b8 / 255.0f * gb);
  float Y = 0.299f * r + 0.587f * gn + 0.114f * b;
  float U = (b - Y) * CC_SAT, V = (r - Y) * CC_SAT;
  float Y2 = ccLut[(int)(Y * 1023.0f + 0.5f)];
  float R = Y2 + V, B = Y2 + U, G = (Y2 - 0.299f * R - 0.114f * B) / 0.587f;
  r8 = cc8(R); g8 = cc8(G); b8 = cc8(B);
}

static inline void unpack565(const uint8_t *p, uint8_t &r, uint8_t &g, uint8_t &b) {
  uint16_t v = rgb565HighByteFirst ? (uint16_t)(p[0] << 8 | p[1]) : (uint16_t)(p[1] << 8 | p[0]);
  uint8_t r5 = v >> 11, g6 = (v >> 5) & 0x3F, b5 = v & 0x1F;
  r = (r5 << 3) | (r5 >> 2); g = (g6 << 2) | (g6 >> 4); b = (b5 << 3) | (b5 >> 2);
}

// Encode a solid green 16x16 image, decode it, and see which byte order gives
// back green. Pure green has R = B = 0, so it reads the same whether the
// encoder expects RGB or BGR.
bool calibrateDecoder() {
  const int W = 16, H = 16;
  uint8_t *rgb = (uint8_t *)malloc(W * H * 3), *jpg = nullptr;
  uint8_t out[W * H * 2];
  size_t jl = 0;
  if (!rgb) return false;
  for (int i = 0; i < W * H; i++) { rgb[3 * i] = 0; rgb[3 * i + 1] = 255; rgb[3 * i + 2] = 0; }
  bool ok = fmt2jpg(rgb, W * H * 3, W, H, PIXFORMAT_RGB888, 90, &jpg, &jl);
  free(rgb);
  if (!ok) { Serial.println("detect: calibration encode failed; assuming high byte first"); return false; }
  ok = JPG_TO_565(jpg, jl, out, 0);                                    // scale 0 = full size
  free(jpg);
  if (!ok) { Serial.println("detect: calibration decode failed; assuming high byte first"); return false; }
  const uint8_t *px = out + (8 * W + 8) * 2;                           // middle pixel
  uint16_t hi = px[0] << 8 | px[1], lo = px[1] << 8 | px[0];
  int gHi = (hi >> 5) & 0x3F, gLo = (lo >> 5) & 0x3F;
  rgb565HighByteFirst = gHi >= gLo;
  Serial.printf("detect: decoder outputs RGB565 %s (green test pixel bytes %02x %02x)\n",
                rgb565HighByteFirst ? "high byte first" : "low byte first", px[0], px[1]);
  return true;
}

// Turn recording (and the optional LED) on or off. Only the detector and the
// 'd' command call this.
void setRecording(bool on, const char *why) {
  if (recordingActive == on) return;
  recordingActive = on;
  if (LED_ENABLED) digitalWrite(LED_PIN, on ? HIGH : LOW);
  Serial.printf(">>> %s: %s\n", on ? "RECORDING" : "PAUSED", why);
}

void detectTask(void *) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(DETECT_PERIOD_MS));
    if (captureStop || !detEnabled) continue;
    xSemaphoreTake(detReady, 0);
    detWant = true;
    if (xSemaphoreTake(detReady, pdMS_TO_TICKS(1000)) != pdTRUE) { detWant = false; continue; }

    int64_t t0 = esp_timer_get_time();
    bool ok = JPG_TO_565(detBuf, detLen, det565, 3);                  // scale 3 = 1/8: 640x480 -> 80x60
    struct { uint32_t green, total; } c = {0, 0};
    uint32_t lumaSum = 0, clip = 0, dark = 0, leftSum = 0, rightSum = 0, sideN = 0; uint64_t lumaSq = 0;
    if (ok) {
      uint8_t r, g, b;
      for (int i = 0; i < DET_W * DET_H; i++) {
        unpack565(det565 + 2 * i, r, g, b);
        if (!sensorColor) colorCorrect(r, g, b);             // sensor already did it otherwise
        if (isTableColor(r, g, b)) c.green++;            // 'green' = table cloth, green or blue
        uint32_t y = (r * 77 + g * 150 + b * 29) >> 8;
        lumaSum += y; lumaSq += y * y;
        if (y >= 250) clip++; else if (y <= 8) dark++;
        int col = i % DET_W;
        if (col < DET_W / 4) { leftSum += y; sideN++; } else if (col >= DET_W - DET_W / 4) rightSum += y;
        c.total++;
      }
    }
    detectMs = (esp_timer_get_time() - t0) / 1000;
    if (!ok || !c.total) { if (detVerbose) Serial.println("detect: JPEG decode failed"); continue; }

    uint32_t pm = c.green * 1000 / c.total;
    detLuma = lumaSum / c.total;
    {
      float m = (float)lumaSum / c.total, var = (float)lumaSq / c.total - m * m;
      detContrast = (uint32_t)sqrtf(var > 0 ? var : 0);
      detClipPm = clip * 1000 / c.total; detDarkPm = dark * 1000 / c.total;
      if (sideN) detEdgeGlow = (int32_t)(leftSum / sideN) - (int32_t)(rightSum / sideN);
    }
    greenPermille = pm;
    detectChecks++;
    // Hysteresis: 10% to switch on, but once on, 7% is enough to count as
    // "still the table" (so a shadow or a player leaning in doesn't stop it).
    int64_t ft = detFrameTs;
    bool green = pm >= (tableDetected ? GREEN_OFF_PCT : GREEN_ON_PCT) * 10;
    if (green) lastGreenTs = ft;
    if (!tableDetected && green) {
      tableDetected = true;                                  // on at the first green check
      Serial.printf(">>> POOL TABLE DETECTED (green %.1f%% of frame)\n", pm / 10.0);
      if (TABLE_GATES_RECORDING) setRecording(true, "table in view");
    } else if (tableDetected && !green && ft - lastGreenTs > (int64_t)TABLE_LOST_MS * 1000) {
      tableDetected = false;                                 // off after > 1 s with no green
      Serial.printf(">>> pool table lost (no green for %lld ms)\n", (long long)((ft - lastGreenTs) / 1000));
      if (TABLE_GATES_RECORDING) setRecording(false, "no table for over 1 s");
    }
    if (detVerbose)
      Serial.printf("detect: green %5.1f%% (%lu/%lu px) in %lu ms -> %s\n", pm / 10.0,
                    (unsigned long)c.green, (unsigned long)c.total, (unsigned long)detectMs,
                    tableDetected ? "TABLE" : "no table");
  }
}

// ------------------------- writer side -------------------------
// A failed f_write leaves FatFS's sticky error flag set on the handle, so every
// later write (and the header rewrite in closeSeg) on that handle fails too:
// one bus glitch used to cost the rest of the 2 s segment. On a short write,
// close the handle, reopen the file read/write, seek back to where this buffer
// belongs and write it again. Seeking past a shorter file extends it, so the
// .idx offsets stay right even if an earlier buffer was lost.
static bool wflushRetry(size_t wanted) {
  uint32_t target = sizeof(SegHdr) + cur.bytes - wanted;   // where this buffer starts in the file
  for (int attempt = 1; attempt <= 2; attempt++) {
    if (segFile) segFile.close();
    vTaskDelay(pdMS_TO_TICKS(5 * attempt));                 // let the card finish whatever it was doing
    errno = 0;
    segFile = SD.open(segPath(cur.id), "r+");
    if (!segFile) continue;
    if (!segFile.seek(target)) continue;
    if (segFile.write(wbuf, wanted) == wanted) {
      writeRetries++;
      Serial.printf("[SD-WRITE RETRY OK] seg=%08lu pos=%lu %u bytes rewritten on attempt %d (retries so far %lu)\n",
                    (unsigned long)cur.id, (unsigned long)target, (unsigned)wanted, attempt,
                    (unsigned long)writeRetries);
      return true;
    }
  }
  return false;
}

void wflush() {
  if (!wlen) return;
  uint32_t t = millis();
  size_t wanted = wlen;
  uint32_t pos = segFile ? segFile.position() : 0;
  errno = 0;
  size_t wrote = segFile ? segFile.write(wbuf, wanted) : 0;
  int writeErrno = errno;
  if (wrote != wanted && !wflushRetry(wanted)) {
    cur.ioFailures |= SEG_WRITE_FAILED;
    writeErrors++;
    // Do not flood Serial on a failing card: print the first ten failures and
    // then every 25th. The retry failed too, so the buffer is discarded and
    // this segment may contain a hole and must be treated as suspect.
    if (writeErrors <= 10 || writeErrors % 25 == 0) {
      uint32_t actualSize = segFile ? segFile.size() : 0;
      Serial.printf("[SD-WRITE ERROR #%lu] seg=%08lu file=%s pos=%lu wanted=%u wrote=%u "
                    "file_size_now=%lu elapsed=%lu ms open=%s errno=%d (%s); RETRY FAILED, BUFFER DISCARDED, SEGMENT MAY BE CORRUPT\n",
                    (unsigned long)writeErrors, (unsigned long)cur.id, segPath(cur.id).c_str(),
                    (unsigned long)pos, (unsigned)wanted, (unsigned)wrote,
                    (unsigned long)actualSize, (unsigned long)(millis() - t), segFile ? "yes" : "no",
                    writeErrno, writeErrno ? strerror(writeErrno) : "not set");
    }
  }
  uint32_t dt = millis() - t; if (dt > worstWrite) worstWrite = dt;
  wlen = 0;
}

void wput(const void *src, size_t n) {
  const uint8_t *p = (const uint8_t *)src;
  cur.crc = crcUpdate(cur.crc, p, n);
  cur.bytes += n;
  while (n) {
    size_t k = min(n, (size_t)WBUF_SIZE - wlen);
    memcpy(wbuf + wlen, p, k); wlen += k; p += k; n -= k;
    if (wlen == WBUF_SIZE) wflush();
  }
}

void openSeg(int64_t ts) {
  cur = {}; cur.id = nextSegId++; cur.firstTs = cur.lastTs = ts;
  curPackets = 0;
  curIdx.clear();
  errno = 0;
  segFile = SD.open(segPath(cur.id), FILE_WRITE);
  int openErrno = errno;
  if (!segFile)
    Serial.printf("[SD-OPEN ERROR] cannot create segment %08lu at %s errno=%d (%s)\n",
                  (unsigned long)cur.id, segPath(cur.id).c_str(), openErrno,
                  openErrno ? strerror(openErrno) : "not set");
  SegHdr h = {};                                           // placeholder, rewritten on close
  errno = 0;
  size_t wrote = segFile ? segFile.write((uint8_t *)&h, sizeof h) : 0;
  int headerErrno = errno;
  if (wrote != sizeof h) cur.ioFailures |= SEG_HEADER_FAILED;
  if (wrote != sizeof h)
    Serial.printf("[SD-WRITE ERROR] segment %08lu header wanted=%u wrote=%u errno=%d (%s)\n",
                  (unsigned long)cur.id, (unsigned)sizeof h, (unsigned)wrote, headerErrno,
                  headerErrno ? strerror(headerErrno) : "not set");
  segOpen = true;
}

// The clip's thumbnail is the frame closest to the button press: that is the
// shot the player wanted to keep, and it's what the gallery shows before the
// clip is downloaded. Uses each segment's .idx table (newest segment first).
void writeThumb(uint32_t clipId, int64_t S, int64_t T) {
  for (auto it = segs.rbegin(); it != segs.rend(); ++it) {
    if (it->old || it->lastTs < S || it->firstTs > T) continue;
    File ix = SD.open(idxPath(it->id));
    if (!ix) continue;
    size_t n = ix.size() / sizeof(SegPkt);
    SegPkt e, best = {};
    bool found = false;
    for (size_t k = 0; k < n && ix.read((uint8_t *)&e, sizeof e) == sizeof e; k++)
      if (e.type == PKT_JPEG && e.ts >= S && e.ts <= T) { best = e; found = true; }   // keep the latest
    ix.close();
    if (!found) continue;
    File f = SD.open(segPath(it->id));
    uint8_t *b = (uint8_t *)ps_malloc(best.len);
    if (f && b && f.seek(best.off) && f.read(b, best.len) == best.len) {
      File o = SD.open(clipPath(clipId, "jpg"), FILE_WRITE); o.write(b, best.len); o.close();
    }
    free(b);
    if (f) f.close();
    return;
  }
}

void doSave(int64_t T) {
  // The clip is whatever was recorded in the 60 s before the press, from this
  // power-on only. Pauses (table out of view) inside that minute are cut out
  // later, so the clip can be shorter:
  //   - pressed 20 s after power-on       -> 20 s clip
  //   - table in view 30 s of the last 60  -> 30 s clip
  //   - no table at all in the last 60 s   -> nothing saved, LED blinks 3 times
  const int64_t S = T - WINDOW_US;
  int64_t have = 0;                                          // footage actually in the window, for the log
  for (auto &sg : segs) {
    if (sg.old || sg.lastTs < S || sg.firstTs > T) continue;
    have += min(sg.lastTs, T) - max(sg.firstTs, S);
  }
  uint32_t clipId = nextClipId++;
  String tmp = clipPath(clipId, "tmp");
  File m = SD.open(tmp, FILE_WRITE);
  m.printf("{\n  \"clip\": %lu,\n  \"boot\": %lu,\n  \"color\": \"%s\",\n  \"table_detected\": %s,\n  \"green_pct\": %.1f,\n"
           "  \"unix_ms\": %lld,\n  \"press_us\": %lld,\n  \"start_us\": %lld,\n  \"end_us\": %lld,\n  \"segments\": [\n",
           (unsigned long)clipId, (unsigned long)bootId, sensorColor ? "sensor" : "raw",
           tableDetected ? "true" : "false", greenPermille / 10.0,
           (long long)(clockSet ? clockOffsetMs + T / 1000 : 0),
           (long long)T, (long long)S, (long long)T);
  bool first = true; uint32_t total = 0, n = 0;
  for (auto &s : segs) {
    if (s.old || s.lastTs < S || s.firstTs > T) continue;
    s.refs++;
    uint32_t fileBytes = s.bytes + sizeof(SegHdr);
    total += fileBytes; n++;
    m.printf("%s    {\"id\": %lu, \"crc\": %lu, \"bytes\": %lu", first ? "" : ",\n",
             (unsigned long)s.id, (unsigned long)s.crc, (unsigned long)fileBytes);
    if (s.ioFailures) m.printf(", \"io_failures\": %lu", (unsigned long)s.ioFailures);
    m.print("}");
    first = false;
  }
  m.printf("\n  ],\n  \"total_bytes\": %lu\n}\n", (unsigned long)total);
  m.close();
  if (!n) {
    SD.remove(tmp);
    nextClipId--;
    Serial.println(">>> Nothing saved: nothing was recorded in the last 60 s");
    ledFeedback = 3;                                         // three quick blinks: nothing to keep
    return;
  }
  writeThumb(clipId, S, T);
  String fin = clipPath(clipId, "json");
  SD.rename(tmp, fin);                                     // listing only ever sees whole manifests
  Serial.printf(">>> Saved clip %04lu: %lu segments, %.1f s of footage over %.1f s, %.1f MB -> %s\n",
                (unsigned long)clipId, (unsigned long)n, have / 1e6, (T - S) / 1e6, total / 1048576.0, fin.c_str());
}

void processSaves(int64_t writtenUpTo) {
  for (;;) {
    int64_t T = 0; bool ready = false;
    portENTER_CRITICAL(&saveMux);
    if (nPending && pendingT[0] + SAVE_MARGIN <= writtenUpTo) {
      T = pendingT[0];
      for (int i = 1; i < nPending; i++) pendingT[i - 1] = pendingT[i];
      nPending--; ready = true;
    }
    portEXIT_CRITICAL(&saveMux);
    if (!ready) break;
    doSave(T);
  }
}

void enforceRetention() {
  int unprot = 0;
  for (auto &s : segs) if (!s.refs) unprot++;
  for (auto it = segs.begin(); unprot > MAX_UNPROT && it != segs.end();) {
    if (!it->refs) { SD.remove(segPath(it->id)); SD.remove(idxPath(it->id)); it = segs.erase(it); unprot--; }
    else ++it;
  }
  unprotCount = unprot;
}

void closeSeg() {
  wflush();
  uint32_t expectedSize = sizeof(SegHdr) + cur.bytes;
  SegHdr h;
  memcpy(h.magic, "CAPS1SEG", 8); h.version = 1; h.segId = cur.id;
  h.firstTs = cur.firstTs; h.lastTs = cur.lastTs; h.crc = cur.crc; h.packets = curPackets;
  errno = 0;
  bool sought = segFile && segFile.seek(0);
  int seekErrno = errno;
  if (!sought) cur.ioFailures |= SEG_HEADER_FAILED;
  if (!sought)
    Serial.printf("[SD-HEADER ERROR] seg=%08lu could not seek to header errno=%d (%s)\n",
                  (unsigned long)cur.id, seekErrno, seekErrno ? strerror(seekErrno) : "not set");
  errno = 0;
  size_t headerWrote = sought ? segFile.write((uint8_t *)&h, sizeof h) : 0;
  int headerErrno = errno;
  if (headerWrote != sizeof h) cur.ioFailures |= SEG_HEADER_FAILED;
  if (headerWrote != sizeof h)
    Serial.printf("[SD-HEADER ERROR] seg=%08lu wanted=%u wrote=%u errno=%d (%s)\n",
                  (unsigned long)cur.id, (unsigned)sizeof h, (unsigned)headerWrote,
                  headerErrno, headerErrno ? strerror(headerErrno) : "not set");
  segFile.close();
  segOpen = false;

  // File::size() on an open FILE_WRITE handle can remain zero until close()
  // commits the directory entry.  Reopen the file before declaring it corrupt;
  // otherwise every healthy segment can be reported as zero bytes.
  String dataPath = segPath(cur.id);
  errno = 0;
  File verify = SD.open(dataPath, FILE_READ);
  int verifyErrno = errno;
  if (!verify) {
    Serial.printf("[SD-SEGMENT VERIFY ERROR] seg=%08lu file=%s could not reopen after close "
                  "errno=%d (%s); segment health is UNKNOWN\n",
                  (unsigned long)cur.id, dataPath.c_str(), verifyErrno,
                  verifyErrno ? strerror(verifyErrno) : "not set");
  } else {
    uint32_t actualSize = verify.size();
    verify.close();
    if (actualSize != expectedSize) cur.ioFailures |= SEG_SIZE_FAILED;
    if (actualSize != expectedSize)
      Serial.printf("[SD-SEGMENT CORRUPT] seg=%08lu expected_size=%lu actual_size=%lu difference=%ld; "
                    "verified after close; a saved clip using this segment will fail to download\n",
                    (unsigned long)cur.id, (unsigned long)expectedSize, (unsigned long)actualSize,
                    (long)actualSize - (long)expectedSize);
  }

  File ix = SD.open(idxPath(cur.id), FILE_WRITE);         // packet table for the server
  size_t idxWanted = curIdx.size() * sizeof(SegPkt);
  errno = 0;
  size_t idxWrote = ix ? ix.write((uint8_t *)curIdx.data(), idxWanted) : 0;
  int idxErrno = errno;
  if (!ix || idxWrote != idxWanted) cur.ioFailures |= SEG_INDEX_FAILED;
  if (idxWrote != idxWanted)
    Serial.printf("[SD-INDEX ERROR] seg=%08lu file=%s wanted=%u wrote=%u open=%s errno=%d (%s)\n",
                  (unsigned long)cur.id, idxPath(cur.id).c_str(), (unsigned)idxWanted,
                  (unsigned)idxWrote, ix ? "yes" : "no", idxErrno,
                  idxErrno ? strerror(idxErrno) : "not set");
  if (ix) ix.close();

  segs.push_back(cur);
  processSaves(cur.lastTs);
  enforceRetention();
}

// Recording just paused. Close the segment; if every packet in it came after
// the last frame that had the table, it is only "no table" footage: delete it.
void closePausedSeg() {
  uint32_t id = cur.id;
  bool noTable = cur.firstTs > lastGreenTs;
  closeSeg();
  if (noTable && !segs.empty() && segs.back().id == id && segs.back().refs == 0) {
    SD.remove(segPath(id)); SD.remove(idxPath(id));
    segs.pop_back();
    enforceRetention();
    Serial.printf("    deleted segment %08lu (no table in it)\n", (unsigned long)id);
  } else {
    Serial.printf("    closed segment %08lu (ends at the table's last frame + up to 1 s)\n", (unsigned long)id);
  }
}

void writePacket(Packet *p) {
  if (!segOpen) openSeg(p->h.ts);
  else if (p->h.ts >= cur.firstTs + SEG_US) { closeSeg(); openSeg(p->h.ts); }
  SegPkt e;
  e.type = p->h.type; memset(e.rsv, 0, 3); e.ts = p->h.ts;
  e.off = sizeof(SegHdr) + cur.bytes + sizeof(PktHdr);     // payload position in the file
  e.len = p->h.len;
  curIdx.push_back(e);
  wput(&p->h, sizeof(PktHdr));
  wput(p->data, p->h.len);
  curPackets++;
  if (p->h.ts < cur.firstTs) cur.firstTs = p->h.ts;
  if (p->h.ts > cur.lastTs) cur.lastTs = p->h.ts;
}

bool deleteClipFiles(uint32_t id) {                        // writer task only
  String mp = clipPath(id, "json");
  File f = SD.open(mp);
  if (!f) return false;
  String txt = f.readString(); f.close();
  for (uint32_t sid : manifestSegIds(txt))
    for (auto &s : segs) if (s.id == sid && s.refs) { s.refs--; break; }
  SD.remove(mp); SD.remove(clipPath(id, "jpg")); SD.remove(clipPath(id, "ack")); SD.remove(clipPath(id, "sum"));
  enforceRetention();
  Serial.printf(">>> Deleted clip %04lu\n", (unsigned long)id);
  return true;
}

void listClips() {
  File d = SD.open("/caps/clips");
  Serial.println("--- clips on card ---");
  for (File f = d.openNextFile(); f; f = d.openNextFile())
    Serial.printf("  %s  (%lu bytes)\n", f.name(), (unsigned long)f.size());
  Serial.printf("rolling segments: %d, protected/total segments: %u\n", unprotCount, (unsigned)segs.size());
}

void writerTask(void *) {
  for (;;) {
    Packet *p;
    if (xQueueReceive(pktQ, &p, pdMS_TO_TICKS(50)) == pdTRUE) {
      size_t total = sizeof(Packet) + p->h.len;
      writePacket(p);
      free(p);
      portENTER_CRITICAL(&qMux); queuedBytes -= total; portEXIT_CRITICAL(&qMux);
    }
    WCmd *c;
    while (xQueueReceive(cmdQ, &c, 0) == pdTRUE) { c->ok = deleteClipFiles(c->clipId); xSemaphoreGive(c->done); }
    if (listReq) { listReq = false; listClips(); }
    if (!recordingActive && !writerStop && uxQueueMessagesWaiting(pktQ) == 0) {
      if (segOpen) closePausedSeg();
      processSaves(INT64_MAX);                               // nothing more is coming: finish saves now
    }
    if (writerStop && !writerDone && uxQueueMessagesWaiting(pktQ) == 0) {
      if (segOpen) closeSeg();                               // header + .idx written, pending saves processed
      writerDone = true;
    }
  }
}

// ------------------------- boot recovery -------------------------
void recoverCard() {
  SD.mkdir("/caps"); SD.mkdir("/caps/seg"); SD.mkdir("/caps/clips"); SD.mkdir("/caps/idx");

  std::vector<uint32_t> refIds;
  std::vector<String> toDelete;
  File d = SD.open("/caps/clips");
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    String name = f.name();
    if (name.endsWith(".tmp")) { toDelete.push_back(String(f.path())); continue; }
    if (!name.endsWith(".json")) continue;
    uint32_t cid = name.substring(5, 9).toInt();           // clip_XXXX.json
    if (cid >= nextClipId) nextClipId = cid + 1;
    String txt = f.readString();
    for (uint32_t id : manifestSegIds(txt)) refIds.push_back(id);
  }

  File sd = SD.open("/caps/seg");
  for (File f = sd.openNextFile(); f; f = sd.openNextFile()) {
    String name = f.name();
    if (!name.endsWith(".cap")) continue;
    uint32_t id = name.toInt();
    if (id >= nextSegId) nextSegId = id + 1;
    uint16_t refs = 0;
    for (uint32_t r : refIds) if (r == id) refs++;
    if (!refs) { toDelete.push_back(String(f.path())); continue; }
    SegHdr h;
    if (f.read((uint8_t *)&h, sizeof h) != sizeof h) continue;
    segs.push_back({id, h.firstTs, h.lastTs, (uint32_t)(f.size() - sizeof(SegHdr)), h.crc, refs, true});
  }
  File idd = SD.open("/caps/idx");
  for (File f = idd.openNextFile(); f; f = idd.openNextFile()) {
    uint32_t id = String(f.name()).toInt();
    if (std::find(refIds.begin(), refIds.end(), id) == refIds.end()) toDelete.push_back(String(f.path()));
  }
  for (auto &p : toDelete) SD.remove(p);
  std::sort(segs.begin(), segs.end(), [](const SegInfo &a, const SegInfo &b) { return a.id < b.id; });
  Serial.printf("Recovered %u protected segments, next clip #%lu, removed %u stale files\n",
                (unsigned)segs.size(), (unsigned long)nextClipId, (unsigned)toDelete.size());
}

// =====================================================================
//                       clip index + CAPS1 synthesis
// =====================================================================

SemaphoreHandle_t idxMux;
std::map<uint32_t, std::shared_ptr<ClipIdx>> idxCache;     // small LRU-ish cache
std::map<uint32_t, bool> validatedClips;                  // successful download preflights only
#define IDX_CACHE_MAX 8                                   // ~110 KB PSRAM per 60 s clip

// packet table for one segment: the .idx sidecar, or a scan of the .cap file
bool readSegIndex(uint32_t segId, std::vector<SegPkt> &out) {
  out.clear();
  File ix = SD.open(idxPath(segId));
  if (ix) {
    size_t n = ix.size() / sizeof(SegPkt);
    out.resize(n);
    bool ok = ix.read((uint8_t *)out.data(), n * sizeof(SegPkt)) == n * sizeof(SegPkt);
    ix.close();
    if (ok) return true;
    out.clear();
  }
  File f = SD.open(segPath(segId));                         // fallback (older recordings)
  if (!f) return false;
  uint32_t pos = sizeof(SegHdr), size = f.size();
  PktHdr h;
  while (pos + sizeof(PktHdr) <= size) {
    f.seek(pos);
    if (f.read((uint8_t *)&h, sizeof h) != sizeof h) break;
    if (pos + sizeof(PktHdr) + h.len > size) break;
    SegPkt e; e.type = h.type; memset(e.rsv, 0, 3); e.ts = h.ts; e.off = pos + sizeof(PktHdr); e.len = h.len;
    out.push_back(e);
    pos += sizeof(PktHdr) + h.len;
  }
  f.close();
  // Save the table so this slow scan happens once per old segment, not every listing.
  File w = SD.open(idxPath(segId), FILE_WRITE);
  if (w) { w.write((uint8_t *)out.data(), out.size() * sizeof(SegPkt)); w.close(); }
  Serial.printf("  scanned old segment %08lu (%u packets), saved its .idx\n",
                (unsigned long)segId, (unsigned)out.size());
  return true;
}

static void put16(uint8_t *b, uint16_t v) { memcpy(b, &v, 2); }
static void put32(uint8_t *b, uint32_t v) { memcpy(b, &v, 4); }
static void put64(uint8_t *b, uint64_t v) { memcpy(b, &v, 8); }

std::shared_ptr<ClipIdx> buildClip(uint32_t id, const char **err) {
  File mf = SD.open(clipPath(id, "json"));
  if (!mf) { *err = "clip_not_found"; return nullptr; }
  String txt = mf.readString(); mf.close();

  int64_t S = jnum(txt, "start_us", 0), T = jnum(txt, "end_us", 0), press = jnum(txt, "press_us", T);
  long long boot = jnum(txt, "boot", -1), unixAtPress = jnum(txt, "unix_ms", 0);
  std::vector<uint32_t> ids = manifestSegIds(txt);
  std::sort(ids.begin(), ids.end());

  auto c = std::make_shared<ClipIdx>();
  c->id = id;
  uint32_t cap = 2048;
  c->p = (OutPkt *)ps_malloc(cap * sizeof(OutPkt));
  if (!c->p) { *err = "storage_error"; return nullptr; }

  std::vector<SegPkt> sp;
  int64_t t0 = -1; uint32_t lastRel = 0;
  int64_t prevTs = -1, shift = 0;                           // pause gaps removed so far
  uint64_t out = 32;
  uint32_t nVideo = 0; int64_t vFirst = 0, vLast = 0; bool hasAudio = false;

  for (uint32_t sid : ids) {
    if (!readSegIndex(sid, sp)) { *err = "storage_error"; return nullptr; }
    for (auto &e : sp) {
      if (e.ts < S || e.ts > T) continue;                  // trim to [T-60 s, T]
      if (e.type != PKT_JPEG && e.type != PKT_PCM) continue;
      if (c->n == cap) {
        cap *= 2;
        OutPkt *np = (OutPkt *)ps_realloc(c->p, cap * sizeof(OutPkt));
        if (!np) { *err = "storage_error"; return nullptr; }
        c->p = np;
      }
      // A jump of more than GAP_US is a pause (table out of view): close it up,
      // leaving one frame's worth of time, so playback doesn't freeze.
      if (prevTs >= 0 && e.ts - prevTs > GAP_US) shift += e.ts - prevTs - 1000000 / TARGET_FPS;
      if (e.ts > prevTs) prevTs = e.ts;
      int64_t adj = e.ts - shift;
      if (t0 < 0) t0 = adj;
      int64_t rel = adj - t0;
      uint32_t r = rel < (int64_t)lastRel ? lastRel : (uint32_t)rel;   // CAPS1 needs non-decreasing pts
      lastRel = r;
      OutPkt &o = c->p[c->n++];
      o.seg = sid; o.src = e.off; o.len = e.len; o.out = (uint32_t)out; o.pts = r; o.type = e.type;
      out += 12 + e.len;
      if (e.type == PKT_JPEG) { if (!nVideo) vFirst = adj; vLast = adj; nVideo++; }
      else hasAudio = true;
    }
  }
  if (!c->n) { *err = "not_ready"; return nullptr; }

  c->bytes = out;
  float span = (vLast - vFirst) / 1e6f;
  int fps = (nVideo > 1 && span > 0) ? (int)lroundf((nVideo - 1) / span) : 15;
  c->fps = (uint16_t)constrain(fps, 1, 60);
  c->durationMs = lastRel / 1000;

  auto unixFor = [&](int64_t ts) -> int64_t {
    if (unixAtPress > 0) return unixAtPress - (press - ts) / 1000;
    if (boot == (long long)bootId && clockSet) return clockOffsetMs + ts / 1000;
    return 0;
  };
  c->createdUnixMs = unixFor(press);
  c->pressUs = press; c->unixAtPress = unixAtPress; c->boot = (uint32_t)boot;

  uint8_t *h = c->hdr;
  memset(h, 0, 32);
  memcpy(h, "CAPS", 4);
  h[4] = 1; h[5] = hasAudio ? 1 : 0;
  put16(h + 6, CLIP_W); put16(h + 8, CLIP_H); put16(h + 10, c->fps);
  put32(h + 12, AUDIO_RATE); h[16] = 16; h[17] = 1;
  put64(h + 20, (uint64_t)unixFor(t0));
  put32(h + 28, c->n);
  return c;
}

std::shared_ptr<ClipIdx> getClip(uint32_t id, const char **err) {
  xSemaphoreTake(idxMux, portMAX_DELAY);
  auto it = idxCache.find(id);
  std::shared_ptr<ClipIdx> c = it != idxCache.end() ? it->second : nullptr;
  xSemaphoreGive(idxMux);
  if (c) return c;

  uint32_t t = millis();
  c = buildClip(id, err);
  if (!c) return nullptr;
  Serial.printf("indexed clip %04lu: %lu packets, %.2f MB, %lu ms\n", (unsigned long)id,
                (unsigned long)c->n, c->bytes / 1e6, (unsigned long)(millis() - t));
  xSemaphoreTake(idxMux, portMAX_DELAY);
  while (idxCache.size() >= IDX_CACHE_MAX) idxCache.erase(idxCache.begin());
  idxCache[id] = c;
  xSemaphoreGive(idxMux);
  return c;
}

std::map<uint32_t, ClipSummary> summaries;                 // every clip seen this boot; ~40 B each

void dropClip(uint32_t id) {
  xSemaphoreTake(idxMux, portMAX_DELAY); idxCache.erase(id); summaries.erase(id); validatedClips.erase(id); xSemaphoreGive(idxMux);
}

// Size/duration for the listing: RAM, else the .sum file, else index it once.
bool getSummary(uint32_t id, ClipSummary &out, const char **err) {
  xSemaphoreTake(idxMux, portMAX_DELAY);
  auto it = summaries.find(id);
  bool hit = it != summaries.end();
  if (hit) out = it->second;
  xSemaphoreGive(idxMux);
  if (hit) return true;

  File f = SD.open(clipPath(id, "sum"));
  bool ok = f && f.read((uint8_t *)&out, sizeof out) == sizeof out && out.magic == CLIP_SUMMARY_MAGIC && out.id == id;
  if (f) f.close();
  if (!ok) {
    auto c = getClip(id, err);
    if (!c) return false;
    out = {};
    out.magic = CLIP_SUMMARY_MAGIC; out.id = id; out.bytes = c->bytes; out.durationMs = c->durationMs;
    out.fps = c->fps; out.pressUs = c->pressUs; out.unixAtPress = c->unixAtPress; out.boot = c->boot;
    File w = SD.open(clipPath(id, "sum"), FILE_WRITE);
    if (w) { w.write((uint8_t *)&out, sizeof out); w.close(); }
  }
  xSemaphoreTake(idxMux, portMAX_DELAY);
  summaries[id] = out;
  xSemaphoreGive(idxMux);
  return true;
}


// Fill dst with clip bytes [off, off+n). Returns false on an SD error.
bool clipRead(const ClipIdx &c, uint64_t off, uint8_t *dst, size_t n, SegReader &r) {
  if (off < 32) {
    size_t k = min(n, (size_t)(32 - off));
    memcpy(dst, c.hdr + off, k);
    dst += k; off += k; n -= k;
  }
  while (n) {
    uint32_t lo = 0, hi = c.n - 1;                          // last packet with out <= off
    while (lo < hi) { uint32_t mid = (lo + hi + 1) / 2; if (c.p[mid].out <= off) lo = mid; else hi = mid - 1; }
    const OutPkt &q = c.p[lo];
    uint64_t rel = off - q.out;
    size_t k;
    if (rel < 12) {
      uint8_t ph[12] = {0};
      ph[0] = q.type; put32(ph + 4, q.pts); put32(ph + 8, q.len);
      k = min(n, (size_t)(12 - rel));
      memcpy(dst, ph + rel, k);
    } else {
      uint32_t pr = rel - 12;
      if (pr >= q.len) {
        Serial.printf("[CLIP-INDEX ERROR] clip=%04lu clip_byte=%llu packet=%lu/%lu packet_out=%lu "
                      "packet_len=%lu relative_payload_byte=%lu; byte is outside indexed packet\n",
                      (unsigned long)c.id, (unsigned long long)off, (unsigned long)lo,
                      (unsigned long)c.n, (unsigned long)q.out, (unsigned long)q.len, (unsigned long)pr);
        return false;
      }
      k = min(n, (size_t)(q.len - pr));
      if (!r.readAt(q.seg, q.src + pr, dst, k)) {
        Serial.printf("[CLIP-READ ERROR] clip=%04lu clip_byte=%llu packet=%lu/%lu type=%s "
                      "packet_out=%lu packet_len=%lu seg=%08lu indexed_src=%lu payload_offset=%lu read_bytes=%u\n",
                      (unsigned long)c.id, (unsigned long long)off, (unsigned long)lo,
                      (unsigned long)c.n, q.type == PKT_JPEG ? "JPEG" : q.type == PKT_PCM ? "PCM" : "unknown",
                      (unsigned long)q.out, (unsigned long)q.len, (unsigned long)q.seg,
                      (unsigned long)q.src, (unsigned long)pr, (unsigned)k);
        r.printError("[CLIP-READ ERROR]");
        return false;
      }
    }
    dst += k; off += k; n -= k;
  }
  return true;
}

// =====================================================================
//                           status JSON
// =====================================================================
String statusJson() {
  String j = "{";
  j += "\"api_version\":1,";
  j += "\"device_id\":\"capsure-a6-01\",";
  j += "\"fw_version\":\"0.2.0\",";
  j += "\"uptime_s\":" + String((unsigned long)(esp_timer_get_time() / 1000000)) + ",";
  j += String("\"recording\":") + (recordingActive ? "true" : "false") + ",";
  j += String("\"buffer_healthy\":") + (bufferHealthy ? "true" : "false") + ",";
  j += "\"buffer_seconds\":" + String(min(unprotCount * 2, 60)) + ",";
  j += "\"battery_pct\":100,";                               // TODO: Clarence's battery ADC
  j += "\"battery_mv\":4100,";
  j += "\"storage_free_mb\":" + String((unsigned long)storageFreeMb) + ",";
  j += "\"storage_free_at_boot\":true,";
  j += "\"storage_total_mb\":" + String((unsigned long)storageTotalMb) + ",";
  j += "\"dropped_frames\":" + String((unsigned long)dropped) + ",";
  j += "\"clock_unix_ms\":" + String((long long)nowUnixMs()) + ",";
  j += String("\"clock_set\":") + (clockSet ? "true" : "false") + ",";
  j += String("\"table_detected\":") + (tableDetected ? "true" : "false") + ",";   // extra, not in api.md v1
  j += "\"green_pct\":" + String(greenPermille / 10.0f, 1);
  j += "}";
  return j;
}

// A clip saved before the phone set the clock gets its real time once the
// clock is set, but only while the hat stays on: pressUs means nothing after a
// reboot. So the first time we can work the time out, write it into the .sum
// file, and it survives power-offs.
void pinClipTime(ClipSummary &sm) {
  if (sm.unixAtPress > 0 || sm.boot != bootId || !clockSet) return;
  sm.unixAtPress = clockOffsetMs + sm.pressUs / 1000;
  File w = SD.open(clipPath(sm.id, "sum"), FILE_WRITE);
  if (w) { w.write((uint8_t *)&sm, sizeof sm); w.close(); }
  xSemaphoreTake(idxMux, portMAX_DELAY);
  summaries[sm.id] = sm;
  xSemaphoreGive(idxMux);
  Serial.printf("clip %04lu: time pinned to %lld\n", (unsigned long)sm.id, (long long)sm.unixAtPress);
}

String clipJson(const ClipSummary &c) {
  // Worked out on every listing, so a clip saved before the phone set the clock
  // gets its real time once the clock is set (same boot only).
  int64_t created = c.unixAtPress > 0 ? c.unixAtPress
                  : (c.boot == bootId && clockSet) ? clockOffsetMs + c.pressUs / 1000 : 0;
  char b[320];
  snprintf(b, sizeof b,
           "{\"id\":\"%04lu\",\"created_unix_ms\":%lld,\"duration_ms\":%lu,\"bytes\":%llu,"
           "\"width\":%d,\"height\":%d,\"fps\":%u,\"audio_sample_rate\":%d,\"acked\":%s,\"complete\":true}",
           (unsigned long)c.id, (long long)created, (unsigned long)c.durationMs,
           (unsigned long long)c.bytes, CLIP_W, CLIP_H, (unsigned)c.fps, AUDIO_RATE,
           SD.exists(clipPath(c.id, "ack")) ? "true" : "false");
  return String(b);
}

// =====================================================================
//                     radio: channel / bandwidth
// =====================================================================
volatile int reqChannel = AP_CHANNEL_DEFAULT, reqBw = 20;
// AP transmit power in quarter-dBm (34 = 8.5 dBm, the chip's max is 84 = 21 dBm).
// Kept low so the radio heats the camera less; POST /admin/radio?tx=15 tries more.
#define AP_TX_QDBM 34
volatile int txQdbm = AP_TX_QDBM;
void applyTxPower() {
  esp_err_t e = esp_wifi_set_max_tx_power((int8_t)txQdbm);
  if (e != ESP_OK) Serial.printf("radio: set tx power %.1f dBm failed: %s\n", txQdbm / 4.0f, esp_err_to_name(e));
}

void applyRadio(int ch, int bw) {
  WiFi.softAP(AP_SSID, AP_PASS, ch, 0, 4);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_err_t e = esp_wifi_set_bandwidth(WIFI_IF_AP, bw == 40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
  uint8_t p; wifi_second_chan_t s; esp_wifi_get_channel(&p, &s);
  wifi_bandwidth_t got; esp_wifi_get_bandwidth(WIFI_IF_AP, &got);
  Serial.printf("radio: asked ch %d / %d MHz -> now ch %u / %s MHz (set_bandwidth: %s)\n",
                ch, bw, p, got == WIFI_BW_HT40 ? "40" : "20", esp_err_to_name(e));
}

void radioTask(void *) {
  vTaskDelay(pdMS_TO_TICKS(400));                           // let the HTTP reply leave first
  applyRadio(reqChannel, reqBw);
  applyTxPower();                                          // softAP() resets it
  vTaskDelete(nullptr);
}

String radioJson() {
  uint8_t p; wifi_second_chan_t s; esp_wifi_get_channel(&p, &s);
  wifi_bandwidth_t bw; esp_wifi_get_bandwidth(WIFI_IF_AP, &bw);
  wifi_sta_list_t list = {}; esp_wifi_ap_get_sta_list(&list);
  String j = "{\"channel\":" + String(p) + ",\"bw\":" + String(bw == WIFI_BW_HT40 ? 40 : 20) +
             ",\"tx_power_dbm\":" + String(WiFi.getTxPower() / 4.0f, 1) + ",\"stations\":[";
  for (int i = 0; i < list.num; i++) {
    char m[64];
    snprintf(m, sizeof m, "%s{\"mac\":\"%02x:%02x:%02x:%02x:%02x:%02x\",\"rssi\":%d}", i ? "," : "",
             list.sta[i].mac[0], list.sta[i].mac[1], list.sta[i].mac[2], list.sta[i].mac[3],
             list.sta[i].mac[4], list.sta[i].mac[5], list.sta[i].rssi);
    j += m;
  }
  return j + "]}";
}

// =====================================================================
//                   port 80: esp_http_server (the API)
// =====================================================================
// Where the time went in the most recent transfer, for GET /admin/last and serial.
XferStats lastXfer;

void xferReport(XferStats &x) {
  float tot = x.totalUs / 1e6f;
  Serial.printf("[%s] %.2f MB in %.2f s = %.2f MB/s%s | SD read %.0f%% (%.2f s, worst chunk %.0f ms) | "
                "socket send %.0f%% (%.2f s, worst chunk %.0f ms) | %lu x %d KB chunks | dropped +%lu\n",
                x.what, x.bytes / 1e6, tot, tot > 0 ? x.bytes / 1e6 / tot : 0, x.ok ? "" : " (ABORTED)",
                x.totalUs ? 100.0 * x.sdUs / x.totalUs : 0, x.sdUs / 1e6, x.maxSdUs / 1e3,
                x.totalUs ? 100.0 * x.sendUs / x.totalUs : 0, x.sendUs / 1e6, x.maxSendUs / 1e3,
                (unsigned long)x.chunks, IO_BUF / 1024, (unsigned long)x.dropped);
}

String xferJson(const XferStats &x) {
  char b[320];
  snprintf(b, sizeof b,
           "{\"what\":\"%s\",\"bytes\":%llu,\"ok\":%s,\"total_ms\":%.1f,\"sd_ms\":%.1f,\"send_ms\":%.1f,"
           "\"max_sd_ms\":%.1f,\"max_send_ms\":%.1f,\"chunks\":%lu,\"dropped\":%lu}",
           x.what, (unsigned long long)x.bytes, x.ok ? "true" : "false", x.totalUs / 1e3, x.sdUs / 1e3,
           x.sendUs / 1e3, x.maxSdUs / 1e3, x.maxSendUs / 1e3, (unsigned long)x.chunks, (unsigned long)x.dropped);
  return String(b);
}

#define API_BUF (8 * 1024)                                  // :80 inline-path send buffer
httpd_handle_t api = nullptr;
uint8_t *apiOut;                                            // send buffer (httpd runs one handler at a time)
SegReader *apiReader;

static const char *statusLine(int code) {
  switch (code) {
    case 200: return "200 OK"; case 206: return "206 Partial Content";
    case 400: return "400 Bad Request"; case 404: return "404 Not Found";
    case 416: return "416 Range Not Satisfiable"; case 500: return "500 Internal Server Error";
    case 422: return "422 Unprocessable Content";
    default:  return "503 Service Unavailable";
  }
}

static esp_err_t sendJson(httpd_req_t *req, int code, const String &body) {
  httpd_resp_set_status(req, statusLine(code));
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, body.c_str(), body.length());
}

static esp_err_t sendErr(httpd_req_t *req, int code, const char *err, const char *msg) {
  return sendJson(req, code, String("{\"error\":\"") + err + "\",\"message\":\"" + msg + "\"}");
}

static int errCode(const char *err) {
  if (!strcmp(err, "clip_not_found")) return 404;
  if (!strcmp(err, "not_ready")) return 503;
  return 500;
}

static bool sendAll(httpd_req_t *req, const uint8_t *b, size_t n) {
  while (n) {
    int k = httpd_send(req, (const char *)b, n);
    if (k <= 0) return false;
    b += k; n -= k;
  }
  return true;
}

static int queryInt(httpd_req_t *req, const char *key, int def) {
  char q[96], v[16];
  if (httpd_req_get_url_query_str(req, q, sizeof q) != ESP_OK) return def;
  if (httpd_query_key_value(q, key, v, sizeof v) != ESP_OK) return def;
  return atoi(v);
}

static esp_err_t hStatus(httpd_req_t *req) { return sendJson(req, 200, statusJson()); }

static esp_err_t hTime(httpd_req_t *req) {
  char body[128] = {0};
  int n = httpd_req_recv(req, body, min((size_t)req->content_len, sizeof body - 1));
  if (n <= 0) return sendErr(req, 400, "bad_request", "expected {\"unix_ms\": <number>}");
  long long unixMs = jnum(String(body), "unix_ms", 0);
  if (unixMs <= 0) return sendErr(req, 400, "bad_request", "unix_ms must be positive");
  clockOffsetMs = unixMs - esp_timer_get_time() / 1000;
  clockSet = true;
  struct timeval tv = { (time_t)(unixMs / 1000), (suseconds_t)((unixMs % 1000) * 1000) };
  settimeofday(&tv, nullptr);
  rtcClockMagic = RTC_CLOCK_MAGIC;
  Serial.printf("clock set: %lld\n", unixMs);
  return sendJson(req, 200, statusJson());
}

// If both data/index and cached summary are unavailable, retain a gallery entry
// from the original manifest. Its size/duration describe the intended recording;
// download preflight supplies the actual failure. Never persist this fallback.
static bool manifestSummary(uint32_t id, ClipSummary &sm) {
  File f = SD.open(clipPath(id, "json"));
  if (!f) return false;
  size_t n = f.size();
  String txt = f.readString(); f.close();
  if (txt.length() != n) return false;
  int64_t bytes = jnum(txt, "total_bytes", -1);
  int64_t start = jnum(txt, "start_us", -1), end = jnum(txt, "end_us", -1);
  if (bytes <= 0 || end < start) return false;
  sm = {}; sm.magic = CLIP_SUMMARY_MAGIC; sm.id = id;
  sm.bytes = bytes; sm.durationMs = (end - start) / 1000; sm.fps = TARGET_FPS;
  sm.boot = (uint32_t)jnum(txt, "boot", 0);
  sm.pressUs = jnum(txt, "press_us", end); sm.unixAtPress = jnum(txt, "unix_ms", 0);
  return true;
}

static esp_err_t hClips(httpd_req_t *req) {
  std::vector<uint32_t> ids;
  File d = SD.open("/caps/clips");
  for (File f = d.openNextFile(); f; f = d.openNextFile()) {
    String name = f.name();
    if (name.startsWith("clip_") && name.endsWith(".json")) ids.push_back(name.substring(5, 9).toInt());
  }
  std::sort(ids.rbegin(), ids.rend());                      // newest first
  String j = "{\"clips\":[";
  bool first = true;
  uint32_t t0 = millis(), built = 0;
  for (uint32_t id : ids) {
    const char *err = "";
    ClipSummary sm;
    bool known = summaries.count(id);
    bool indexed = getSummary(id, sm, &err);
    if (!indexed && !manifestSummary(id, sm)) continue;
    if (indexed && !known) built++;
    if (indexed) pinClipTime(sm);
    if (!first) j += ",";
    j += clipJson(sm);
    first = false;
  }
  j += "]}";
  Serial.printf("[httpd] listed %u clips in %lu ms (%lu not in RAM yet)\n",
                (unsigned)ids.size(), (unsigned long)(millis() - t0), (unsigned long)built);
  return sendJson(req, 200, j);
}

#include "clip_preflight.h"

static esp_err_t serveClipWith(httpd_req_t *req, uint32_t id, uint8_t *out, size_t outCap, SegReader &rdr) {
  String reason;
  int validation = validateClipStorage(id, reason);
  if (validation != 200) {
    const char *code = validation == 422 ? "clip_corrupt" : validation == 404 ? "clip_not_found" : "storage_error";
    Serial.printf("[CLIP-PREFLIGHT %04lu] %s: %s\n", (unsigned long)id, code, reason.c_str());
    return sendErr(req, validation, code, reason.c_str());
  }
  const char *err = "";
  auto c = getClip(id, &err);
  if (!c) return sendErr(req, errCode(err), err, "could not open clip");

  uint64_t size = c->bytes, start = 0, end = size - 1;
  bool partial = false;
  char rh[64];
  if (httpd_req_get_hdr_value_str(req, "Range", rh, sizeof rh) == ESP_OK) {
    unsigned long long a = 0, b = 0;
    int got = sscanf(rh, "bytes=%llu-%llu", &a, &b);
    if (got < 1) return sendErr(req, 400, "bad_request", "bad Range");
    if (a >= size) {
      char hdr[160];
      int hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%llu\r\nContent-Length: 0\r\n\r\n",
                        (unsigned long long)size);
      sendAll(req, (uint8_t *)hdr, hl);
      return ESP_OK;
    }
    start = a; end = (got == 2 && b < size) ? b : size - 1;
    partial = true;
  }
  uint64_t len = end - start + 1;

  // Raw response so Content-Length is exact and nothing is chunked.
  char hdr[320], cr[96] = "";
  if (partial) snprintf(cr, sizeof cr, "Content-Range: bytes %llu-%llu/%llu\r\n",
                        (unsigned long long)start, (unsigned long long)end, (unsigned long long)size);
  int hl = snprintf(hdr, sizeof hdr,
                    "HTTP/1.1 %s\r\nContent-Type: application/x-capsure-clip\r\nContent-Length: %llu\r\n"
                    "Accept-Ranges: bytes\r\n%s\r\n",
                    partial ? "206 Partial Content" : "200 OK", (unsigned long long)len, cr);
  errno = 0;
  if (!sendAll(req, (uint8_t *)hdr, hl)) {
    int sendErrno = errno;
    Serial.printf("[httpd-sd %04lu] socket failed while sending response header for range %llu-%llu; "
                  "errno=%d (%s)\n", (unsigned long)id, (unsigned long long)start,
                  (unsigned long long)end, sendErrno, sendErrno ? strerror(sendErrno) : "not set");
    return ESP_FAIL;
  }

  XferStats x;
  snprintf(x.what, sizeof x.what, "httpd-sd %04lu", (unsigned long)id);
  uint32_t d0 = dropped;
  int64_t t0 = esp_timer_get_time();
  uint64_t off = start, left = len;
  x.ok = true;
  while (left) {
    if (captureStop) { x.ok = false; break; }                // shutting down
    size_t k = min((uint64_t)outCap, left);
    int64_t a = esp_timer_get_time();
    if (!clipRead(*c, off, out, k, rdr)) {
      Serial.printf("[%s] abort reason=SD_READ clip_byte=%llu request_range=%llu-%llu "
                    "request_elapsed=%.2f s bytes_sent=%llu\n", x.what,
                    (unsigned long long)off, (unsigned long long)start, (unsigned long long)end,
                    (esp_timer_get_time() - t0) / 1e6, (unsigned long long)x.bytes);
      x.ok = false; break;
    }
    int64_t b = esp_timer_get_time();
    if (b - a > 1000000)
      Serial.printf("[%s] SLOW SD READ clip_byte=%llu bytes=%u took %.2f s; app range timeout is 15 s\n",
                    x.what, (unsigned long long)off, (unsigned)k, (b - a) / 1e6);
    errno = 0;
    if (!sendAll(req, out, k)) {
      int sendErrno = errno;
      Serial.printf("[%s] abort reason=SOCKET_SEND clip_byte=%llu request_range=%llu-%llu "
                    "request_elapsed=%.2f s bytes_sent=%llu errno=%d (%s); client disconnected or timed out\n",
                    x.what, (unsigned long long)off, (unsigned long long)start, (unsigned long long)end,
                    (esp_timer_get_time() - t0) / 1e6, (unsigned long long)x.bytes,
                    sendErrno, sendErrno ? strerror(sendErrno) : "not set");
      x.ok = false; break;
    }
    int64_t e = esp_timer_get_time();
    x.sdUs += b - a; x.sendUs += e - b;
    x.maxSdUs = max(x.maxSdUs, b - a); x.maxSendUs = max(x.maxSendUs, e - b);
    x.chunks++; x.bytes += k;
    off += k; left -= k;
  }
  rdr.close();
  x.totalUs = esp_timer_get_time() - t0;
  x.dropped = dropped - d0;
  xferReport(x);
  lastXfer = x;
  return x.ok ? ESP_OK : ESP_FAIL;
}

static esp_err_t serveFile(httpd_req_t *req, const String &path, const char *type) {
  File f = SD.open(path);
  if (!f) return sendErr(req, 404, "clip_not_found", "no such file");
  size_t n = f.size();
  uint8_t *b = (uint8_t *)ps_malloc(n ? n : 1);
  if (!b) { f.close(); return sendErr(req, 500, "storage_error", "out of memory"); }
  size_t got = f.read(b, n); f.close();
  httpd_resp_set_type(req, type);
  esp_err_t e = httpd_resp_send(req, (const char *)b, got);
  free(b);
  return e;
}

// /api/clips/{id}, /api/clips/{id}/ack, /api/clips/{id}/thumb
static bool parseClipUri(const char *uri, uint32_t *id, String *suffix) {
  const char *p = uri + strlen("/api/clips/");
  char digits[16]; int n = 0;
  while (*p >= '0' && *p <= '9' && n < 15) digits[n++] = *p++;
  digits[n] = 0;
  if (!n) return false;
  *id = atoi(digits);
  String rest(p);
  int q = rest.indexOf('?'); if (q >= 0) rest = rest.substring(0, q);
  *suffix = rest;
  return true;
}

static esp_err_t serveClip(httpd_req_t *req, uint32_t id) {
  return serveClipWith(req, id, apiOut, API_BUF, *apiReader);
}

// ---- parallel clip downloads ----
// esp_http_server runs one handler at a time. A clip body is handed to a
// worker task instead (httpd's async-request API), so the server goes back to
// accepting connections and up to XFER_WORKERS downloads run at once. Each TCP
// connection has its own 5.7 KB send buffer, so N connections put N times as
// much data in flight.
#define XFER_WORKERS 4
#define WORKER_OUT   (8 * 1024)       // send buffer per worker (internal RAM)
#define WORKER_RDR   (4 * 1024)       // SD read buffer per worker (internal RAM)
QueueHandle_t xferQ = nullptr;
volatile int xferActive = 0;

void xferWorker(void *) {
  uint8_t *out = (uint8_t *)heap_caps_malloc(WORKER_OUT, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  SegReader rdr(WORKER_RDR);
  for (;;) {
    XferJob j;
    xQueueReceive(xferQ, &j, portMAX_DELAY);
    xferActive++;
    esp_err_t r = serveClipWith(j.req, j.id, out, WORKER_OUT, rdr);
    xferActive--;
    if (r != ESP_OK) {
      // The header promised Content-Length bytes; if we stop short, the phone
      // would wait for the rest until it times out. Reset the connection so it
      // fails immediately and the app retries that chunk.
      int fd = httpd_req_to_sockfd(j.req);
      shutdown(fd, SHUT_RDWR);
      httpd_sess_trigger_close(api, fd);
    }
    httpd_req_async_handler_complete(j.req);
  }
}

static esp_err_t hClipGet(httpd_req_t *req) {
  uint32_t id; String sfx;
  if (!parseClipUri(req->uri, &id, &sfx)) return sendErr(req, 400, "bad_request", "bad clip id");
  if (sfx == "") {
    httpd_req_t *copy = nullptr;
    if (xferQ && uxQueueSpacesAvailable(xferQ) > 0 && httpd_req_async_handler_begin(req, &copy) == ESP_OK) {
      XferJob j = {copy, id};
      if (xQueueSend(xferQ, &j, 0) == pdTRUE) return ESP_OK;
      esp_err_t e = serveClip(copy, id);                       // queue filled up in between: serve it here
      httpd_req_async_handler_complete(copy);
      return e;
    }
    return serveClip(req, id);
  }
  if (sfx == "/thumb") return serveFile(req, clipPath(id, "jpg"), "image/jpeg");
  return sendErr(req, 404, "bad_request", "no such endpoint");
}

static esp_err_t hClipPost(httpd_req_t *req) {
  uint32_t id; String sfx;
  if (!parseClipUri(req->uri, &id, &sfx) || sfx != "/ack") return sendErr(req, 404, "bad_request", "no such endpoint");
  const char *err = "";
  ClipSummary sm;
  if (!getSummary(id, sm, &err)) return sendErr(req, errCode(err), err, "no such clip");
  File f = SD.open(clipPath(id, "ack"), FILE_WRITE); if (f) f.close();
  return sendJson(req, 200, clipJson(sm));
}

static esp_err_t hClipDelete(httpd_req_t *req) {
  uint32_t id; String sfx;
  if (!parseClipUri(req->uri, &id, &sfx) || sfx != "") return sendErr(req, 404, "bad_request", "no such endpoint");
  WCmd *c = new WCmd{id, xSemaphoreCreateBinary(), false};
  xQueueSend(cmdQ, &c, portMAX_DELAY);
  if (xSemaphoreTake(c->done, pdMS_TO_TICKS(3000)) != pdTRUE)
    return sendErr(req, 503, "busy", "writer did not answer");  // leak c on purpose: writer may still use it
  bool ok = c->ok;
  vSemaphoreDelete(c->done); delete c;
  dropClip(id);
  if (!ok) return sendErr(req, 404, "clip_not_found", "no such clip");
  char b[48]; snprintf(b, sizeof b, "{\"deleted\":\"%04lu\"}", (unsigned long)id);
  return sendJson(req, 200, String(b));
}

static esp_err_t hPreview(httpd_req_t *req) {
  if (camStandby) return sendErr(req, 503, "standby", "camera is cooling (heat test)");
  xSemaphoreTake(previewReady, 0);                          // clear a stale give
  previewWant = true;
  if (xSemaphoreTake(previewReady, pdMS_TO_TICKS(1500)) != pdTRUE) {
    previewWant = false;
    return sendErr(req, 503, "not_ready", "no frame from the camera");
  }
  httpd_resp_set_type(req, "image/jpeg");
  return httpd_resp_send(req, (const char *)previewBuf, previewLen);
}

// GET /bench/ram?mb=8 : N MB from RAM, same raw-send path as clips
static esp_err_t hBenchRam(httpd_req_t *req) {
  int mb = constrain(queryInt(req, "mb", 8), 1, 64);
  uint64_t total = (uint64_t)mb * 1024 * 1024;
  char hdr[160];
  int hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %llu\r\n\r\n",
                    (unsigned long long)total);
  if (!sendAll(req, (uint8_t *)hdr, hl)) return ESP_FAIL;
  XferStats x;
  strcpy(x.what, "httpd-ram");
  uint32_t d0 = dropped;
  int64_t t0 = esp_timer_get_time();
  x.ok = true;
  for (uint64_t left = total; left;) {
    size_t k = min((uint64_t)API_BUF, left);
    int64_t b = esp_timer_get_time();
    if (!sendAll(req, apiOut, k)) { x.ok = false; break; }
    int64_t e = esp_timer_get_time();
    x.sendUs += e - b; x.maxSendUs = max(x.maxSendUs, e - b);
    x.chunks++; x.bytes += k; left -= k;
  }
  x.totalUs = esp_timer_get_time() - t0;
  x.dropped = dropped - d0;
  xferReport(x);
  lastXfer = x;
  return x.ok ? ESP_OK : ESP_FAIL;
}

// GET /bench/sd?id=5&mb=8 : read N MB of a clip off the SD card and send nothing.
// SD speed with the recorder running, with Wi-Fi out of the picture.
static esp_err_t hBenchSd(httpd_req_t *req) {
  int id = queryInt(req, "id", -1), mb = constrain(queryInt(req, "mb", 8), 1, 64);
  const char *err = "";
  auto c = getClip(id, &err);
  if (!c) return sendErr(req, errCode(err), err, "no such clip (pass ?id=)");
  uint64_t want = min((uint64_t)mb * 1024 * 1024, c->bytes);
  XferStats x;
  snprintf(x.what, sizeof x.what, "sd-read %04d", id);
  uint32_t d0 = dropped;
  int64_t t0 = esp_timer_get_time();
  x.ok = true;
  for (uint64_t off = 0; off < want;) {
    if (captureStop) { x.ok = false; break; }                // shutting down
    size_t k = min((uint64_t)API_BUF, want - off);
    int64_t a = esp_timer_get_time();
    if (!clipRead(*c, off, apiOut, k, *apiReader)) { x.ok = false; break; }
    int64_t b = esp_timer_get_time();
    x.sdUs += b - a; x.maxSdUs = max(x.maxSdUs, b - a);
    x.chunks++; x.bytes += k; off += k;
    // With the camera idle the card never makes us wait, and a loop that never
    // blocks starves IDLE0 until the task watchdog resets the hat. One tick
    // per chunk is enough to feed it.
    vTaskDelay(1);
  }
  apiReader->close();
  x.totalUs = esp_timer_get_time() - t0;
  x.dropped = dropped - d0;
  xferReport(x);
  lastXfer = x;
  return sendJson(req, 200, xferJson(x));
}

// GET /admin/camera                       -> current settings
// GET /admin/camera?contrast=2&brightness=-1&saturation=2&ae=0&sensor=1
//   Changes take effect on the next frame; grab /api/preview to see them and
//   /admin/table for the green %. Copy the values you like into CAM_* above.
static esp_err_t hCamera(httpd_req_t *req) {
  auto clampStep = [](int v) { return v < -2 ? -2 : v > 2 ? 2 : v; };
  const int NONE = -99;
  int v;
  bool changed = false;
  if ((v = queryInt(req, "brightness", NONE)) != NONE) { camBrightness = clampStep(v); changed = true; }
  if ((v = queryInt(req, "contrast", NONE)) != NONE) { camContrast = clampStep(v); changed = true; }
  if ((v = queryInt(req, "saturation", NONE)) != NONE) { camSaturation = clampStep(v); changed = true; }
  if ((v = queryInt(req, "ae", NONE)) != NONE) { camAe = clampStep(v); changed = true; }
  if ((v = queryInt(req, "gain", NONE)) != NONE) {
    int g = 2; while (g < 128 && g < v) g <<= 1;            // the sensor only has 2x, 4x ... 128x
    camGainX = g; changed = true;
  }
  if ((v = queryInt(req, "sensor", NONE)) != NONE) { sensorColor = v != 0; changed = true; }
  if (changed) applyCameraTuning();
  sensor_t *cs = esp_camera_sensor_get();
  if ((v = queryInt(req, "vflip", NONE)) != NONE && cs) { camVflip = v != 0; cs->set_vflip(cs, camVflip); }
  if ((v = queryInt(req, "hmirror", NONE)) != NONE && cs) { camHmirror = v != 0; cs->set_hmirror(cs, camHmirror); }
  char b[300];
  snprintf(b, sizeof b, "{\"sensor\":%s,\"brightness\":%d,\"contrast\":%d,\"saturation\":%d,\"ae\":%d,"
           "\"gain\":%d,\"vflip\":%d,\"hmirror\":%d,\"green_pct\":%.1f,\"table\":%s,\"recording\":%s}", sensorColor ? "true" : "false",
           camBrightness, camContrast, camSaturation, camAe, camGainX, camVflip, camHmirror, greenPermille / 10.0,
           tableDetected ? "true" : "false", recordingActive ? "true" : "false");
  return sendJson(req, 200, String(b));
}

// GET /admin/speed                         -> frame-rate settings and what they achieve
// GET /admin/speed?xclk=20&mul=200&pclk=4&maxexp=744&band=60&q=12
//   Any subset; 0 = the driver's value. fps/kb/luma are averaged over 1 s, so
//   wait ~2 s after a change before reading them. The /live page drives this.
static esp_err_t hSpeed(httpd_req_t *req) {
  const int NONE = -99;
  int v;
  bool changed = false;
  if ((v = queryInt(req, "xclk", NONE)) != NONE) { camXclkMhz = constrain(v, 6, 24); changed = true; }
  if ((v = queryInt(req, "mul", NONE)) != NONE) { camPllMul = v ? constrain(v, 100, 252) : 0; changed = true; }
  if ((v = queryInt(req, "pclk", NONE)) != NONE) { camPclkDiv = v ? constrain(v, 2, 16) : 0; changed = true; }
  if ((v = queryInt(req, "hts", NONE)) != NONE) { camHts = v ? constrain(v, 1600, 3200) : 0; changed = true; }
  if ((v = queryInt(req, "vts", NONE)) != NONE) { camVts = v ? constrain(v, 744, 3000) : 0; changed = true; }
  if ((v = queryInt(req, "maxexp", NONE)) != NONE) { camMaxExp = v ? constrain(v, 100, 4000) : 0; changed = true; }
  if ((v = queryInt(req, "band", NONE)) != NONE) { camBand = (v == 50 || v == 60 || v == -1) ? v : 0; changed = true; }
  if ((v = queryInt(req, "q", NONE)) != NONE) { camJpegQ = constrain(v, 8, 30); changed = true; }
  if (changed) applySpeed();
  sensor_t *s = esp_camera_sensor_get();
  int hts = 0, vts = 0, expo = 0, gain = 0, drive = 0;
  if (s && isOV5640) {                                        // what the sensor is actually doing
    hts = s->get_reg(s, 0x380C, 0xFFFF);
    vts = s->get_reg(s, 0x380E, 0xFFFF);
    expo = s->get_reg(s, 0x3500, 0xFFFFFF) >> 4;              // lines
    gain = s->get_reg(s, 0x350A, 0xFFFF) & 0x3FF;             // 16 = 1x
    drive = ((s->get_reg(s, 0x302C, 0xFF) >> 6) & 3) + 1;     // 00=1x ... 11=4x
  }
  char b[640];
  snprintf(b, sizeof b, "{\"ov5640\":%s,\"pid\":%d,\"xclk\":%d,\"mul\":%d,\"pclk\":%d,\"hts_set\":%d,\"vts_set\":%d,\"maxexp\":%d,\"band\":%d,\"q\":%d,"
           "\"sensor_fps\":%.1f,\"rec_fps\":%.1f,\"frame_kb\":%.1f,\"luma\":%lu,\"hts\":%d,\"vts\":%d,\"exposure\":%d,"
           "\"gain_x\":%.1f,\"drive_x\":%d,\"contrast\":%lu,\"clip_pm\":%lu,\"dark_pm\":%lu,\"temp_c\":%.1f,\"throttled\":%s,\"edge_glow\":%ld,\"dropped\":%lu,\"recording\":%s,\"table\":%s}",
           isOV5640 ? "true" : "false", s ? s->id.PID : 0, camXclkMhz, camPllMul, camPclkDiv, camHts, camVts, camMaxExp, camBand, camJpegQ,
           rateSensorFps, rateRecFps, rateFrameKB, (unsigned long)detLuma, hts, vts, expo, gain / 16.0f, drive,
           (unsigned long)detContrast, (unsigned long)detClipPm, (unsigned long)detDarkPm,
           chipTempC, thermalLevel ? "true" : "false", (long)detEdgeGlow,
           (unsigned long)dropped, recordingActive ? "true" : "false", tableDetected ? "true" : "false");
  return sendJson(req, 200, String(b));
}

// Heat test. GET /admin/snapshot[?do=cool|shot|resume] -> state + snapshot list
//            GET /api/snapshot?slot=N                -> that snapshot's JPEG
static esp_err_t hSnapshot(httpd_req_t *req) {
  char act[12] = "";
  size_t ql = httpd_req_get_url_query_len(req);
  if (ql > 0 && ql < 64) {
    char q[64]; httpd_req_get_url_query_str(req, q, sizeof q);
    httpd_query_key_value(q, "do", act, sizeof act);
  }
  if (!strcmp(act, "cool")) camCool();
  else if (!strcmp(act, "shot")) takeSnapshot();
  else if (!strcmp(act, "resume")) camResume();
  String j = "{\"state\":\"";
  j += snapAfterUs >= 0 ? "capturing" : camStandby ? "cooling" : "running";
  j += "\",\"standby_s\":" + String(camStandby ? (millis() - standbySinceMs) / 1000 : 0);
  j += ",\"temp_c\":" + String(chipTempC, 1) + ",\"snaps\":[";
  uint32_t n = min(snapCount, (uint32_t)SNAP_SLOTS);
  for (uint32_t k = 0; k < n; k++) {                        // newest first
    int slot = (snapCount - 1 - k) % SNAP_SLOTS;
    const Snap &sn = snaps[slot];
    char b[260];
    snprintf(b, sizeof b, "%s{\"slot\":%d,\"id\":%lu,\"cooled\":%s,\"standby_s\":%lu,\"temp_c\":%.1f,\"gain_x\":%.1f,"
             "\"exposure\":%d,\"luma\":%d,\"glow\":%d,\"ago_s\":%lu,\"kb\":%u}", k ? "," : "", slot, (unsigned long)sn.id,
             sn.cooled ? "true" : "false", (unsigned long)sn.standbySec, sn.tempC, sn.gainX, sn.expo, sn.luma, sn.glow,
             (unsigned long)((millis() - sn.atMs) / 1000), (unsigned)(sn.len / 1024));
    j += b;
  }
  j += "]}";
  return sendJson(req, 200, j);
}

static esp_err_t hSnapImg(httpd_req_t *req) {
  int slot = queryInt(req, "slot", -1);
  if (slot < 0 || slot >= SNAP_SLOTS || !snaps[slot].buf || !snaps[slot].len)
    return sendErr(req, 404, "not_found", "no snapshot in that slot");
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, (const char *)snaps[slot].buf, snaps[slot].len);
}

// GET /live : a page that shows what the camera sees (~5 frames/s from
// /api/preview), whether it counts as the table, and sliders for the sensor
// settings. Open it in a phone or laptop browser on the CapSure network.
// LIVE_HTML lives in live_page.h: the Arduino IDE's prototype scanner can trip over raw strings in an .ino.

static esp_err_t hLive(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html");
  // The page changes with each firmware; without this, phones keep showing an old copy.
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, LIVE_HTML, sizeof(LIVE_HTML) - 1);
}

static esp_err_t hTable(httpd_req_t *req) {
  char b[200];
  snprintf(b, sizeof b, "{\"detected\":%s,\"green_pct\":%.1f,\"decode_ms\":%lu,\"checks\":%lu,"
           "\"on_pct\":%d,\"off_pct\":%d}", tableDetected ? "true" : "false", greenPermille / 10.0,
           (unsigned long)detectMs, (unsigned long)detectChecks, GREEN_ON_PCT, GREEN_OFF_PCT);
  return sendJson(req, 200, String(b));
}

static esp_err_t hLast(httpd_req_t *req) { return sendJson(req, 200, xferJson(lastXfer)); }

static esp_err_t hRadioGet(httpd_req_t *req) { return sendJson(req, 200, radioJson()); }

// POST /admin/radio?ch=11&bw=40&tx=15 : reply, then restart the AP on that
// channel. tx (dBm, 2-20) is optional; without it the power stays as it is.
static esp_err_t hRadioSet(httpd_req_t *req) {
  int ch = queryInt(req, "ch", -1), bw = queryInt(req, "bw", 20), tx = queryInt(req, "tx", -1);
  if (ch < 1 || ch > 13 || (bw != 20 && bw != 40)) return sendErr(req, 400, "bad_request", "ch 1-13, bw 20|40");
  if (tx != -1 && (tx < 2 || tx > 20)) return sendErr(req, 400, "bad_request", "tx 2-20 dBm");
  reqChannel = ch; reqBw = bw;
  if (tx != -1) txQdbm = tx * 4;
  esp_err_t e = sendJson(req, 200, "{\"ok\":true,\"channel\":" + String(ch) + ",\"bw\":" + String(bw) +
                                   ",\"tx_dbm\":" + String(txQdbm / 4.0f, 1) + "}");
  xTaskCreatePinnedToCore(radioTask, "radio", 4096, nullptr, 3, nullptr, 0);
  return e;
}

void requestSave(int64_t T);
static esp_err_t hSave(httpd_req_t *req) {
  requestSave(esp_timer_get_time());
  return sendJson(req, 200, "{\"ok\":true,\"note\":\"clip appears in /api/clips in ~2-3 s\"}");
}

static void regUri(const char *uri, httpd_method_t m, HandlerFn h) {
  httpd_uri_t u = {};
  u.uri = uri; u.method = m; u.handler = h; u.user_ctx = nullptr;
  httpd_register_uri_handler(api, &u);
}

void startApi() {
  apiOut = (uint8_t *)heap_caps_malloc(API_BUF, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  memset(apiOut, 0xA5, API_BUF);
  apiReader = new SegReader(4 * 1024);

  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  cfg.ctrl_port = 32768;
  cfg.core_id = 0;                                          // radio core
  cfg.stack_size = 8192;
  cfg.max_uri_handlers = 24;
  cfg.lru_purge_enable = true;
  cfg.send_wait_timeout = 10;
  cfg.recv_wait_timeout = 10;
  cfg.uri_match_fn = httpd_uri_match_wildcard;
  cfg.max_open_sockets = 8;                                  // 4 parallel downloads + status/listing
  if (httpd_start(&api, &cfg) != ESP_OK) { Serial.println("httpd start FAILED"); return; }
  xferQ = xQueueCreate(XFER_WORKERS * 2, sizeof(XferJob));
  for (int i = 0; i < XFER_WORKERS; i++) {
    char name[12]; snprintf(name, sizeof name, "xfer%d", i);
    xTaskCreatePinnedToCore(xferWorker, name, 6144, nullptr, 5, nullptr, 0);   // radio core, same prio as httpd
  }
  Serial.printf("clip downloads: %d parallel workers\n", XFER_WORKERS);

  regUri("/api/status", HTTP_GET, hStatus);
  regUri("/status", HTTP_GET, hStatus);                        // alias for the app's Wi-Fi test screen
  regUri("/api/time", HTTP_POST, hTime);
  regUri("/api/clips", HTTP_GET, hClips);
  regUri("/api/clips/*", HTTP_GET, hClipGet);
  regUri("/api/clips/*", HTTP_POST, hClipPost);
  regUri("/api/clips/*", HTTP_DELETE, hClipDelete);
  regUri("/api/preview", HTTP_GET, hPreview);
  regUri("/bench/ram", HTTP_GET, hBenchRam);
  regUri("/bench", HTTP_GET, hBenchRam);                       // alias for the app's Wi-Fi test screen
  regUri("/admin/radio", HTTP_GET, hRadioGet);
  regUri("/admin/radio", HTTP_POST, hRadioSet);
  regUri("/admin/save", HTTP_POST, hSave);
  regUri("/admin/last", HTTP_GET, hLast);
  regUri("/admin/table", HTTP_GET, hTable);
  regUri("/admin/camera", HTTP_GET, hCamera);
  regUri("/admin/speed", HTTP_GET, hSpeed);
  regUri("/admin/snapshot", HTTP_GET, hSnapshot);
  regUri("/api/snapshot", HTTP_GET, hSnapImg);
  regUri("/live", HTTP_GET, hLive);
  regUri("/bench/sd", HTTP_GET, hBenchSd);
  Serial.println("httpd on :80");
}

// =====================================================================
//             port 8080: Arduino WebServer (comparison only)
// =====================================================================
WebServer web(8080);
uint8_t *webOut;
SegReader *webReader;

// write everything or give up; returns false if the client went away
static bool webWriteAll(WiFiClient &cl, const uint8_t *b, size_t n) {
  int64_t start = esp_timer_get_time();
  while (n && cl.connected()) {
    size_t k = cl.write(b, n);
    if (!k) {
      if (esp_timer_get_time() - start > 10000000) return false;   // 10 s with no progress
      delay(1); continue;
    }
    b += k; n -= k; start = esp_timer_get_time();
  }
  return n == 0;
}

void webRam() {
  int mb = web.hasArg("mb") ? constrain((int)web.arg("mb").toInt(), 1, 64) : 8;
  size_t total = (size_t)mb * 1024 * 1024;
  web.setContentLength(total);
  web.send(200, "application/octet-stream", "");
  WiFiClient cl = web.client();
  XferStats x;
  strcpy(x.what, "web-ram");
  uint32_t d0 = dropped;
  int64_t t0 = esp_timer_get_time();
  x.ok = true;
  for (size_t sent = 0; sent < total;) {
    size_t k = min((size_t)IO_BUF, total - sent);
    int64_t b = esp_timer_get_time();
    if (!webWriteAll(cl, webOut, k)) { x.ok = false; break; }
    int64_t e = esp_timer_get_time();
    x.sendUs += e - b; x.maxSendUs = max(x.maxSendUs, e - b);
    x.chunks++; x.bytes += k; sent += k;
  }
  x.totalUs = esp_timer_get_time() - t0;
  x.dropped = dropped - d0;
  xferReport(x);
  lastXfer = x;
}

// GET /clip?id=5[&mb=8] : the clip (or its first N MB) off the SD card
void webClip() {
  const char *err = "";
  auto c = getClip(web.arg("id").toInt(), &err);
  if (!c) { web.send(404, "application/json", "{\"error\":\"clip_not_found\",\"message\":\"no such clip\"}"); return; }
  uint64_t want = c->bytes;
  if (web.hasArg("mb")) want = min(want, (uint64_t)constrain((int)web.arg("mb").toInt(), 1, 512) * 1024 * 1024);
  web.setContentLength(want);
  web.send(200, "application/x-capsure-clip", "");
  WiFiClient cl = web.client();
  XferStats x;
  snprintf(x.what, sizeof x.what, "web-sd %04lu", (unsigned long)c->id);
  uint32_t d0 = dropped;
  int64_t t0 = esp_timer_get_time();
  x.ok = true;
  for (uint64_t off = 0; off < want;) {
    if (captureStop) { x.ok = false; break; }                // shutting down
    size_t k = min((uint64_t)IO_BUF, want - off);
    int64_t a = esp_timer_get_time();
    if (!clipRead(*c, off, webOut, k, *webReader)) { x.ok = false; break; }
    int64_t b = esp_timer_get_time();
    if (!webWriteAll(cl, webOut, k)) { x.ok = false; break; }
    int64_t e = esp_timer_get_time();
    x.sdUs += b - a; x.sendUs += e - b;
    x.maxSdUs = max(x.maxSdUs, b - a); x.maxSendUs = max(x.maxSendUs, e - b);
    x.chunks++; x.bytes += k; off += k;
  }
  webReader->close();
  x.totalUs = esp_timer_get_time() - t0;
  x.dropped = dropped - d0;
  xferReport(x);
  lastXfer = x;
}

void webTask(void *) {
  for (;;) { web.handleClient(); vTaskDelay(1); }
}

void startWeb() {
  webOut = (uint8_t *)heap_caps_malloc(IO_BUF, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  memset(webOut, 0x5A, IO_BUF);
  webReader = new SegReader();
  web.on("/ram", HTTP_GET, webRam);
  web.on("/clip", HTTP_GET, webClip);
  web.begin();
  xTaskCreatePinnedToCore(webTask, "web8080", 8192, nullptr, 4, nullptr, 0);
  Serial.println("WebServer on :8080");
}

// ------------------------- setup / loop -------------------------
void IRAM_ATTR onSaveButton() { btnT = esp_timer_get_time(); btnFlag = true; btnIrqs++; }

void requestSave(int64_t T) {
  portENTER_CRITICAL(&saveMux);
  if (nPending < 8) pendingT[nPending++] = T;
  portEXIT_CRITICAL(&saveMux);
  Serial.printf(">>> Save requested at t=%.2f s (clip finalizes in ~2 s) | table %s, green %.1f%%\n",
                T / 1e6, tableDetected ? "DETECTED" : "not detected", greenPermille / 10.0);
}

// Build-time network settings. These are baked into the Arduino core's
// precompiled libraries; small TCP buffers cap throughput no matter the radio.
void printNetConfig() {
  Serial.println("---- network build config ----");
#ifdef CONFIG_LWIP_TCP_SND_BUF_DEFAULT
  Serial.printf("  TCP send buffer (TCP_SND_BUF)     %d bytes\n", CONFIG_LWIP_TCP_SND_BUF_DEFAULT);
#endif
#ifdef CONFIG_LWIP_TCP_WND_DEFAULT
  Serial.printf("  TCP receive window (TCP_WND)      %d bytes\n", CONFIG_LWIP_TCP_WND_DEFAULT);
#endif
#ifdef CONFIG_LWIP_TCP_MSS
  Serial.printf("  TCP MSS                           %d bytes\n", CONFIG_LWIP_TCP_MSS);
#endif
#ifdef CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM
  Serial.printf("  Wi-Fi static RX buffers           %d\n", CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM);
#endif
#ifdef CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM
  Serial.printf("  Wi-Fi dynamic RX buffers          %d\n", CONFIG_ESP_WIFI_DYNAMIC_RX_BUFFER_NUM);
#endif
#ifdef CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM
  Serial.printf("  Wi-Fi dynamic TX buffers          %d\n", CONFIG_ESP_WIFI_DYNAMIC_TX_BUFFER_NUM);
#endif
#ifdef CONFIG_ESP_WIFI_AMPDU_TX_ENABLED
  Serial.println("  Wi-Fi AMPDU TX                    enabled");
#else
  Serial.println("  Wi-Fi AMPDU TX                    disabled");
#endif
#ifdef CONFIG_ESP_WIFI_TX_BA_WIN
  Serial.printf("  Wi-Fi TX block-ack window         %d\n", CONFIG_ESP_WIFI_TX_BA_WIN);
#endif
#ifdef CONFIG_SPIRAM_TRY_ALLOCATE_WIFI_LWIP
  Serial.println("  Wi-Fi/lwIP buffers in PSRAM       yes (slower)");
#endif
  Serial.printf("  CPU %lu MHz, PSRAM %u KB\n", (unsigned long)getCpuFrequencyMhz(), (unsigned)(ESP.getPsramSize() / 1024));
  Serial.printf("  camera target %d fps, SD/socket chunk %d KB\n", TARGET_FPS, IO_BUF / 1024);
  Serial.println("------------------------------");
}

// With a switch, the AP follows it. Without one, setup starts the AP and the
// loop leaves it up. Servers start the first time the AP comes up.
bool apOn = false, serversStarted = false;

void apStart() {
  WiFi.mode(WIFI_AP);
  applyRadio(reqChannel, reqBw);
  // The phone is normally nearby. Low TX power keeps the ESP from conducting
  // unnecessary heat into the adjacent camera module.
  applyTxPower();
  Serial.print(">>> Wi-Fi ON, AP up, IP: "); Serial.println(WiFi.softAPIP());
  if (!serversStarted) { startApi(); if (ENABLE_WEB8080) startWeb(); serversStarted = true; }
  apOn = true;
}

void apStop() {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  Serial.println(">>> Wi-Fi OFF (radio powered down)");
  apOn = false;
}

// 'x' on serial. Each step makes sure nothing is still writing before the
// next runs, so the card is never unmounted mid-write.
void safeShutdown() {
  Serial.println(">>> Shutting down safely...");

  // 1. A save needs ~200 ms of footage after the press plus a segment boundary
  //    (up to ~2 s), so keep recording until any pending save is written.
  uint32_t t0 = millis();
  int pending;
  for (;;) {
    portENTER_CRITICAL(&saveMux); pending = nPending; portEXIT_CRITICAL(&saveMux);
    if (!pending || millis() - t0 > 5000) break;
    delay(50);
  }
  if (pending) Serial.printf("    WARNING: %d save(s) did not finish in 5 s and are lost\n", pending);
  else Serial.println("    1/5 no saves pending");

  // 2. Stop camera, mic and detector; frames already captured still reach the queue.
  captureStop = true;
  delay(300);
  Serial.println("    2/5 camera + mic stopped");

  // 3. Writer empties the queue and closes the open segment.
  writerStop = true;
  t0 = millis();
  while (!writerDone && millis() - t0 < 10000) delay(20);
  Serial.printf("    3/5 %s (%lu dropped frames this session)\n",
                writerDone ? "all buffered footage written, segment closed" : "WARNING: writer did not finish in 10 s",
                (unsigned long)dropped);

  // 4. Network off. Running transfers saw captureStop and stopped reading SD.
  if (serversStarted) { httpd_stop(api); if (ENABLE_WEB8080) web.stop(); }
  delay(200);
  if (apOn) apStop();
  Serial.println("    4/5 servers and Wi-Fi off");

  // 5. Card unmounted, optional LED off.
  SD.end();
  if (LED_ENABLED) digitalWrite(LED_PIN, LOW);
  Serial.println("    5/5 SD card unmounted");

  // Deep sleep: nothing runs. The save button (D0 = GPIO1, an RTC pin) wakes
  // it by pulling LOW; waking is a fresh boot, so recording starts again.
  Serial.println(">>> SAFE TO UNPLUG. Or press the save button to wake and start recording again.");
  Serial.println("    (USB serial disconnects while asleep; re-open the Serial Monitor after waking.)");
  Serial.flush();
  while (digitalRead(SAVE_PIN) == LOW) delay(10);            // don't wake straight away if it's held
  delay(50);
  rtc_gpio_pullup_en((gpio_num_t)SAVE_PIN);
  rtc_gpio_pulldown_dis((gpio_num_t)SAVE_PIN);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)SAVE_PIN, 0);
  esp_deep_sleep_start();
}

bool wifiSwitchOn() { return !WIFI_SWITCH_ENABLED || digitalRead(WIFI_SW_PIN) == LOW; }

// Push the color settings to the sensor. With sensorColor off, everything
// goes back to neutral and correction happens in software instead.
void applyCameraTuning() {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  bool on = sensorColor;
  s->set_brightness(s, on ? camBrightness : 0);
  s->set_contrast(s, on ? camContrast : 0);
  s->set_saturation(s, on ? camSaturation : 0);
  s->set_ae_level(s, on ? camAe : 0);
  // gainceiling_t: 0 = 2x, 1 = 4x ... 6 = 128x -- but only on the OV2640.
  // The OV5640/OV3660 drivers write the value straight into the sensor's gain
  // limit (0x3A18, 16 = 1x), so passing 6 there capped gain at 0.4x: no
  // amplification at all, which made every clip near-black. Give those
  // sensors the real gain, in 1/16 steps (max 1023 = ~64x).
  int gi = 0; while (gi < 6 && (2 << gi) < camGainX) gi++;
  bool realGain = s->id.PID == 0x5640 || s->id.PID == 0x3660;
  // Gain is exposure, not a color filter: keep it in raw mode too, so the
  // /live "raw" toggle shows only what brightness/contrast/saturation/ae do.
  int ceiling = realGain ? min(camGainX * 16, 1023) : (on ? gi : 2);
  s->set_gainceiling(s, (gainceiling_t)ceiling);
  s->set_whitebal(s, 1); s->set_awb_gain(s, 1); s->set_wb_mode(s, 0);
  s->set_raw_gma(s, 1); s->set_lenc(s, 1);
  s->set_aec2(s, 0);                       // no night mode: it stretches frames in dim light and drops the fps
  Serial.printf("camera color: %s (brightness %d, contrast %d, saturation %d, ae %d, gain cap %dx)\n",
                on ? "corrected on the sensor" : "raw (software correction)",
                camBrightness, camContrast, camSaturation, camAe, realGain ? ceiling / 16 : 2 << gi);
}

// Push the frame-rate settings (CAM_PLL_MUL etc.). Call after set_framesize,
// which resets the sensor PLL to the driver's values.
void applySpeed() {
  sensor_t *s = esp_camera_sensor_get();
  if (!s) return;
  s->set_xclk(s, LEDC_TIMER_0, camXclkMhz);
  s->set_quality(s, camJpegQ);
  // The custom timing below was tuned for 1280x720. VGA must keep the sensor
  // driver's normal timing; applying HD HTS/VTS values at VGA can stop frames.
  if (isOV5640 && CAM_FRAMESIZE == FRAMESIZE_HD) {
    // Same call the driver makes for JPEG at 1280x720, with our multiplier and
    // divider. When throttled for heat, a slower clock (see THERM_PLL_MUL).
    int mul = camPllMul ? camPllMul : 200;
    if (thermalLevel && THERM_PLL_MUL < mul) mul = THERM_PLL_MUL;
    s->set_pll(s, 0, mul, 4, 0, 2, 2, 1, camPclkDiv ? camPclkDiv : 4);
    int hts = camHts ? camHts : 2644;
    s->set_reg(s, 0x380C, 0xFFFF, hts);                       // line length (HTS)
    s->set_reg(s, 0x380E, 0xFFFF, camVts ? camVts : 744);    // frame length (VTS); driver: 744
    int me = camMaxExp ? camMaxExp : camVts ? camVts - 8 : 984;
    s->set_reg(s, 0x3A02, 0xFFFF, me);                        // max exposure, 60 Hz mode
    s->set_reg(s, 0x3A14, 0xFFFF, me);                        // max exposure, 50 Hz mode
    // Flicker filter: exposure moves in whole flicker periods (1/120 s for
    // 60 Hz mains). The driver's steps (246 / 295 lines) assume its own clocks,
    // so work them out from our line time. Sensor clock = xclk * mul / 80 MHz
    // (driver formula; matched the measured 35 us lines at 20 MHz x240, HTS 2200).
    float lineUs = hts / (camXclkMhz * (float)mul / 80.0f);
    int step60 = (int)(8333.0f / lineUs), step50 = (int)(10000.0f / lineUs);
    s->set_reg(s, 0x3A0A, 0xFFFF, step60);                    // 60 Hz band step, lines
    s->set_reg(s, 0x3A08, 0xFFFF, step50);                    // 50 Hz band step, lines
    s->set_reg(s, 0x3A0D, 0xFF, max(1, me / step60));         // bands that fit in max exposure
    s->set_reg(s, 0x3A0E, 0xFF, max(1, me / step50));
    if (camBand == -1) s->set_reg(s, 0x3A00, 0x20, 0x00);     // banding filter off
    else {
      s->set_reg(s, 0x3A00, 0x20, 0x20);
      s->set_reg(s, 0x3C00, 0x04, camBand == 50 ? 0x04 : camBand == 60 ? 0x00 : 0x04);   // bit 2: 50 Hz
    }
  }
  Serial.printf("camera speed: xclk %d MHz, %s, jpeg q %d\n", camXclkMhz,
                isOV5640 && CAM_FRAMESIZE == FRAMESIZE_HD ? "custom HD timing" : "sensor driver timing",
                camJpegQ);
  if (thermalLevel) Serial.printf("  THROTTLED for heat: sensor PLL x%d\n", THERM_PLL_MUL);
}

// ---- heat test ----
// OV5640 software standby (0x3008 = 0x42) stops the sensor so it cools while
// the ESP keeps running; registers are kept, so waking (0x02) is instant.
void camCool() {
  if (camStandby) return;
  setRecording(false, "heat test: camera in standby to cool");
  camStandby = true;
  vTaskDelay(pdMS_TO_TICKS(100));                          // let the camera task stop grabbing
  sensor_t *s = esp_camera_sensor_get();
  if (s && hasStandby) s->set_reg(s, 0x3008, 0xFF, 0x42);
  standbySinceMs = millis();
  Serial.printf(">>> heat test: camera OFF to cool (chip %.1f C). 'p' = snapshot, 'r' = resume.\n", chipTempC);
}

void camWake() {
  sensor_t *s = esp_camera_sensor_get();
  if (s && hasStandby) s->set_reg(s, 0x3008, 0xFF, 0x02);
  camStandby = false;
}

// One frame into the next snapshot slot. From standby: wake, wait
// SNAP_SETTLE_MS for exposure, grab, and go back to standby (see loop()).
void takeSnapshot() {
  if (snapAfterUs >= 0 || snapDone) return;               // one at a time
  snapCooled = camStandby;
  snapStandbySec = camStandby ? (millis() - standbySinceMs) / 1000 : 0;
  snapTempC = chipTempC;
  snapSlot = snapCount % SNAP_SLOTS;
  if (snapCooled) camWake();
  snapAfterUs = esp_timer_get_time() + (snapCooled ? SNAP_SETTLE_MS * 1000LL : 0);
  Serial.printf(">>> heat test: snapshot %s (chip %.1f C)...\n",
                snapCooled ? "after cooling, waking the camera" : "while running", snapTempC);
}

void camResume() {
  snapAfterUs = -1;
  if (camStandby) camWake();
  setRecording(!TABLE_GATES_RECORDING || tableDetected, "heat test over, camera back on");
}

// Called from loop() once the camera task has copied the frame.
void finishSnapshot() {
  Snap &sn = snaps[snapSlot];
  sn.id = snapCount + 1; sn.cooled = snapCooled; sn.standbySec = snapStandbySec; sn.tempC = snapTempC;
  sn.atMs = millis(); sn.luma = 0; sn.glow = 0;
  sensor_t *s = esp_camera_sensor_get();
  sn.gainX = 0; sn.expo = 0;
  if (s && hasStandby) {                                   // same AEC registers on both
    sn.gainX = (s->get_reg(s, 0x350A, 0xFFFF) & 0x3FF) / 16.0f;
    sn.expo = s->get_reg(s, 0x3500, 0xFFFFFF) >> 4;
  }
  if (snapCooled) {                                        // back to cooling right away
    camStandby = true;
    if (s && hasStandby) s->set_reg(s, 0x3008, 0xFF, 0x42);
  }
  if (snap565 && JPG_TO_565(sn.buf, sn.len, snap565, 3)) { // brightness and left-right glow, like the detector
    uint32_t sum = 0, l = 0, r = 0, ln = 0;
    uint8_t R, G, B;
    for (int i = 0; i < DET_W * DET_H; i++) {
      unpack565(snap565 + 2 * i, R, G, B);
      uint32_t y = (R * 77 + G * 150 + B * 29) >> 8;
      sum += y;
      int col = i % DET_W;
      if (col < DET_W / 4) { l += y; ln++; } else if (col >= DET_W - DET_W / 4) r += y;
    }
    sn.luma = sum / (DET_W * DET_H);
    if (ln) sn.glow = (int)(l / ln) - (int)(r / ln);
  }
  snapCount++;
  snapDone = false;
  Serial.printf(">>> heat test: snapshot #%lu %s | chip %.1f C | gain %.1fx | exposure %d lines | brightness %d | left-right %+d | %u KB. See /live.\n",
                (unsigned long)sn.id, sn.cooled ? "COOLED" : "HOT", sn.tempC, sn.gainX, sn.expo, sn.luma, sn.glow, (unsigned)(sn.len / 1024));
}

void fail(const char *msg) { for (;;) { Serial.println(msg); delay(3000); } }

void setup() {
  Serial.begin(115200); delay(2000);
  if (LED_ENABLED) { pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, LOW); }
  pinMode(SAVE_PIN, INPUT_PULLUP);
  if (WIFI_SWITCH_ENABLED) pinMode(WIFI_SW_PIN, INPUT_PULLUP);
  // SHUTDOWN_PIN / PWR_HOLD_PIN: reserved, intentionally not configured yet
  crcInit();
  bootId = esp_random();
  // Any reset that kept power (deep sleep, crash, watchdog, re-upload) leaves the
  // RTC counting, and the system clock with it. Only a cold power-on or a
  // brownout loses the time; then clips wait for the phone as before.
  {
    esp_reset_reason_t why = esp_reset_reason();
    bool keptPower = why != ESP_RST_POWERON && why != ESP_RST_BROWNOUT && why != ESP_RST_UNKNOWN;
    if (!keptPower) rtcClockMagic = 0;
    if (keptPower && rtcClockMagic == RTC_CLOCK_MAGIC) {
      struct timeval tv;
      gettimeofday(&tv, nullptr);
      int64_t nowMs = (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
      if (nowMs > 1700000000000LL) {
        clockOffsetMs = nowMs - esp_timer_get_time() / 1000;
        clockSet = true;
        Serial.printf("clock kept through reset (reason %d)\n", (int)why);
      } else {
        rtcClockMagic = 0;
      }
    }
  }

  SPI.begin(7, 8, 9, 21);
  // A card interrupted mid-write (e.g. by a re-upload) can refuse the first try.
  // Start at 20 MHz and retry at progressively lower speeds if it won't mount.
  // Not 40 MHz: SD cards in SPI mode are only specified to 25 MHz (the library
  // never switches them to high-speed mode), and pins 7/8/9 go through the
  // GPIO matrix rather than the fast SPI IOMUX pins. 40 MHz mounted fine but
  // failed under sustained recording writes. 480p needs ~0.6 MB/s; 20 MHz is plenty.
  const uint32_t sdHz[] = {20000000, 10000000, 4000000, 4000000};
  bool sdOk = false;
  for (int attempt = 0; attempt < 8 && !sdOk; attempt++) {
    uint32_t hz = sdHz[min(attempt / 2, 3)];
    // max_files: the library default is 5, and the recorder (1) + each
    // download worker (1 each) + indexing/thumbs/acks all hold files open.
    sdOk = SD.begin(21, SPI, hz, "/sd", SD_MAX_FILES);
    Serial.printf("SD mount at %lu MHz: %s\n", (unsigned long)(hz / 1000000), sdOk ? "OK" : "failed");
    if (!sdOk) { SD.end(); delay(300); }
  }
  if (!sdOk) fail("SD mount FAILED: power-cycle the board (unplug USB) and reseat the card");
  const char *types[] = {"none", "MMC", "SD", "SDHC/SDXC", "unknown"};
  uint8_t ct = SD.cardType();
  Serial.printf("SD card: %s, %llu MB\n", types[min((int)ct, 4)], SD.cardSize() / (1024ULL * 1024));
  Serial.printf("[heap] after SD mount: %u internal free\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  wbuf = (uint8_t *)malloc(WBUF_SIZE);
  curIdx.reserve(256);
  recoverCard();
  // Snapshot before capture starts. FAT free-space queries can block for seconds.
  uint64_t totalBytes = SD.totalBytes(), usedBytes = SD.usedBytes();
  storageTotalMb = totalBytes / (1024 * 1024);
  storageFreeMb = (totalBytes >= usedBytes ? totalBytes - usedBytes : 0) / (1024 * 1024);

  camera_config_t c = {};
  c.pin_pwdn = -1; c.pin_reset = -1; c.pin_xclk = 10;
  c.pin_sccb_sda = 40; c.pin_sccb_scl = 39;
  c.pin_d7 = 48; c.pin_d6 = 11; c.pin_d5 = 12; c.pin_d4 = 14;
  c.pin_d3 = 16; c.pin_d2 = 18; c.pin_d1 = 17; c.pin_d0 = 15;
  c.pin_vsync = 38; c.pin_href = 47; c.pin_pclk = 13;
  c.xclk_freq_hz = CAM_XCLK_HZ;
  c.ledc_timer = LEDC_TIMER_0; c.ledc_channel = LEDC_CHANNEL_0;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = CAM_FRAMESIZE;         // frame buffers sized for this resolution
  c.jpeg_quality = CAM_JPEG_Q; c.fb_count = 3;
  c.fb_location = CAMERA_FB_IN_PSRAM; c.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  if (esp_camera_init(&c) != ESP_OK) fail("Camera init FAILED");
  Serial.printf("[heap] after camera init: %u internal free\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  sensor_t *s = esp_camera_sensor_get();
  s->set_framesize(s, CAM_FRAMESIZE);
  Serial.printf("camera sensor PID 0x%x, recording %dx%d\n", s->id.PID, CLIP_W, CLIP_H);
  // Mounted upside down: rotate 180 degrees on the sensor (free; also fixes
  // preview, thumbnails and the detector). If text looks mirrored afterwards,
  // set CAM_HMIRROR to 0.
  isOV5640 = s->id.PID == 0x5640;
  hasStandby = isOV5640 || s->id.PID == 0x3660;
  if (s->id.PID == 0x3660) { camVflip = CAM_VFLIP_OV3660; camHmirror = CAM_HMIRROR_OV3660; }
  s->set_vflip(s, camVflip);
  s->set_hmirror(s, camHmirror);
  if (isOV5640) {
    // Seeed's XIAO ESP32-S3 Sense heat fix. The OV5640 powers up with its
    // parallel DVP pins at 4x drive, which wastes power on these short traces.
    // Change only 0x302c[7:6] to 00 (1x drive); leave every other bit intact.
    int rc = s->set_reg(s, 0x302C, 0xC0, 0x00);
    int drive = ((s->get_reg(s, 0x302C, 0xFF) >> 6) & 3) + 1;
    Serial.printf("OV5640 heat fix: I/O drive %dx (%s)\n", drive,
                  rc == 0 && drive == 1 ? "OK" : "FAILED");
  }
  applyCameraTuning();
  applySpeed();

  i2s.setPinsPdmRx(42, 41);
  if (!i2s.begin(I2S_MODE_PDM_RX, AUDIO_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) fail("I2S init FAILED");

  previewBuf = (uint8_t *)ps_malloc(PREVIEW_MAX);
  previewReady = xSemaphoreCreateBinary();
  detBuf = (uint8_t *)ps_malloc(PREVIEW_MAX);
  for (int i = 0; i < SNAP_SLOTS; i++) { snaps[i] = Snap{}; snaps[i].buf = (uint8_t *)ps_malloc(PREVIEW_MAX); }
  snap565 = (uint8_t *)ps_malloc(DET_W * DET_H * 2);
  det565 = (uint8_t *)ps_malloc(DET_W * DET_H * 2);                   // 9.6 KB; CPU-only, PSRAM is fine
  detReady = xSemaphoreCreateBinary();
  calibrateDecoder();
  ccInit();
  idxMux = xSemaphoreCreateMutex();
  cmdQ = xQueueCreate(4, sizeof(WCmd *));
  pktQ = xQueueCreate(1024, sizeof(Packet *));
  xTaskCreatePinnedToCore(writerTask, "writer", 8192, nullptr, 5, nullptr, WRITER_CORE);
  xTaskCreatePinnedToCore(audioTask,  "audio",  4096, nullptr, 7, nullptr, 1);
  xTaskCreatePinnedToCore(cameraTask, "camera", 4096, nullptr, 6, nullptr, 1);
  xTaskCreatePinnedToCore(detectTask, "detect", 8192, nullptr, 2, nullptr, 0);   // radio core, low priority

  attachInterrupt(digitalPinToInterrupt(SAVE_PIN), onSaveButton, FALLING);
  if (LED_ENABLED) digitalWrite(LED_PIN, recordingActive ? HIGH : LOW);
  if (TABLE_GATES_RECORDING) Serial.println("Waiting for the pool table: recording starts (LED on) when green fills >= 10% of the frame");

  if (wifiSwitchOn()) apStart();
  else Serial.println("Wi-Fi enable pin is HIGH: check the D1-to-GND connection");

  printNetConfig();
  Serial.printf("free internal heap %u, free PSRAM %u\n",
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)ESP.getFreePsram());
  Serial.printf("Pins: save button D0, LED D4 (%s), Wi-Fi enable D1 (%s)\n",
                LED_ENABLED ? "enabled" : "disabled",
                WIFI_SWITCH_ENABLED ? "LOW = on" : "disabled, AP always on");
  Serial.println("Recording. Serial: s or q = save (like the button), l = list clips, x = safe shutdown, b = button debug, d = detection on/off, h = heap, g = toggle per-check green output, t = table status, c = cool camera (heat test), p = snapshot, r = resume");
}

void loop() {
  // Stall detector: everything in loop() (button saves, LED, Wi-Fi enable pin,
  // status) waits while one iteration is stuck, so report long gaps.
  static uint32_t lastIter = 0, worstGap = 0;
  { uint32_t nowMs = millis(); if (lastIter && nowMs - lastIter > worstGap) worstGap = nowMs - lastIter; lastIter = nowMs; }
  static int64_t lastBtn = 0;
  if (btnFlag) {
    btnFlag = false;
    // Still LOW when we look (<= 10 ms later): a real press, not a spike on a breadboard wire.
    // The 500 ms lockout swallows contact bounce.
    bool still = digitalRead(SAVE_PIN) == LOW, locked = btnT - lastBtn <= 500000;
    if (still && !locked) { lastBtn = btnT; requestSave(btnT); ledFeedback = 1; }
    else if (btnDebug) Serial.printf("button: interrupt ignored (%s)\n",
                                     !still ? "pin was already HIGH again: noise or a very short tap" : "within 500 ms of the last press");
  }
  if (btnDebug) {                                            // raw pin level, printed on every change
    static int lastLevel = -1; static uint32_t lastIrqs = 0;
    int level = digitalRead(SAVE_PIN);
    if (level != lastLevel || btnIrqs != lastIrqs) {
      Serial.printf("button: D0 reads %s | interrupts so far %lu\n",
                    level == LOW ? "LOW (pressed)" : "HIGH (released)", (unsigned long)btnIrqs);
      lastLevel = level; lastIrqs = btnIrqs;
    }
  }
  // LED blinks without blocking: each blink flips the LED away from its
  // normal state (on = recording, off = paused) for 120 ms and back.
  static int blinkLeft = 0; static uint32_t blinkAt = 0;
  if (ledFeedback) { if (LED_ENABLED) blinkLeft += 2 * ledFeedback; ledFeedback = 0; }
  if (LED_ENABLED && blinkLeft > 0 && (int32_t)(millis() - blinkAt) >= 0) {
    blinkLeft--;
    bool base = recordingActive;
    digitalWrite(LED_PIN, (blinkLeft % 2) ? !base : base);
    blinkAt = millis() + 120;
  }

  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == 'x') safeShutdown();                           // does not return
    if (ch == 's' || ch == 'S' || ch == 'q') {               // same as pressing the save button
      requestSave(esp_timer_get_time());
      ledFeedback = 1;
    }
    if (ch == 'c') camCool();
    if (ch == 'p') takeSnapshot();
    if (ch == 'r') camResume();
    if (ch == 'l') listReq = true;
    if (ch == 'b') { btnDebug = !btnDebug; Serial.printf("button debug %s (D0 = GPIO%d, now %s)\n", btnDebug ? "ON" : "OFF",
                                                       (int)SAVE_PIN, digitalRead(SAVE_PIN) == LOW ? "LOW" : "HIGH"); }
    if (ch == 'd') {
      detEnabled = !detEnabled;
      Serial.printf("table detection %s\n", detEnabled ? "ON" : "OFF");
      if (!detEnabled) setRecording(true, "detection off, recording everything");
      else if (TABLE_GATES_RECORDING && !tableDetected) setRecording(false, "detection back on, waiting for the table");
    }
    if (ch == 'h') Serial.printf("free internal heap %u (largest block %u), free PSRAM %u\n",
                                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)ESP.getFreePsram());
    if (ch == 'g') { detVerbose = !detVerbose; Serial.printf("per-check green output %s\n", detVerbose ? "ON" : "OFF"); }
    if (ch == 't') Serial.printf("table %s, green %.1f%%, decode %lu ms, %lu checks\n",
                                 tableDetected ? "DETECTED" : "not detected", greenPermille / 10.0,
                                 (unsigned long)detectMs, (unsigned long)detectChecks);
  }

  // Monitor the hard-wired Wi-Fi enable pin after 3 matching reads 50 ms apart.
  static uint32_t lastSw = 0; static int swCount = 0;
  if (WIFI_SWITCH_ENABLED && millis() - lastSw >= 50) {
    lastSw = millis();
    bool on = wifiSwitchOn();
    if (on != apOn) { if (++swCount >= 3) { swCount = 0; on ? apStart() : apStop(); } }
    else swCount = 0;
  }

  if (snapDone) finishSnapshot();
  { // heat test: report cooling progress every 15 s
    static uint32_t lastCoolMsg = 0;
    if (camStandby && snapAfterUs < 0 && millis() - lastCoolMsg >= 15000) {
      lastCoolMsg = millis();
      Serial.printf("heat test: cooling %lu s, chip %.1f C ('p' = snapshot, 'r' = resume)\n",
                    (unsigned long)((millis() - standbySinceMs) / 1000), chipTempC);
    }
  }

  // Thermal throttle: check the chip temperature every 2 s (hysteresis between
  // THERM_COOL_C and THERM_HOT_C so it doesn't flip back and forth).
  static uint32_t lastTemp = 0;
  if (millis() - lastTemp >= 2000) {
    lastTemp = millis();
    uint32_t t0 = millis();
    float t = temperatureRead();
    if (millis() - t0 > 100) Serial.printf("[slow] temperatureRead took %lu ms\n", (unsigned long)(millis() - t0));
    chipTempC = chipTempC ? chipTempC * 0.7f + t * 0.3f : t;  // smooth the noisy reading
    int want = chipTempC >= THERM_HOT_C ? 1 : chipTempC <= THERM_COOL_C ? 0 : thermalLevel;
    if (want != thermalLevel) {
      thermalLevel = want;
      Serial.printf(">>> %s: chip %.1f C\n", want ? "HOT, throttling camera clock" : "cooled down, full speed again", chipTempC);
      uint32_t a0 = millis();
      applySpeed();
      if (millis() - a0 > 100) Serial.printf("[slow] applySpeed took %lu ms\n", (unsigned long)(millis() - a0));
      if (apOn) applyTxPower();
    }
  }

  // buffer_healthy = no drops in the last 60 s (12 x 5 s samples)
  static uint32_t dropHist[12] = {0}; static int hi = 0;
  static uint32_t lastPrint = 0, lastF = 0, lastA = 0;
  if (millis() - lastPrint >= 5000) {
    uint32_t f = framesCaptured, a = audioBlocks, d = dropped, sf = sensorFrames;
    static uint32_t lastSF = 0;
    bufferHealthy = (d == dropHist[hi]);
    dropHist[hi] = d; hi = (hi + 1) % 12;
    // "sensor" is what the camera delivers; "fps" is what we keep (target 24).
    // Rates use the real time since the last line: loop() can be held up, and
    // dividing by a fixed 5 s then inflated them (168 "fps" after a 30 s stall).
    float secs = (millis() - lastPrint) / 1000.0f;
    if (lastPrint == 0 || secs < 1) secs = 5;
    if (secs > 7) Serial.printf("[slow] status line late: %.1f s since the last one (longest loop() gap %lu ms)\n", secs, (unsigned long)worstGap);
    worstGap = 0;
    Serial.printf("sensor %.1f fps | fps %.1f | audio %.0f blk/s | queue peak %u KB | dropped %lu | worst write %lu ms | rolling %d segs | errors %lu (retried ok %lu) | table %s (green %.1f%%) | %s | wifi %s | chip %.0f C%s\n",
                  (sf - lastSF) / secs, (f - lastF) / secs, (a - lastA) / secs, (unsigned)(peakQueued / 1024),
                  (unsigned long)d, (unsigned long)worstWrite, unprotCount, (unsigned long)writeErrors, (unsigned long)writeRetries,
                  tableDetected ? "YES" : "no", greenPermille / 10.0, recordingActive ? "REC" : "paused", apOn ? "on" : "off",
                  chipTempC, thermalLevel ? " THROTTLED" : "");
    lastF = f; lastA = a; lastSF = sf; lastPrint = millis(); worstWrite = 0;
  }
  delay(10);
}
