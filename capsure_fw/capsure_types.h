// Types shared across capsure_fw.ino. They live here, not in the .ino, because the
// Arduino IDE inserts auto-generated function prototypes above any struct that is
// defined later in an .ino, which breaks functions taking these types.
#pragma once
#include <Arduino.h>
#include "FS.h"
#include "SD.h"
#include "esp_heap_caps.h"
#include <esp_http_server.h>
#include "esp_camera.h"
#include <errno.h>
#include <string.h>

#define IO_BUF (16 * 1024)      // SD read buffer and socket send buffer, each

#include "capsure_format.h"
struct Packet { PktHdr h; uint8_t data[]; };
// old = recorded before this power-on. Its timestamps come from a timer that
// restarted at 0 since, so they can't be compared with today's; old segments
// only ever belong to the clips that already reference them.
// Failure bits are RAM/manifest metadata only, never part of the binary formats.
enum { SEG_WRITE_FAILED = 1, SEG_HEADER_FAILED = 2, SEG_INDEX_FAILED = 4, SEG_SIZE_FAILED = 8 };
struct SegInfo { uint32_t id; int64_t firstTs, lastTs; uint32_t bytes, crc; uint16_t refs; bool old; uint32_t ioFailures; };

// HTTP -> writer commands (clip delete)
struct WCmd { uint32_t clipId; SemaphoreHandle_t done; bool ok; };

struct OutPkt { uint32_t seg, src, len, out, pts; uint8_t type; };

struct ClipIdx {
  uint32_t id = 0;
  OutPkt *p = nullptr; uint32_t n = 0;
  uint64_t bytes = 0;
  uint8_t hdr[32];
  uint32_t durationMs = 0;
  uint16_t fps = 15;
  int64_t createdUnixMs = 0;
  int64_t pressUs = 0, unixAtPress = 0;   // from the manifest, for ClipSummary
  uint32_t boot = 0;
  ~ClipIdx() { free(p); }
};

String segPath(uint32_t id);

