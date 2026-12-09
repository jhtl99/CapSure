// Included after the recorder/index helpers. Read-only: never called by listing.
// Successful validation is cached for immutable saved clips until eviction,
// deletion or reboot. This checks structure, not payload CRCs.
static int validateClipStorage(uint32_t id, String &reason) {
  xSemaphoreTake(idxMux, portMAX_DELAY);
  bool checked = validatedClips.count(id) != 0;
  xSemaphoreGive(idxMux);
  if (checked) return 200;
  errno = 0;
  File mf = SD.open(clipPath(id, "json"));
  if (!mf) { reason = "Could not open clip manifest."; return errno == ENOENT ? 404 : 500; }
  size_t manifestBytes = mf.size();
  String txt = mf.readString(); mf.close();
  if (txt.length() != manifestBytes) { reason = "SD manifest read failed."; return 500; }
  int array = txt.indexOf("\"segments\"");
  int begin = array < 0 ? -1 : txt.indexOf('[', array);
  int end = begin < 0 ? -1 : txt.indexOf(']', begin);
  if (begin < 0 || end < 0) { reason = "Invalid manifest segment list."; return 422; }
  unsigned count = 0;
  for (int at = txt.indexOf('{', begin); at >= 0 && at < end; at = txt.indexOf('{', at + 1)) {
    int last = txt.indexOf('}', at);
    if (last < 0 || last > end) { reason = "Incomplete manifest segment entry."; return 422; }
    String entry = txt.substring(at, last + 1);
    int64_t sidValue = jnum(entry, "id", -1), expected = jnum(entry, "bytes", -1);
    if (sidValue < 0 || sidValue > UINT32_MAX || expected < (int64_t)sizeof(SegHdr) || expected > UINT32_MAX) {
      reason = "Invalid manifest segment ID or size."; return 422;
    }
    uint32_t sid = (uint32_t)sidValue;
    String prefix = "Segment " + String((unsigned long)sid) + ": ";
    count++;
    errno = 0;
    File f = SD.open(segPath(sid), FILE_READ);
    int openError = errno;
    if (!f) {
      reason = prefix + (openError == ENOENT ? "recording file is missing." : "SD open failed; integrity unknown.");
      return openError == ENOENT ? 422 : 500;
    }
    uint32_t actual = f.size();
    if (actual != (uint32_t)expected) {
      f.close();
      reason = prefix + "expected " + String((unsigned long)expected) + " bytes, found " + String((unsigned long)actual) + ".";
      return 422;
    }
    SegHdr h;
    if (f.read((uint8_t *)&h, sizeof h) != sizeof h) {
      f.close(); reason = prefix + "SD header read failed; integrity unknown."; return 500;
    }
    if (!validSegmentHeader(h, sid)) {
      f.close(); reason = prefix + "invalid or unfinalized recording header."; return 422;
    }
    uint32_t failures = (uint32_t)jnum(entry, "io_failures", 0);
    if (failures) {
      f.close(); reason = prefix + "recording reported failed operations:";
      if (failures & SEG_WRITE_FAILED) reason += " data write;";
      if (failures & SEG_HEADER_FAILED) reason += " header write/seek;";
      if (failures & SEG_INDEX_FAILED) reason += " index write;";
      if (failures & SEG_SIZE_FAILED) reason += " final file size;";
      return 422;
    }
    errno = 0;
    File ix = SD.open(idxPath(sid), FILE_READ);
    int indexOpenError = errno;
    if (!ix && indexOpenError != ENOENT) {
      f.close(); reason = prefix + "SD index open failed; integrity unknown."; return 500;
    }
    if (ix && ((ix.size() % sizeof(SegPkt)) != 0 || ix.size() / sizeof(SegPkt) != h.packets)) {
      ix.close(); f.close(); reason = prefix + "index length disagrees with packet count."; return 422;
    }
    uint32_t next = sizeof(SegHdr), packets = 0;
    while (next < actual) {
      SegPkt e = {};
      if (ix) {
        if (packets >= h.packets) { ix.close(); f.close(); reason = prefix + "index omits recorded bytes."; return 422; }
        if (ix.read((uint8_t *)&e, sizeof e) != sizeof e) {
          ix.close(); f.close(); reason = prefix + "SD index read failed; integrity unknown."; return 500;
        }
      } else {
        // Legacy sidecar absent: inspect packet headers without creating files.
        if ((uint64_t)next + sizeof(PktHdr) > actual) {
          f.close(); reason = prefix + "truncated packet header."; return 422;
        }
        PktHdr p;
        if (!f.seek(next) || f.read((uint8_t *)&p, sizeof p) != sizeof p) {
          f.close(); reason = prefix + "SD packet read failed; integrity unknown."; return 500;
        }
        e.off = next + sizeof(PktHdr); e.len = p.len; e.type = p.type; e.ts = p.ts;
      }
      if (!validPayloadBounds(e.off, e.len, actual) || (uint64_t)next + sizeof(PktHdr) != e.off ||
          (e.type != PKT_JPEG && e.type != PKT_PCM) || e.ts < h.firstTs || e.ts > h.lastTs) {
        if (ix) ix.close();
        f.close(); reason = prefix + "invalid index or payload beyond end of file."; return 422;
      }
      next = e.off + e.len; packets++;
    }
    if (ix) ix.close();
    f.close();
    if (packets != h.packets || packets == 0) {
      reason = prefix + "packet count disagrees with recording header."; return 422;
    }
  }
  if (!count) { reason = "Clip has no recording segments."; return 422; }
  xSemaphoreTake(idxMux, portMAX_DELAY);
  while (validatedClips.size() >= IDX_CACHE_MAX) validatedClips.erase(validatedClips.begin());
  validatedClips[id] = true;
  xSemaphoreGive(idxMux);
  return 200;
}
