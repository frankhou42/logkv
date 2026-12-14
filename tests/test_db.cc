// Unit and property tests for LogKV. No framework: each TEST is a function;
// CHECK aborts the run with file:line on failure.
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "logkv/db.h"

namespace {

int g_checks = 0;

#define CHECK(cond)                                                      \
  do {                                                                   \
    ++g_checks;                                                          \
    if (!(cond)) {                                                       \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, \
                   #cond);                                               \
      std::exit(1);                                                      \
    }                                                                    \
  } while (0)

#define CHECK_EQ(a, b) CHECK((a) == (b))

std::string TempDir() {
  char tmpl[] = "/tmp/logkv-test-XXXXXX";
  char* d = ::mkdtemp(tmpl);
  CHECK(d != nullptr);
  return d;
}

void RemoveDir(const std::string& dir) {
  std::string cmd = "rm -rf '" + dir + "'";
  CHECK(std::system(cmd.c_str()) == 0);
}

uint64_t FileSize(const std::string& path) {
  struct stat st;
  CHECK(::stat(path.c_str(), &st) == 0);
  return static_cast<uint64_t>(st.st_size);
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), {});
}

void WriteFile(const std::string& path, const std::string& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << data;
}

logkv::Options NoSync() {
  logkv::Options o;
  o.sync = false;  // tests exercise logic, not the disk
  return o;
}

// ------------------------------------------------------------------- tests

void TestBasicOps() {
  auto dir = TempDir();
  auto db = logkv::DB::Open(dir, NoSync());
  CHECK(!db->Get("a").has_value());
  db->Put("a", "1");
  db->Put("b", "2");
  CHECK_EQ(*db->Get("a"), "1");
  db->Put("a", "one");
  CHECK_EQ(*db->Get("a"), "one");
  db->Delete("b");
  CHECK(!db->Get("b").has_value());
  db->Delete("never-existed");
  db->Put("", "empty key");
  db->Put("empty value", "");
  CHECK_EQ(*db->Get(""), "empty key");
  CHECK_EQ(*db->Get("empty value"), "");
  std::string binary("\0\xff\n\x01", 4);
  db->Put(binary, binary);
  CHECK_EQ(*db->Get(binary), binary);
  CHECK_EQ(db->Size(), 4u);
  RemoveDir(dir);
}

void TestReopenPersists() {
  auto dir = TempDir();
  {
    auto db = logkv::DB::Open(dir);  // real fsync path
    for (int i = 0; i < 100; ++i) db->Put("k" + std::to_string(i), std::to_string(i * i));
    db->Delete("k7");
    db->Put("k8", "overwritten");
  }
  auto db = logkv::DB::Open(dir);
  CHECK_EQ(db->recovery_stats().records, 102u);
  CHECK_EQ(db->recovery_stats().discarded_bytes, 0u);
  CHECK(!db->Get("k7").has_value());
  CHECK_EQ(*db->Get("k8"), "overwritten");
  CHECK_EQ(*db->Get("k99"), std::to_string(99 * 99));
  CHECK_EQ(db->Size(), 99u);
  RemoveDir(dir);
}

// Cut the log at every byte position inside the final record. Each cut must
// lose exactly that record, keep every earlier one, and leave a log that
// accepts and persists new writes.
void TestTornTailAtEveryOffset() {
  auto dir = TempDir();
  const std::string log = dir + "/data.log";
  uint64_t before_last;
  {
    auto db = logkv::DB::Open(dir, NoSync());
    db->Put("a", "alpha");
    db->Put("b", "beta");
    before_last = db->log_bytes();
    db->Put("c", std::string(300, 'c'));
  }
  const std::string full = ReadFile(log);
  for (uint64_t cut = before_last; cut < full.size(); ++cut) {
    WriteFile(log, full.substr(0, cut));
    {
      auto db = logkv::DB::Open(dir, NoSync());
      CHECK_EQ(db->recovery_stats().records, 2u);
      CHECK_EQ(db->recovery_stats().discarded_bytes, cut - before_last);
      CHECK_EQ(FileSize(log), before_last);  // tail truncated on open
      CHECK_EQ(*db->Get("a"), "alpha");
      CHECK_EQ(*db->Get("b"), "beta");
      CHECK(!db->Get("c").has_value());
      db->Put("d", "delta");
    }
    auto db = logkv::DB::Open(dir, NoSync());
    CHECK_EQ(*db->Get("d"), "delta");
    CHECK_EQ(db->recovery_stats().discarded_bytes, 0u);
  }
  RemoveDir(dir);
}

