// Command-line front end for LogKV, plus the writer/verify pair used by the
// crash demo.
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>

#include "logkv/db.h"

namespace {

int Usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  logkv put     DIR KEY VALUE\n"
               "  logkv get     DIR KEY\n"
               "  logkv del     DIR KEY\n"
               "  logkv scan    DIR\n"
               "  logkv stats   DIR\n"
               "  logkv compact DIR\n"
               "  logkv repair  DIR            # cut the log at the first bad record\n"
               "  logkv writer  DIR START      # put key-i forever, print 'ACK i'\n"
               "  logkv verify  DIR ACKED      # check keys [0, ACKED) survived\n"
               "  logkv replay  DIR sync|nosync  # run ops from stdin, print 'ACK n'\n"
               "\n"
               "A log that is damaged before its last record is refused (exit 3), and\n"
               "'repair' drops everything from the damage on. Copy the file first.\n");
  return 2;
}

std::string KeyFor(uint64_t i) { return "key-" + std::to_string(i); }

// Deterministic, variable-length value so records have different sizes.
std::string ValueFor(uint64_t i) {
  std::string v = "value-" + std::to_string(i) + "-";
  v.append(16 + (i * 37) % 1000, static_cast<char>('a' + i % 26));
  return v;
}

void Ack(uint64_t i) {
  std::string ack = "ACK " + std::to_string(i) + "\n";
  if (::write(STDOUT_FILENO, ack.data(), ack.size()) < 0) std::exit(1);
}

// Runs ops from stdin: "put K V", "del K", "commit" (writes the ops since the
// last commit as one batch, then prints 'ACK n', n = ops committed so far) and
// "compact". The power-cut simulator generates the script, so it knows the
// exact state the store should have after every op.
void Replay(logkv::DB* db) {
  std::string word, key, value;
  logkv::WriteBatch batch;
  uint64_t ops = 0;
  while (std::cin >> word) {
    if (word == "put") {
      std::cin >> key >> value;
      batch.Put(key, value);
      ++ops;
    } else if (word == "del") {
      std::cin >> key;
      batch.Delete(key);
      ++ops;
    } else if (word == "commit") {
      db->Write(batch);
      batch = {};
      Ack(ops);
    } else if (word == "compact") {
      db->Compact();
    } else {
      throw std::runtime_error("replay: unknown op " + word);
    }
  }
}

void PrintStats(const logkv::DB& db) {
  const auto& s = db.recovery_stats();
  std::printf("recovered_records=%llu recovered_ops=%llu valid_bytes=%llu "
              "discarded_tail_bytes=%llu live_keys=%zu\n",
              (unsigned long long)s.records, (unsigned long long)s.ops,
              (unsigned long long)s.valid_bytes,
              (unsigned long long)s.discarded_bytes, db.Size());
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) return Usage();
  const std::string cmd = argv[1];
  const std::string dir = argv[2];

  try {
    logkv::Options opts;
    if (cmd == "replay" && argc == 4) opts.sync = std::string(argv[3]) != "nosync";
    if (cmd == "repair" && argc == 3) opts.recovery = logkv::Recovery::kTruncate;
    auto db = logkv::DB::Open(dir, opts);

    if (cmd == "put" && argc == 5) {
      db->Put(argv[3], argv[4]);
    } else if (cmd == "get" && argc == 4) {
      auto v = db->Get(argv[3]);
      if (!v) return 1;
      std::cout << *v << "\n";
    } else if (cmd == "del" && argc == 4) {
      db->Delete(argv[3]);
    } else if (cmd == "scan" && argc == 3) {
      auto keys = db->Keys();
      std::sort(keys.begin(), keys.end());
      for (const auto& k : keys) std::cout << k << "\t" << *db->Get(k) << "\n";
    } else if ((cmd == "stats" || cmd == "repair") && argc == 3) {
      PrintStats(*db);
    } else if (cmd == "compact" && argc == 3) {
      uint64_t before = db->log_bytes();
      db->Compact();
      std::printf("compacted %llu -> %llu bytes\n", (unsigned long long)before,
                  (unsigned long long)db->log_bytes());
    } else if (cmd == "writer" && argc == 4) {
      // Each ACK is printed with a raw write(2) only after Put returned, i.e.
      // after the record was fsynced. Whoever reads our stdout learns exactly
      // which keys were committed, even if we are SIGKILLed right after.
      uint64_t i = std::strtoull(argv[3], nullptr, 10);
      for (;; ++i) {
        db->Put(KeyFor(i), ValueFor(i));
        Ack(i);
      }
    } else if (cmd == "replay" && argc == 4) {
      Replay(db.get());
    } else if (cmd == "verify" && argc == 4) {
      uint64_t acked = std::strtoull(argv[3], nullptr, 10);
      PrintStats(*db);
      uint64_t missing = 0, wrong = 0;
      for (uint64_t i = 0; i < acked; ++i) {
        auto v = db->Get(KeyFor(i));
        if (!v) {
          if (missing++ < 5) std::printf("MISSING %s\n", KeyFor(i).c_str());
        } else if (*v != ValueFor(i)) {
          if (wrong++ < 5) std::printf("WRONG   %s\n", KeyFor(i).c_str());
        }
      }
      // Keys past the last ACK may exist (written but killed before the ACK
      // was printed); they must still have the right value.
      uint64_t extra = 0;
      for (uint64_t i = acked;; ++i) {
        auto v = db->Get(KeyFor(i));
        if (!v) break;
        if (*v != ValueFor(i)) ++wrong;
        ++extra;
      }
      std::printf("acked=%llu missing=%llu wrong=%llu unacked_but_present=%llu\n",
                  (unsigned long long)acked, (unsigned long long)missing,
                  (unsigned long long)wrong, (unsigned long long)extra);
      return (missing == 0 && wrong == 0) ? 0 : 1;
    } else {
      return Usage();
    }
  } catch (const logkv::CorruptionError& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 3;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 1;
  }
  return 0;
}
