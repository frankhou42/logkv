// What happens as the log grows while the live data stays the same size?
//
// One process per log size, so peak memory belongs to that size. The store
// holds a fixed set of --keys keys with 1 KiB values and overwrites them until
// the log reaches --log-mib. Then it measures, in order:
//
//   write     latency of durable puts at that log size
//   restart   DB::Open with the log out of the page cache, then in it
//   compact   how long Compact() takes, and the longest put that a concurrent
//             writer saw meanwhile
//   restart   DB::Open again on the compacted log, cold
//
// Prints one CSV row per metric.
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "logkv/db.h"

namespace {

using Clock = std::chrono::steady_clock;

double Since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

double Pct(std::vector<double> v, double p) {
  std::sort(v.begin(), v.end());
  return v[static_cast<size_t>(p / 100.0 * (v.size() - 1) + 0.5)];
}

void Die(const char* what) {
  std::perror(what);
  std::exit(1);
}

// Share of the file that is in the page cache.
double Cached(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY);
  struct stat st;
  if (fd < 0 || ::fstat(fd, &st) != 0) Die("cached");
  const size_t n = static_cast<size_t>(st.st_size), page = ::sysconf(_SC_PAGESIZE);
  void* m = ::mmap(nullptr, n, PROT_READ, MAP_SHARED, fd, 0);
  if (m == MAP_FAILED) Die("mmap");
#ifdef __APPLE__
  std::vector<char> in((n + page - 1) / page);
#else
  std::vector<unsigned char> in((n + page - 1) / page);
#endif
  if (::mincore(m, n, in.data()) != 0) Die("mincore");
  ::munmap(m, n);
  ::close(fd);
  return double(std::count_if(in.begin(), in.end(), [](int b) { return b & 1; })) / in.size();
}

// Takes the file out of the page cache without root.
void Evict(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY);
  struct stat st;
  if (fd < 0 || ::fstat(fd, &st) != 0) Die("evict");
  ::fsync(fd);
#ifdef __APPLE__
  void* m = ::mmap(nullptr, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
  if (m == MAP_FAILED || ::msync(m, st.st_size, MS_INVALIDATE) != 0) Die("msync");
  ::munmap(m, st.st_size);
#else
  if (::posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED) != 0) Die("fadvise");
#endif
  ::close(fd);
}

double PeakRssMib() {
  struct rusage ru;
  ::getrusage(RUSAGE_SELF, &ru);
#ifdef __APPLE__
  return ru.ru_maxrss / 1048576.0;
#else
  return ru.ru_maxrss / 1024.0;
#endif
}

}  // namespace

int main(int argc, char** argv) {
  int log_mib = 64, keys = 20000, puts = 1000, run = 0, flush_mib = 0;
  std::string parent = "/tmp";
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string f = argv[i];
    if (f == "--log-mib") log_mib = std::atoi(argv[i + 1]);
    else if (f == "--keys") keys = std::atoi(argv[i + 1]);
    else if (f == "--puts") puts = std::atoi(argv[i + 1]);
    else if (f == "--run") run = std::atoi(argv[i + 1]);
    else if (f == "--dir") parent = argv[i + 1];
    else if (f == "--flush-mib") flush_mib = std::atoi(argv[i + 1]);
    else { std::fprintf(stderr, "unknown flag %s\n", f.c_str()); return 2; }
  }
  std::string dir = parent + "/logkv-growth-XXXXXX";
  if (!::mkdtemp(dir.data())) Die("mkdtemp");
  const std::string log = dir + "/data.log";
  const std::string value(1024, 'v');
  std::mt19937 rng(run);
  auto key = [&](uint32_t i) { return "key-" + std::to_string(i % keys); };
  auto row = [&](const char* metric, double v) {
    std::printf("%d,%d,%s,%.4f\n", log_mib, run, metric, v);
  };

  logkv::Options fast;
  fast.sync = false;
  {
    auto db = logkv::DB::Open(dir, fast);
    for (int i = 0; i < keys; ++i) db->Put(key(i), value);
    // The fill doesn't sync, so its writes pile up in the page cache. With
    // --flush-mib, flush them that often (needed under a tight memory cap).
    int fd = ::open(log.c_str(), O_RDONLY);
    uint64_t flushed = 0;
    while (db->log_bytes() < uint64_t(log_mib) << 20) {
      db->Put(key(rng()), value);
      if (flush_mib && db->log_bytes() - flushed >= uint64_t(flush_mib) << 20) {
        if (::fsync(fd) != 0) Die("fsync");
        flushed = db->log_bytes();
      }
    }
    ::close(fd);
  }
  {
    auto db = logkv::DB::Open(dir);
    db->Put(key(0), value);  // flushes the fill, so it isn't charged to a put
    std::vector<double> ms;
    for (int i = 0; i < puts; ++i) {
      std::string k = key(rng());
      auto t0 = Clock::now();
      db->Put(k, value);
      ms.push_back(Since(t0) * 1e3);
    }
    row("durable_put_p50_ms", Pct(ms, 50));
    row("durable_put_p99_ms", Pct(ms, 99));
    row("log_mib", db->log_bytes() / 1048576.0);
  }
  Evict(log);
  row("cached_before_cold_open", Cached(log));
  auto t0 = Clock::now();
  logkv::DB::Open(dir).reset();
  row("cold_open_ms", Since(t0) * 1e3);
  t0 = Clock::now();
  auto db = logkv::DB::Open(dir, fast);
  row("warm_open_ms", Since(t0) * 1e3);
  {
    std::atomic<bool> stop{false};
    std::atomic<int> done{0};
    double longest = 0;
    std::thread writer([&] {
      std::mt19937 r(run + 1000);
      while (!stop) {
        std::string k = key(r());
        auto t = Clock::now();
        db->Put(k, value);
        longest = std::max(longest, Since(t) * 1e3);
        ++done;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
      }
    });
    while (done < 100) std::this_thread::yield();
    t0 = Clock::now();
    db->Compact();
    row("compact_ms", Since(t0) * 1e3);
    const int before = done;
    while (done < before + 100) std::this_thread::yield();
    stop = true;
    writer.join();
    row("longest_put_during_compact_ms", longest);
    row("compacted_mib", db->log_bytes() / 1048576.0);
  }
  db.reset();
  Evict(log);
  t0 = Clock::now();
  logkv::DB::Open(dir).reset();
  row("cold_open_after_compact_ms", Since(t0) * 1e3);
  row("peak_rss_mib", PeakRssMib());
  std::system(("rm -rf '" + dir + "'").c_str());
  return 0;
}