// Flip each byte of the final record: the CRC (or the length sanity check)
// must reject it.
void TestCorruptTailDetected() {
  auto dir = TempDir();
  const std::string log = dir + "/data.log";
  uint64_t before_last;
  {
    auto db = logkv::DB::Open(dir, NoSync());
    db->Put("a", "alpha");
    before_last = db->log_bytes();
    db->Put("b", "beta-beta-beta");
  }
  const std::string full = ReadFile(log);
  for (uint64_t i = before_last; i < full.size(); ++i) {
    std::string bad = full;
    bad[i] = static_cast<char>(bad[i] ^ 0x5a);
    WriteFile(log, bad);
    auto db = logkv::DB::Open(dir, NoSync());
    CHECK_EQ(*db->Get("a"), "alpha");
    CHECK(!db->Get("b").has_value());
    CHECK_EQ(db->recovery_stats().records, 1u);
  }
  RemoveDir(dir);
}

void TestGarbageAppendedAfterValidLog() {
  auto dir = TempDir();
  const std::string log = dir + "/data.log";
  {
    auto db = logkv::DB::Open(dir, NoSync());
    db->Put("a", "alpha");
  }
  std::mt19937 rng(7);
  std::string garbage;
  for (int i = 0; i < 4096; ++i) garbage.push_back(static_cast<char>(rng()));
  WriteFile(log, ReadFile(log) + garbage);
  auto db = logkv::DB::Open(dir, NoSync());
  CHECK_EQ(*db->Get("a"), "alpha");
  CHECK_EQ(db->recovery_stats().discarded_bytes, 4096u);
  RemoveDir(dir);
}

// A batch is one record, so a torn batch applies none of its ops.
void TestBatchIsAtomic() {
  auto dir = TempDir();
  const std::string log = dir + "/data.log";
  uint64_t before_batch;
  {
    auto db = logkv::DB::Open(dir, NoSync());
    db->Put("x", "old");
    before_batch = db->log_bytes();
    logkv::WriteBatch b;
    b.Put("x", "new");
    b.Put("y", "1");
    b.Delete("x");
    b.Put("z", "2");
    db->Write(b);
    CHECK(!db->Get("x").has_value());
    CHECK_EQ(*db->Get("z"), "2");
  }
  const std::string full = ReadFile(log);
  WriteFile(log, full.substr(0, full.size() - 1));
  auto db = logkv::DB::Open(dir, NoSync());
  CHECK_EQ(db->recovery_stats().valid_bytes, before_batch);
  CHECK_EQ(*db->Get("x"), "old");
  CHECK(!db->Get("y").has_value());
  CHECK(!db->Get("z").has_value());
  RemoveDir(dir);
}

void TestCompaction() {
  auto dir = TempDir();
  std::map<std::string, std::string> model;
  uint64_t before;
  {
    auto db = logkv::DB::Open(dir, NoSync());
    for (int round = 0; round < 20; ++round)
      for (int i = 0; i < 200; ++i) {
        std::string k = "k" + std::to_string(i), v = std::to_string(round * i);
        db->Put(k, v);
        model[k] = v;
      }
    for (int i = 0; i < 200; i += 3) {
      db->Delete("k" + std::to_string(i));
      model.erase("k" + std::to_string(i));
    }
    before = db->log_bytes();
    db->Compact();
    CHECK(db->log_bytes() < before / 10);
    for (const auto& [k, v] : model) CHECK_EQ(*db->Get(k), v);
    db->Put("after", "compaction");  // appends go to the new file
    model["after"] = "compaction";
  }
  auto db = logkv::DB::Open(dir, NoSync());
  CHECK_EQ(db->Size(), model.size());
  for (const auto& [k, v] : model) CHECK_EQ(*db->Get(k), v);
  RemoveDir(dir);
}

