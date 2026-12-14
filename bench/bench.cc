// LogKV benchmark. Three measurements, each repeated --runs times:
//
//   write   per-op latency and throughput under three durability policies:
//             fsync-per-put  every Put is durable before it returns
//             batch-16       16 puts per WriteBatch, one fsync per batch
//             no-sync        page cache only (survives kill -9, not power loss)
//   read    Get latency on a store holding --keys keys
//   recover time for DB::Open to replay logs of fixed sizes
//
// Human-readable summary on stdout; raw per-run numbers as CSV to --csv.
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "logkv/db.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Args {
  int runs = 3;
  int write_ops = 2000;     // per run, per policy (fsync-per-put uses 1/4)
  int keys = 100000;        // read benchmark store size
  int reads = 100000;
  std::string csv = "results/bench.csv";
};

std::string TempDir() {
  char tmpl[] = "/tmp/logkv-bench-XXXXXX";
  return ::mkdtemp(tmpl);
}

void RemoveDir(const std::string& d) { std::system(("rm -rf '" + d + "'").c_str()); }

double Pct(std::vector<double> v, double p) {
  std::sort(v.begin(), v.end());
  size_t i = static_cast<size_t>(p / 100.0 * (v.size() - 1) + 0.5);
  return v[std::min(i, v.size() - 1)];
}

double Median(std::vector<double> v) { return Pct(std::move(v), 50); }

double Since(Clock::time_point t0) {
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

std::ofstream g_csv;

void Csv(const std::string& bench, const std::string& config, int run,
         const std::string& metric, double value) {
  g_csv << bench << "," << config << "," << run << "," << metric << "," << value
        << "\n";
}

void BenchWrites(const Args& a) {
  std::printf("\n== write: 100 B values, latency per Write() call ==\n");
  std::printf("%-14s %10s %10s %10s %12s\n", "policy", "p50 us", "p95 us",
              "p99 us", "puts/s");
  struct Policy { const char* name; bool sync; int batch; int ops; };
  const Policy policies[] = {{"fsync-per-put", true, 1, a.write_ops / 4},
                             {"batch-16", true, 16, a.write_ops},
                             {"no-sync", false, 1, a.write_ops}};
  const std::string value(100, 'v');
  for (const auto& p : policies) {
    std::vector<double> p50s, p95s, p99s, tputs;
    for (int run = 0; run < a.runs; ++run) {
      std::string dir = TempDir();
      logkv::Options o;
      o.sync = p.sync;
      auto db = logkv::DB::Open(dir, o);
      std::vector<double> lat;
      auto start = Clock::now();
      for (int i = 0; i < p.ops; i += p.batch) {
        logkv::WriteBatch b;
        for (int j = i; j < i + p.batch && j < p.ops; ++j)
          b.Put("key-" + std::to_string(j), value);
        auto t0 = Clock::now();
        db->Write(b);
        lat.push_back(Since(t0) * 1e6);
      }
      double tput = p.ops / Since(start);
      p50s.push_back(Pct(lat, 50));
      p95s.push_back(Pct(lat, 95));
      p99s.push_back(Pct(lat, 99));
      tputs.push_back(tput);
      Csv("write", p.name, run, "p50_us", p50s.back());
      Csv("write", p.name, run, "p95_us", p95s.back());
      Csv("write", p.name, run, "p99_us", p99s.back());
      Csv("write", p.name, run, "puts_per_s", tput);
      db.reset();
      RemoveDir(dir);
    }
    std::printf("%-14s %10.1f %10.1f %10.1f %12.0f\n", p.name, Median(p50s),
                Median(p95s), Median(p99s), Median(tputs));
  }
}

void BenchReads(const Args& a) {
  std::printf("\n== read: random Get() on %d keys, 100 B values ==\n", a.keys);
  std::string dir = TempDir();
  {
    logkv::Options o;
    o.sync = false;
    auto db = logkv::DB::Open(dir, o);
    const std::string value(100, 'v');
    for (int i = 0; i < a.keys; i += 1000) {
      logkv::WriteBatch b;
      for (int j = i; j < i + 1000 && j < a.keys; ++j)
        b.Put("key-" + std::to_string(j), value);
      db->Write(b);
    }
  }
  std::vector<double> p50s, p95s;
  for (int run = 0; run < a.runs; ++run) {
    auto db = logkv::DB::Open(dir);
    std::mt19937 rng(run);
    std::vector<double> lat;
    lat.reserve(a.reads);
    for (int i = 0; i < a.reads; ++i) {
      std::string k = "key-" + std::to_string(rng() % a.keys);
      auto t0 = Clock::now();
      auto v = db->Get(k);
      lat.push_back(Since(t0) * 1e6);
      if (!v) std::abort();
    }
    p50s.push_back(Pct(lat, 50));
    p95s.push_back(Pct(lat, 95));
    Csv("read", "keys=" + std::to_string(a.keys), run, "p50_us", p50s.back());
    Csv("read", "keys=" + std::to_string(a.keys), run, "p95_us", p95s.back());
  }
  std::printf("p50 %.2f us   p95 %.2f us   (page cache warm)\n", Median(p50s),
              Median(p95s));
  RemoveDir(dir);
}

void BenchRecovery(const Args& a) {
  std::printf("\n== recover: DB::Open on a log of fixed size, 1 KiB values ==\n");
  std::printf("%10s %10s %12s %10s\n", "log MiB", "records", "open ms", "MiB/s");
  const std::string value(1024, 'r');
  for (int mib : {1, 16, 128}) {
    std::string dir = TempDir();
    uint64_t target = uint64_t(mib) << 20;
    {
      logkv::Options o;
      o.sync = false;
      auto db = logkv::DB::Open(dir, o);
      for (int i = 0; db->log_bytes() < target; ++i)
        db->Put("key-" + std::to_string(i % 50000), value);  // with overwrites
    }
    std::vector<double> ms;
    uint64_t records = 0;
    for (int run = 0; run < a.runs; ++run) {
      auto t0 = Clock::now();
      auto db = logkv::DB::Open(dir);
      ms.push_back(Since(t0) * 1e3);
      records = db->recovery_stats().records;
      Csv("recover", "MiB=" + std::to_string(mib), run, "open_ms", ms.back());
    }
    double med = Median(ms);
    std::printf("%10d %10llu %12.1f %10.0f\n", mib, (unsigned long long)records,
                med, mib / (med / 1e3));
    RemoveDir(dir);
  }
}

}  // namespace

int main(int argc, char** argv) {
  Args a;
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string f = argv[i];
    if (f == "--runs") a.runs = std::atoi(argv[i + 1]);
    else if (f == "--write-ops") a.write_ops = std::atoi(argv[i + 1]);
    else if (f == "--keys") a.keys = std::atoi(argv[i + 1]);
    else if (f == "--csv") a.csv = argv[i + 1];
    else { std::fprintf(stderr, "unknown flag %s\n", f.c_str()); return 2; }
  }
  g_csv.open(a.csv);
  if (!g_csv) { std::fprintf(stderr, "cannot write %s\n", a.csv.c_str()); return 1; }
  g_csv << "bench,config,run,metric,value\n";
  std::printf("runs=%d (table shows the median across runs); raw CSV: %s\n",
              a.runs, a.csv.c_str());
  BenchWrites(a);
  BenchReads(a);
  BenchRecovery(a);
  return 0;
}