// buffered reader over segment files; one per server task
struct SegReader {
  File f; uint32_t seg = 0; bool open = false;
  uint8_t *buf; uint32_t cap, bufStart = 0, bufLen = 0;
  const char *errorOp = "none";
  uint32_t errorSeg = 0, errorRequestPos = 0, errorRequestBytes = 0;
  uint32_t errorAt = 0, errorDelivered = 0, errorFileSize = 0, errorElapsedMs = 0;
  int errorErrno = 0;
  SegReader(uint32_t size = IO_BUF) : cap(size) { buf = (uint8_t *)heap_caps_malloc(size, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL); }
  void close() { if (open) f.close(); open = false; bufLen = 0; }
  void clearError() {
    errorOp = "none"; errorSeg = errorRequestPos = errorRequestBytes = 0;
    errorAt = errorDelivered = errorFileSize = errorElapsedMs = 0; errorErrno = 0;
  }
  bool fail(const char *op, uint32_t s, uint32_t requestPos, size_t requestBytes,
            uint32_t at, size_t delivered, uint32_t fileSize, int err, uint32_t startedMs) {
    errorOp = op; errorSeg = s; errorRequestPos = requestPos; errorRequestBytes = requestBytes;
    errorAt = at; errorDelivered = delivered; errorFileSize = fileSize;
    errorErrno = err; errorElapsedMs = millis() - startedMs;
    return false;
  }
  void printError(const char *prefix) const {
    Serial.printf("%s SD op=%s seg=%08lu file=%s request_pos=%lu request_bytes=%lu "
                  "failed_at=%lu delivered=%lu file_size=%lu elapsed=%lu ms errno=%d (%s)\n",
                  prefix, errorOp, (unsigned long)errorSeg, segPath(errorSeg).c_str(),
                  (unsigned long)errorRequestPos, (unsigned long)errorRequestBytes,
                  (unsigned long)errorAt, (unsigned long)errorDelivered,
                  (unsigned long)errorFileSize, (unsigned long)errorElapsedMs,
                  errorErrno, errorErrno ? strerror(errorErrno) : "not set");
  }
  bool readAt(uint32_t s, uint32_t pos, uint8_t *dst, size_t n) {
    clearError();
    uint32_t startedMs = millis(), requestPos = pos;
    size_t requestBytes = n, delivered = 0;
    if (!buf) return fail("allocate_buffer", s, requestPos, requestBytes, pos, 0, 0, ENOMEM, startedMs);
    if (!open || s != seg) {
      close();
      errno = 0;
      f = SD.open(segPath(s));
      if (!f) return fail("open", s, requestPos, requestBytes, pos, 0, 0, errno, startedMs);
      open = true; seg = s;
    }
    uint32_t fileSize = f.size();
    if ((uint64_t)pos + n > fileSize)
      return fail("past_eof", s, requestPos, requestBytes, pos, 0, fileSize, 0, startedMs);
    while (n) {
      size_t k;
      if (bufLen && pos >= bufStart && pos < bufStart + bufLen) {
        k = min(n, (size_t)(bufStart + bufLen - pos));
        memcpy(dst, buf + (pos - bufStart), k);
      } else if (n >= cap) {                                // big JPEG: straight into the send buffer
        errno = 0;
        if (!f.seek(pos)) return fail("seek_direct", s, requestPos, requestBytes, pos, delivered, fileSize, errno, startedMs);
        errno = 0;
        k = f.read(dst, n);
        if (!k) return fail("read_direct", s, requestPos, requestBytes, pos, delivered, fileSize, errno, startedMs);
      } else {
        errno = 0;
        if (!f.seek(pos)) return fail("seek_buffered", s, requestPos, requestBytes, pos, delivered, fileSize, errno, startedMs);
        errno = 0;
        bufLen = f.read(buf, cap);
        bufStart = pos;
        if (!bufLen) return fail("read_buffered", s, requestPos, requestBytes, pos, delivered, fileSize, errno, startedMs);
        continue;
      }
      dst += k; pos += k; n -= k; delivered += k;
    }
    return true;
  }
};

typedef esp_err_t (*HandlerFn)(httpd_req_t *);

// Where the time went in one transfer (GET /admin/last, serial log).
struct XferStats {
  char what[24] = "";
  uint64_t bytes = 0;
  int64_t totalUs = 0, sdUs = 0, sendUs = 0, maxSdUs = 0, maxSendUs = 0;
  uint32_t chunks = 0, dropped = 0;
  bool ok = false;
};

// jpg2rgb565's scale argument is jpg_scale_t in older esp32-camera releases and
// esp_jpeg_image_scale_t in newer ones. Both number the scales the same way
// (0 = full, 1 = 1/2, 2 = 1/4, 3 = 1/8), so take the type from the function itself.
#include "img_converters.h"
template <typename S>
static inline bool jpgTo565(bool (*fn)(const uint8_t *, size_t, uint8_t *, S),
                            const uint8_t *src, size_t len, uint8_t *out, int scale) {
  return fn(src, len, out, (S)scale);
}
#define JPG_TO_565(src, len, out, scale) jpgTo565(jpg2rgb565, (src), (len), (out), (scale))

// One clip download handed from the HTTP server task to a transfer worker.
struct XferJob { httpd_req_t *req; uint32_t id; };

// What /api/clips needs about a clip, without its packet index. Saved next to
// the manifest as clip_XXXX.sum the first time the clip is indexed, so later
// listings (and listings after a reboot) read 40 bytes instead of ~30 files.
struct __attribute__((packed)) ClipSummary {
  uint32_t magic;            // 'CSUM'
  uint32_t id;
  uint64_t bytes;
  uint32_t durationMs;
  uint16_t fps, rsv;
  int64_t pressUs, unixAtPress;
  uint32_t boot;
};
#define CLIP_SUMMARY_MAGIC 0x4D555343u
