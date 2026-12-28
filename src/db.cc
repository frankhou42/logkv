#include "logkv/db.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <system_error>

#include "crc32.h"

namespace logkv {
namespace {

constexpr uint32_t kHeaderSize = 8;               // crc32 + len
constexpr uint32_t kMaxRecord = 64u << 20;        // sanity bound on len
constexpr uint32_t kOpHeaderSize = 1 + 4 + 4;     // op + key_len + val_len
constexpr size_t kCompactChunk = 1u << 20;        // target payload size
constexpr uint8_t kOpPut = 1;
constexpr uint8_t kOpDelete = 2;
constexpr const char* kLogName = "data.log";
constexpr const char* kCompactName = "data.log.compact";

[[noreturn]] void ThrowErrno(const std::string& what) {
  throw std::system_error(errno, std::generic_category(), what);
}

void PutU32(std::string* dst, uint32_t v) {
  char b[4] = {static_cast<char>(v), static_cast<char>(v >> 8),
               static_cast<char>(v >> 16), static_cast<char>(v >> 24)};
  dst->append(b, 4);
}

uint32_t GetU32(const char* p) {
  const auto* u = reinterpret_cast<const uint8_t*>(p);
  return uint32_t(u[0]) | uint32_t(u[1]) << 8 | uint32_t(u[2]) << 16 |
         uint32_t(u[3]) << 24;
}

void EncodeOp(std::string* dst, uint8_t op, std::string_view key,
              std::string_view value) {
  dst->push_back(static_cast<char>(op));
  PutU32(dst, static_cast<uint32_t>(key.size()));
  PutU32(dst, static_cast<uint32_t>(value.size()));
  dst->append(key);
  dst->append(value);
}

std::string EncodeRecord(std::string_view payload) {
  std::string len;
  PutU32(&len, static_cast<uint32_t>(payload.size()));
  uint32_t crc = Crc32(len.data(), 4);
  crc = Crc32(payload.data(), payload.size(), crc);
  std::string rec;
  rec.reserve(kHeaderSize + payload.size());
  PutU32(&rec, crc);
  rec += len;
  rec.append(payload);
  return rec;
}

void PwriteAll(int fd, const char* p, size_t n, uint64_t off) {
  while (n > 0) {
    ssize_t w = ::pwrite(fd, p, n, static_cast<off_t>(off));
    if (w < 0) {
      if (errno == EINTR) continue;
      ThrowErrno("pwrite");
    }
    p += w;
    n -= static_cast<size_t>(w);
    off += static_cast<uint64_t>(w);
  }
}

// Returns false on a short read (end of file).
bool PreadAll(int fd, char* p, size_t n, uint64_t off) {
  while (n > 0) {
    ssize_t r = ::pread(fd, p, n, static_cast<off_t>(off));
    if (r < 0) {
      if (errno == EINTR) continue;
      ThrowErrno("pread");
    }
    if (r == 0) return false;
    p += r;
    n -= static_cast<size_t>(r);
    off += static_cast<uint64_t>(r);
  }
  return true;
}

// Durable flush of file data. Plain fsync on macOS only reaches the drive's
// volatile cache; F_FULLFSYNC asks the drive to flush it.
void SyncFd(int fd) {
#ifdef __APPLE__
  if (::fcntl(fd, F_FULLFSYNC) == 0) return;
  if (::fsync(fd) != 0) ThrowErrno("fsync");
#else
  if (::fdatasync(fd) != 0) ThrowErrno("fdatasync");
#endif
}

// Makes a create/rename inside `dir` durable.
void SyncDir(const std::string& dir) {
  int fd = ::open(dir.c_str(), O_RDONLY);
  if (fd < 0) ThrowErrno("open dir " + dir);
  int rc = ::fsync(fd);
  int saved = errno;
  ::close(fd);
  if (rc != 0) {
    errno = saved;
    ThrowErrno("fsync dir " + dir);
  }
}

// Validates an encoded op list without applying it. Returns false if the
// bytes do not parse as exactly `count` ops.
bool ValidateOps(std::string_view ops, uint32_t count) {
  size_t pos = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (ops.size() - pos < kOpHeaderSize) return false;
    uint8_t op = static_cast<uint8_t>(ops[pos]);
    if (op != kOpPut && op != kOpDelete) return false;
    uint64_t klen = GetU32(ops.data() + pos + 1);
    uint64_t vlen = GetU32(ops.data() + pos + 5);
    pos += kOpHeaderSize;
    if (ops.size() - pos < klen + vlen) return false;
    pos += klen + vlen;
  }
  return pos == ops.size();
}

// Reads the record at `off` into *payload. Returns null if it is valid, else
// what is wrong with it.
const char* ReadRecord(int fd, uint64_t off, uint64_t size, std::string* payload) {
  char hdr[kHeaderSize];
  if (off + kHeaderSize > size || !PreadAll(fd, hdr, kHeaderSize, off))
    return "incomplete header";
  uint32_t len = GetU32(hdr + 4);
  if (len < 4 || len > kMaxRecord) return "impossible length";
  if (off + kHeaderSize + len > size) return "record runs past the end of the file";
  payload->resize(len);
  if (!PreadAll(fd, payload->data(), len, off + kHeaderSize)) return "short read";
  uint32_t crc = Crc32(hdr + 4, 4);
  crc = Crc32(payload->data(), len, crc);
  if (crc != GetU32(hdr)) return "checksum mismatch";
  if (!ValidateOps(std::string_view(*payload).substr(4), GetU32(payload->data())))
    return "malformed operations";
  return nullptr;
}

// Offset of the first valid record that starts after `bad`. The bad record's
// own length can't be trusted, so every byte offset is tried. The fields of the
// record and its first op are checked first, so few offsets need a checksum.
std::optional<uint64_t> FindRecordAfter(int fd, uint64_t bad, uint64_t size) {
  constexpr uint64_t kMinRecord = kHeaderSize + 4 + kOpHeaderSize;
  constexpr uint64_t kWindow = 1u << 20;
  std::string buf, payload;
  for (uint64_t base = bad + 1; base + kMinRecord <= size; base += kWindow) {
    buf.resize(std::min(kWindow + kMinRecord - 1, size - base));
    if (!PreadAll(fd, buf.data(), buf.size(), base)) return std::nullopt;
    for (uint64_t i = 0; i < kWindow && i + kMinRecord <= buf.size(); ++i) {
      const char* p = buf.data() + i;
      const uint64_t len = GetU32(p + 4);
      const uint8_t op = static_cast<uint8_t>(p[12]);
      if (len > kMaxRecord || base + i + kHeaderSize + len > size) continue;
      if (GetU32(p + 8) == 0 || (op != kOpPut && op != kOpDelete)) continue;
      if (4 + kOpHeaderSize + uint64_t(GetU32(p + 13)) + GetU32(p + 17) > len) continue;
      if (!ReadRecord(fd, base + i, size, &payload)) return base + i;
    }
  }
  return std::nullopt;
}

}  // namespace

