// Write throughput under three durability policies:
//   fsync-per-put   every Put is durable before it returns
//   batch-N         N puts per WriteBatch, one fsync per batch (group commit)
//   no-sync         rely on the page cache (survives kill -9, not power loss)
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "logkv/db.h"

namespace {

std::string TempDir() {
  char tmpl[] = "/tmp/logkv-bench-XXXXXX";
  return ::mkdtemp(tmpl);
}

void Report(const char* name, int ops, double secs) {
  std::printf("%-16s %8d ops  %8.3f s  %10.0f ops/s  %8.1f us/op\n", name, ops,
              secs, ops / secs, secs * 1e6 / ops);
}

template <typename F>
double Time(F f) {
  auto t0 = std::chrono::steady_clock::now();
  f();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
      .count();
}

}  // namespace

int main(int argc, char** argv) {
  const int n = argc > 1 ? std::atoi(argv[1]) : 2000;
  const std::string value(100, 'v');
  std::printf("value size 100 B, %d ops per policy\n", n);

  for (int mode = 0; mode < 4; ++mode) {
    std::string dir = TempDir();
    logkv::Options o;
    o.sync = mode != 3;
    auto db = logkv::DB::Open(dir, o);
    const int batch = mode == 1 ? 16 : mode == 2 ? 128 : 1;
    // fsync-per-put is slow; run it on fewer ops so the bench stays quick.
    const int ops = mode == 0 ? std::max(1, n / 4) : n;
    double secs = Time([&] {
      for (int i = 0; i < ops; i += batch) {
        logkv::WriteBatch b;
        for (int j = i; j < i + batch && j < ops; ++j)
          b.Put("key-" + std::to_string(j), value);
        db->Write(b);
      }
    });
    const char* names[] = {"fsync-per-put", "batch-16", "batch-128", "no-sync"};
    Report(names[mode], ops, secs);
    db.reset();
    std::system(("rm -rf '" + dir + "'").c_str());
  }
  return 0;
}
