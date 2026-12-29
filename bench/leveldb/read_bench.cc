// Reads random keys from a LevelDB database with several threads. The data set fits in the
// block cache, so the cost of a read is CPU work and locks rather than disk access.
//
//   read_bench fill DIR
//   read_bench read DIR THREADS READS_PER_THREAD
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "leveldb/cache.h"
#include "leveldb/db.h"

namespace {
constexpr int kKeys = 200000;
std::string key(std::uint64_t i) {
  char b[24];
  std::snprintf(b, sizeof b, "%016llu", static_cast<unsigned long long>(i));
  return b;
}
void check(const leveldb::Status& s) {
  if (s.ok()) return;
  std::fprintf(stderr, "%s\n", s.ToString().c_str());
  std::exit(1);
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  leveldb::Options options;
  std::unique_ptr<leveldb::Cache> cache(leveldb::NewLRUCache(256 << 20));
  options.block_cache = cache.get();
  options.compression = leveldb::kNoCompression;
  leveldb::DB* raw = nullptr;
  if (std::strcmp(argv[1], "fill") == 0) {
    options.create_if_missing = true;
    check(leveldb::DB::Open(options, argv[2], &raw));
    std::unique_ptr<leveldb::DB> db(raw);
    for (int i = 0; i < kKeys; ++i) check(db->Put({}, key(i), std::string(100, 'v')));
    db->CompactRange(nullptr, nullptr);
    return 0;
  }
  if (argc != 5) return 2;
  const int threads = std::atoi(argv[3]), reads = std::atoi(argv[4]);
  check(leveldb::DB::Open(options, argv[2], &raw));
  std::unique_ptr<leveldb::DB> db(raw);
  std::string value;
  for (int i = 0; i < kKeys; i += 20) check(db->Get({}, key(i), &value));  // warm the cache
  std::vector<std::thread> ts;
  for (int t = 0; t < threads; ++t) {
    ts.emplace_back([&, t] {
      std::uint64_t r = 0x9e3779b97f4a7c15ull * (t + 1);
      std::string v;
      for (int i = 0; i < reads; ++i) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        check(db->Get({}, key(r % kKeys), &v));
      }
    });
  }
  for (auto& t : ts) t.join();
}
