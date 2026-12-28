// LogKV: a single-file, append-only key-value store with crash recovery.
//
// On-disk format (data.log) is a sequence of records:
//
//   +-----------+-----------+------------------------------+
//   | crc32 (4) | len (4)   | payload (len bytes)          |
//   +-----------+-----------+------------------------------+
//
//   payload = count (4) then `count` ops, each:
//             op (1) | key_len (4) | val_len (4) | key | value
//
// crc32 covers `len` and `payload`. Every write, including a single Put, is
// one record, so a WriteBatch is atomic: on recovery a record is either fully
// valid or it is discarded together with everything after it.
//
// All integers are little-endian.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace logkv {

// What Open does when it finds a bad record.
//
// A crash can only damage the end of the log, so a bad record with nothing
// valid after it is a torn write: both modes cut it off. A bad record with
// valid records after it was damaged later (bit rot, a stray write), and those
// later records hold acknowledged data.
enum class Recovery {
  kStrict,    // throw CorruptionError and leave the file untouched
  kTruncate,  // cut the log at the first bad record, wherever it is
};

class CorruptionError : public std::runtime_error {
 public:
  CorruptionError(const std::string& what, uint64_t bad, uint64_t next)
      : std::runtime_error(what), bad_offset(bad), next_valid_offset(next) {}
  const uint64_t bad_offset;         // start of the first bad record
  const uint64_t next_valid_offset;  // first valid record after it
};

struct Options {
  // When true, Put/Delete/Write return only after the record is on stable
  // storage (fdatasync on Linux, F_FULLFSYNC on macOS). When false, a process
  // crash loses nothing but a power loss can lose recent writes.
  bool sync = true;

  // With sync = false, a power loss can also leave a hole in the middle of the
  // unsynced part of the log. kStrict reports that as corruption too.
  Recovery recovery = Recovery::kStrict;
};

struct RecoveryStats {
  uint64_t records = 0;          // valid records replayed
  uint64_t ops = 0;              // puts + deletes replayed
  uint64_t valid_bytes = 0;      // length of the valid log prefix
  uint64_t discarded_bytes = 0;  // torn or corrupt tail that was truncated
};

class WriteBatch {
 public:
  void Put(std::string_view key, std::string_view value);
  void Delete(std::string_view key);
  size_t size() const { return count_; }
  bool empty() const { return count_ == 0; }

 private:
  friend class DB;
  std::string ops_;  // encoded ops, without the count prefix
  uint32_t count_ = 0;
};

class DB {
 public:
  // Opens (creating if needed) the store in `dir`, replays the log, and
  // truncates a torn tail. Damage before the tail is handled as
  // Options::recovery says. Takes an exclusive flock on the directory; a
  // second Open on the same directory throws.
  static std::unique_ptr<DB> Open(const std::string& dir, Options opts = {});
  ~DB();

  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;

  void Put(std::string_view key, std::string_view value);
  void Delete(std::string_view key);
  void Write(const WriteBatch& batch);  // atomic
  std::optional<std::string> Get(std::string_view key) const;

  // Snapshot of all live keys (unordered).
  std::vector<std::string> Keys() const;
  size_t Size() const;

  // Rewrites the log with only live keys, then atomically renames it over
  // the old log. A crash at any point leaves either the old or the new log.
  void Compact();

  const RecoveryStats& recovery_stats() const { return stats_; }
  uint64_t log_bytes() const;

 private:
  struct Loc {
    uint64_t offset;  // file offset of the value bytes
    uint32_t len;
  };

  DB(std::string dir, Options opts);
  void Recover();
  void AppendRecord(const std::string& payload);
  void ApplyOps(std::string_view ops, uint32_t count, uint64_t payload_offset);

  const std::string dir_;
  const std::string log_path_;
  const Options opts_;
  int fd_ = -1;
  int lock_fd_ = -1;
  uint64_t end_ = 0;  // offset where the next record goes
  bool broken_ = false;  // a write or fsync failed; refuse further writes
  RecoveryStats stats_;
  std::unordered_map<std::string, Loc> index_;
  mutable std::mutex mu_;

  // Fault injection for tests/demos: LOGKV_FAULT=torn_write:N makes the N-th
  // record append (1-based) write only half its bytes and then _exit(42),
  // simulating a crash in the middle of a write.
  uint64_t appends_ = 0;
  uint64_t torn_write_at_ = 0;
};

}  // namespace logkv