// ---------------------------------------------------------------- WriteBatch

void WriteBatch::Put(std::string_view key, std::string_view value) {
  EncodeOp(&ops_, kOpPut, key, value);
  ++count_;
}

void WriteBatch::Delete(std::string_view key) {
  EncodeOp(&ops_, kOpDelete, key, {});
  ++count_;
}

// ------------------------------------------------------------------------ DB

DB::DB(std::string dir, Options opts)
    : dir_(std::move(dir)), log_path_(dir_ + "/" + kLogName), opts_(opts) {
  if (const char* f = std::getenv("LOGKV_FAULT")) {
    std::string_view s(f);
    constexpr std::string_view kTorn = "torn_write:";
    if (s.substr(0, kTorn.size()) == kTorn)
      torn_write_at_ = std::strtoull(f + kTorn.size(), nullptr, 10);
  }
}

DB::~DB() {
  if (fd_ >= 0) ::close(fd_);
  if (lock_fd_ >= 0) ::close(lock_fd_);  // releases the flock
}

std::unique_ptr<DB> DB::Open(const std::string& dir, Options opts) {
  if (::mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST)
    ThrowErrno("mkdir " + dir);
  // Until the parent directory is synced, a power loss can drop `dir` and
  // every write in it. Synced on each open, not only when mkdir succeeds,
  // because an earlier process may have died between the two steps.
  SyncDir(std::filesystem::canonical(dir).parent_path().string());

  std::unique_ptr<DB> db(new DB(dir, opts));

  std::string lock_path = dir + "/LOCK";
  db->lock_fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0644);
  if (db->lock_fd_ < 0) ThrowErrno("open " + lock_path);
  if (::flock(db->lock_fd_, LOCK_EX | LOCK_NB) != 0)
    throw std::runtime_error("logkv: " + dir + " is locked by another process");

  // A leftover compaction file means we crashed before its rename; the old
  // log is still authoritative.
  std::string compact_path = dir + "/" + kCompactName;
  ::unlink(compact_path.c_str());

  db->fd_ = ::open(db->log_path_.c_str(), O_CREAT | O_RDWR, 0644);
  if (db->fd_ < 0) ThrowErrno("open " + db->log_path_);
  SyncDir(dir);  // on each open, for the same reason as above

  db->Recover();
  return db;
}