// A crash during compaction leaves data.log.compact behind; Open must ignore
// it and keep the old log.
void TestStaleCompactionFileIgnored() {
  auto dir = TempDir();
  {
    auto db = logkv::DB::Open(dir, NoSync());
    db->Put("a", "alpha");
  }
  WriteFile(dir + "/data.log.compact", "half-written junk");
  auto db = logkv::DB::Open(dir, NoSync());
  CHECK_EQ(*db->Get("a"), "alpha");
  CHECK(::access((dir + "/data.log.compact").c_str(), F_OK) != 0);
  RemoveDir(dir);
}

void TestSecondOpenIsRejected() {
  auto dir = TempDir();
  auto db = logkv::DB::Open(dir, NoSync());
  bool threw = false;
  try {
    auto db2 = logkv::DB::Open(dir, NoSync());
  } catch (const std::exception&) {
    threw = true;
  }
  CHECK(threw);
  RemoveDir(dir);
}

// Random ops checked against std::map, with reopens and compactions mixed in.
void TestRandomizedAgainstModel() {
  auto dir = TempDir();
  std::mt19937 rng(42);
  std::map<std::string, std::string> model;
  auto db = logkv::DB::Open(dir, NoSync());
  for (int step = 0; step < 20000; ++step) {
    std::string k = "k" + std::to_string(rng() % 300);
    switch (rng() % 10) {
      case 0: case 1: case 2: case 3: case 4: {
        std::string v(rng() % 64, static_cast<char>('a' + rng() % 26));
        db->Put(k, v);
        model[k] = v;
        break;
      }
      case 5: db->Delete(k); model.erase(k); break;
      case 6: {
        logkv::WriteBatch b;
        for (int j = 0; j < 5; ++j) {
          std::string bk = "k" + std::to_string(rng() % 300);
          if (rng() % 2) { b.Put(bk, k); model[bk] = k; }
          else { b.Delete(bk); model.erase(bk); }
        }
        db->Write(b);
        break;
      }
      default: {
        auto got = db->Get(k);
        auto it = model.find(k);
        CHECK_EQ(got.has_value(), it != model.end());
        if (got) CHECK_EQ(*got, it->second);
      }
    }
    if (step % 2500 == 2499) { db.reset(); db = logkv::DB::Open(dir, NoSync()); }
    if (step % 7000 == 6999) db->Compact();
  }
  db.reset();
  db = logkv::DB::Open(dir, NoSync());
  CHECK_EQ(db->Size(), model.size());
  for (const auto& [k, v] : model) CHECK_EQ(*db->Get(k), v);
  RemoveDir(dir);
}

}  // namespace

int main() {
  const std::vector<std::pair<const char*, std::function<void()>>> tests = {
      {"BasicOps", TestBasicOps},
      {"ReopenPersists", TestReopenPersists},
      {"TornTailAtEveryOffset", TestTornTailAtEveryOffset},
      {"CorruptTailDetected", TestCorruptTailDetected},
      {"GarbageAppendedAfterValidLog", TestGarbageAppendedAfterValidLog},
      {"BatchIsAtomic", TestBatchIsAtomic},
      {"Compaction", TestCompaction},
      {"StaleCompactionFileIgnored", TestStaleCompactionFileIgnored},
      {"SecondOpenIsRejected", TestSecondOpenIsRejected},
      {"RandomizedAgainstModel", TestRandomizedAgainstModel},
  };
  for (const auto& [name, fn] : tests) {
    fn();
    std::printf("PASS %s\n", name);
  }
  std::printf("all %zu tests passed (%d checks)\n", tests.size(), g_checks);
  return 0;
}
