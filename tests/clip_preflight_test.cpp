// Native read-only filesystem harness for the actual firmware preflight.
// Run: c++ -std=c++17 tests/clip_preflight_test.cpp -o /tmp/capsure-preflight-test && /tmp/capsure-preflight-test
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <iostream>
#include "../capsure_fw/capsure_format.h"

class String : public std::string {
public:
  using std::string::string;
  String(const std::string &s) : std::string(s) {}
  String(unsigned long n) : std::string(std::to_string(n)) {}
  int indexOf(char c, int from = 0) const { auto p = find(c, from); return p == npos ? -1 : (int)p; }
  int indexOf(const char *s, int from = 0) const { auto p = find(s, from); return p == npos ? -1 : (int)p; }
  String substring(int first, int last) const { return substr(first, last - first); }
};
struct Node { std::vector<uint8_t> data; bool readError = false; };
struct File {
  std::shared_ptr<Node> node; size_t pos = 0;
  explicit operator bool() const { return bool(node); }
  size_t size() const { return node->data.size(); }
  size_t read(uint8_t *out, size_t n) {
    if (node->readError) { errno = EIO; return 0; }
    n = std::min(n, size() - pos); memcpy(out, node->data.data() + pos, n); pos += n; return n;
  }
  String readString() { return node->readError ? "" : String(node->data.begin(), node->data.end()); }
  bool seek(uint32_t p) { pos = p; return pos <= size(); }
  void close() { node.reset(); }
};
struct FakeSD {
  std::map<std::string, std::shared_ptr<Node>> files;
  std::string failingOpen;
  File open(const String &path, int = 0) {
    if (path == failingOpen) { errno = EIO; return {}; }
    auto it = files.find(path);
    if (it == files.end()) { errno = ENOENT; return {}; }
    return {it->second};
  }
} SD;
constexpr int FILE_READ = 0, portMAX_DELAY = 0, idxMux = 0, IDX_CACHE_MAX = 8;
constexpr int PKT_JPEG = 1, PKT_PCM = 2;
constexpr int SEG_WRITE_FAILED = 1, SEG_HEADER_FAILED = 2, SEG_INDEX_FAILED = 4, SEG_SIZE_FAILED = 8;
void xSemaphoreTake(int, int) {}
void xSemaphoreGive(int) {}
std::map<uint32_t, bool> validatedClips;
String clipPath(uint32_t id, const char *) { return "clip" + std::to_string(id); }
String segPath(uint32_t id) { return "seg" + std::to_string(id); }
String idxPath(uint32_t id) { return "idx" + std::to_string(id); }
long long jnum(const String &s, const char *key, long long fallback) {
  auto i = s.find(std::string("\"") + key + "\"");
  if (i == s.npos) return fallback;
  return atoll(s.c_str() + s.find(':', i) + 1);
}
#include "../capsure_fw/clip_preflight.h"

template<typename T> void append(std::vector<uint8_t> &v, const T &x) {
  auto p = reinterpret_cast<const uint8_t *>(&x); v.insert(v.end(), p, p + sizeof x);
}
void fixture(bool sidecar = true, int failures = 0) {
  SD.files.clear(); SD.failingOpen.clear(); validatedClips.clear();
  SegHdr h = {}; memcpy(h.magic, "CAPS1SEG", 8); h.version = 1; h.segId = 7;
  h.firstTs = h.lastTs = 100; h.packets = 1;
  PktHdr p = {}; p.type = PKT_JPEG; p.ts = 100; p.len = 4;
  auto data = std::make_shared<Node>(); append(data->data, h); append(data->data, p);
  data->data.insert(data->data.end(), 4, 0x42); SD.files["seg7"] = data;
  if (sidecar) {
    SegPkt e = {}; e.type = PKT_JPEG; e.ts = 100; e.off = 56; e.len = 4;
    auto idx = std::make_shared<Node>(); append(idx->data, e); SD.files["idx7"] = idx;
  }
  std::string json = "{\"segments\": [{\"id\": 7, \"bytes\": 60";
  if (failures) json += ", \"io_failures\": " + std::to_string(failures);
  json += "}]}";
  auto manifest = std::make_shared<Node>(); manifest->data.assign(json.begin(), json.end()); SD.files["clip1"] = manifest;
}
int main() {
  String reason;
  fixture(); assert(validateClipStorage(1, reason) == 200);
  fixture(false); assert(validateClipStorage(1, reason) == 200); assert(!SD.files.count("idx7"));
  fixture(); SD.files["seg7"]->data.resize(57);
  assert(validateClipStorage(1, reason) == 422); assert(reason.find("found 57") != reason.npos);
  assert(SD.files.count("clip1") && SD.files["seg7"]->data.size() == 57);
  fixture(); SD.files.erase("seg7"); assert(validateClipStorage(1, reason) == 422);
  fixture(); SD.failingOpen = "seg7"; assert(validateClipStorage(1, reason) == 500);
  fixture(); SD.files["seg7"]->readError = true; assert(validateClipStorage(1, reason) == 500);
  fixture(); SD.files["seg7"]->data[0] = 0; assert(validateClipStorage(1, reason) == 422);
  fixture(); SD.files["idx7"]->data.pop_back(); assert(validateClipStorage(1, reason) == 422);
  fixture(); SegPkt bad = {}; bad.type = PKT_JPEG; bad.ts = 100; bad.off = 56; bad.len = UINT32_MAX;
  SD.files["idx7"]->data.clear(); append(SD.files["idx7"]->data, bad);
  assert(validateClipStorage(1, reason) == 422);
  fixture(false, SEG_WRITE_FAILED); assert(validateClipStorage(1, reason) == 422);
  assert(reason.find("data write") != reason.npos);
  // Retry revalidates failures; only successful immutable clips are cached.
  fixture(); SD.failingOpen = "seg7"; assert(validateClipStorage(1, reason) == 500);
  SD.failingOpen.clear(); assert(validateClipStorage(1, reason) == 200);
  assert(!validPayloadBounds(56, UINT32_MAX, 60));
  std::cout << "clip preflight tests passed\n";
}