void DB::Recover() {
  struct stat st;
  if (::fstat(fd_, &st) != 0) ThrowErrno("fstat");
  const uint64_t size = static_cast<uint64_t>(st.st_size);

  uint64_t off = 0;
  std::string payload;
  const char* problem = nullptr;
  while (off < size) {
    problem = ReadRecord(fd_, off, size, &payload);
    if (problem) break;
    uint32_t count = GetU32(payload.data());
    ApplyOps(std::string_view(payload).substr(4), count, off + kHeaderSize + 4);
    stats_.records++;
    stats_.ops += count;
    off += kHeaderSize + payload.size();
  }

  if (problem && opts_.recovery == Recovery::kStrict) {
    if (auto next = FindRecordAfter(fd_, off, size)) {
      throw CorruptionError(
          "logkv: " + log_path_ + " is corrupt at offset " + std::to_string(off) +
              " (" + problem + "), but there are valid records from offset " +
              std::to_string(*next) + " on. The file was not changed.",
          off, *next);
    }
  }

  stats_.valid_bytes = off;
  stats_.discarded_bytes = size - off;
  end_ = off;
  if (off < size) {
    // Cut the bad tail off before new appends land behind it.
    if (::ftruncate(fd_, static_cast<off_t>(off)) != 0) ThrowErrno("ftruncate");
    SyncFd(fd_);
  }
}

void DB::ApplyOps(std::string_view ops, uint32_t count, uint64_t ops_offset) {
  size_t pos = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint8_t op = static_cast<uint8_t>(ops[pos]);
    uint32_t klen = GetU32(ops.data() + pos + 1);
    uint32_t vlen = GetU32(ops.data() + pos + 5);
    pos += kOpHeaderSize;
    std::string key(ops.data() + pos, klen);
    pos += klen;
    if (op == kOpPut) {
      index_[std::move(key)] = Loc{ops_offset + pos, vlen};
    } else {
      index_.erase(key);
    }
    pos += vlen;
  }
}

void DB::AppendRecord(const std::string& payload) {
  if (broken_)
    throw std::runtime_error("logkv: an earlier write failed; reopen the DB");
  std::string rec = EncodeRecord(payload);
  ++appends_;
  if (torn_write_at_ != 0 && appends_ == torn_write_at_) {
    PwriteAll(fd_, rec.data(), rec.size() / 2, end_);
    SyncFd(fd_);
    std::_Exit(42);
  }
  try {
    PwriteAll(fd_, rec.data(), rec.size(), end_);
    if (opts_.sync) SyncFd(fd_);
  } catch (...) {
    // After a failed write or fsync the on-disk state is unknown (the kernel
    // may have dropped dirty pages), so refuse further writes. Recovery on
    // the next Open re-establishes what is actually durable.
    broken_ = true;
    throw;
  }
  end_ += rec.size();
}

