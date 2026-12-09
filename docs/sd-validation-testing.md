# SD validation test procedure

Keep the same card, power supply, phone placement, camera settings, 20 MHz SD
clock and one app download connection throughout. Preserve existing recordings;
do not format the card to compare builds. Save logs and note the Arduino core
version (local compilation used 3.3.12), firmware revision and mounted speed.

## Local checks

```sh
c++ -std=c++17 tests/clip_preflight_test.cpp -o /tmp/capsure-preflight-test
/tmp/capsure-preflight-test
cd app
npm test
npm run typecheck
```

Compile for `esp32:esp32:XIAO_ESP32S3:PSRAM=opi` with Arduino CLI or the IDE.
The native harness runs the actual preflight implementation against simulated
files; it cannot reproduce SD electrical faults or filesystem scheduling.

## Hardware comparison

1. Start the updated firmware. Confirm `storage_free_at_boot: true` in status
   and “Free at startup” in Settings. No recurring free-space scan should appear.
2. Record for ten minutes without downloading. Save five clips, recording
   write-error counts, queue peaks, drops and temperatures.
3. Repeat while downloading healthy saved clips. Check every downloaded clip
   plays completely and the error/drop counters do not increase.
4. Stop recording with serial `c`; wait for the writer to close its last segment
   and drain pending data. Download the same healthy clip three times with a
   client that actually fetches it again (the app skips already-local files).
   Serial `r` resumes recording. This also puts the camera in standby, so record
   the changed camera state when interpreting results.
5. Separately measure `/bench/sd?id=ID&mb=8` and `/bench/ram?mb=8`, three runs each,
   without simultaneous app downloads. The first returns timing JSON; the second
   sends an 8 MB body. Use a client timeout long enough for the benchmark to finish.
   The SD benchmark includes a per-chunk yield and uses different buffers from
   download workers; treat it as isolation evidence, not an identical workload.
6. Attempt an existing damaged clip. Expect an immediate displayed reason such
   as “Segment 16679: expected 1752324 bytes, found 229376.” It must remain listed
   and manually retryable, without automatic reconnect retries or an ACK.
7. Reboot and repeat the damaged-clip attempt to verify persisted/reconstructed
   diagnosis. Existing manifests without `io_failures` must still work.

Free space is a startup snapshot and can become stale. A full card will still
fail writes; generic I/O errors do not prove it is full. Successful preflight is
cached per immutable clip until eviction, deletion or reboot. It checks layout,
not every payload byte, so a later physical read fault can still interrupt a
stream. Missing summaries/indexes can use manifest-derived gallery metadata;
that fallback describes intended footage and is never persisted as a summary.

No mutex, retry policy for recorder writes, clock increase or connection-count
change is included. These hardware comparisons remain to be performed after
flashing; local tests do not establish that removal of scans fixes SD failures.
