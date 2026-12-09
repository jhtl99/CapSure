#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// On-card formats: keep layouts unchanged for existing recordings.
struct __attribute__((packed)) PktHdr { uint8_t type; uint8_t rsv[3]; int64_t ts; uint32_t len; };
struct __attribute__((packed)) SegHdr { char magic[8]; uint32_t version, segId; int64_t firstTs, lastTs; uint32_t crc, packets; };
struct __attribute__((packed)) SegPkt { uint8_t type; uint8_t rsv[3]; int64_t ts; uint32_t off, len; };
static_assert(sizeof(PktHdr) == 16 && sizeof(SegHdr) == 40 && sizeof(SegPkt) == 20, "on-card layout changed");

inline bool validSegmentHeader(const SegHdr &h, uint32_t id) {
  return memcmp(h.magic, "CAPS1SEG", 8) == 0 && h.version == 1 && h.segId == id &&
         h.firstTs <= h.lastTs;
}

inline bool validPayloadBounds(uint32_t off, uint32_t len, uint32_t size) {
  return off >= sizeof(SegHdr) + sizeof(PktHdr) && len > 0 && (uint64_t)off + len <= size;
}