void DB::Write(const WriteBatch& batch) {
  if (batch.empty()) return;
  std::string payload;
  payload.reserve(4 + batch.ops_.size());
  PutU32(&payload, batch.count_);
  payload += batch.ops_;

  std::lock_guard<std::mutex> l(mu_);
  uint64_t record_offset = end_;
  AppendRecord(payload);
  ApplyOps(std::string_view(payload).substr(4), batch.count_,
           record_offset + kHeaderSize + 4);
}

void DB::Put(std::string_view key, std::string_view value) {
  WriteBatch b;
  b.Put(key, value);
  Write(b);
}

void DB::Delete(std::string_view key) {
  WriteBatch b;
  b.Delete(key);
  Write(b);
}

std::optional<std::string> DB::Get(std::string_view key) const {
  std::lock_guard<std::mutex> l(mu_);
  auto it = index_.find(std::string(key));
  if (it == index_.end()) return std::nullopt;
  std::string value(it->second.len, '\0');
  if (!PreadAll(fd_, value.data(), value.size(), it->second.offset))
    throw std::runtime_error("logkv: short read; log truncated underneath us");
  return value;
}

std::vector<std::string> DB::Keys() const {
  std::lock_guard<std::mutex> l(mu_);
  std::vector<std::string> keys;
  keys.reserve(index_.size());
  for (const auto& kv : index_) keys.push_back(kv.first);
  return keys;
}

size_t DB::Size() const {
  std::lock_guard<std::mutex> l(mu_);
  return index_.size();
}

uint64_t DB::log_bytes() const {
  std::lock_guard<std::mutex> l(mu_);
  return end_;
}

void DB::Compact() {
  std::lock_guard<std::mutex> l(mu_);
  if (broken_)
    throw std::runtime_error("logkv: an earlier write failed; reopen the DB");

  const std::string tmp = dir_ + "/" + kCompactName;
  int out = ::open(tmp.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
  if (out < 0) ThrowErrno("open " + tmp);

  std::unordered_map<std::string, Loc> new_index;
  new_index.reserve(index_.size());
  uint64_t out_end = 0;
  std::string ops, value;
  uint32_t count = 0;

  auto flush = [&] {
    if (count == 0) return;
    std::string payload;
    PutU32(&payload, count);
    payload += ops;
    std::string rec = EncodeRecord(payload);
    PwriteAll(out, rec.data(), rec.size(), out_end);
    // Record where each value landed in the new file.
    uint64_t ops_offset = out_end + kHeaderSize + 4;
    size_t pos = 0;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t klen = GetU32(ops.data() + pos + 1);
      uint32_t vlen = GetU32(ops.data() + pos + 5);
      pos += kOpHeaderSize;
      std::string key(ops.data() + pos, klen);
      pos += klen;
      new_index[std::move(key)] = Loc{ops_offset + pos, vlen};
      pos += vlen;
    }
    out_end += rec.size();
    ops.clear();
    count = 0;
  };

  try {
    for (const auto& [key, loc] : index_) {
      value.resize(loc.len);
      if (!PreadAll(fd_, value.data(), loc.len, loc.offset))
        throw std::runtime_error("logkv: short read during compaction");
      EncodeOp(&ops, kOpPut, key, value);
      ++count;
      if (ops.size() >= kCompactChunk) flush();
    }
    flush();
    SyncFd(out);
  } catch (...) {
    ::close(out);
    ::unlink(tmp.c_str());
    throw;
  }

  // Commit point: rename is atomic, and the directory fsync makes it durable.
  if (::rename(tmp.c_str(), log_path_.c_str()) != 0) {
    int saved = errno;
    ::close(out);
    ::unlink(tmp.c_str());
    errno = saved;
    ThrowErrno("rename");
  }
  try {
    SyncDir(dir_);
  } catch (...) {
    // The old log no longer has a name, so writes to fd_ would be lost, and we
    // can't tell whether the rename is durable. Either log holds every
    // acknowledged write, so reopening is safe.
    broken_ = true;
    ::close(out);
    throw;
  }

  ::close(fd_);
  fd_ = out;  // same inode now lives at log_path_
  end_ = out_end;
  index_ = std::move(new_index);
}

}  // namespace logkv
