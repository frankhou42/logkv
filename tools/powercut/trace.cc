// Records every file-system call that LogKV makes, in order, without changing
// LogKV. Loaded with LD_PRELOAD (Linux) or DYLD_INSERT_LIBRARIES (macOS).
//
// Each line of $LOGKV_TRACE is one successful call:
//   mkdir PATH | open FD FLAGS PATH | close FD | sync FD | truncate FD LEN
//   pwrite FD OFFSET HEXDATA | rename FROM TO | unlink PATH | out HEXDATA
// FLAGS is "c" when the call may create the file, else "-". `out` is a write
// to stdout: the moment a commit was acknowledged. On macOS only F_FULLFSYNC
// counts as a sync of a file, because plain fsync stops at the drive's cache.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef __APPLE__
// Calls made inside the interposing library reach the real functions.
#define WRAP(name) my_##name
#define REAL(name) ::name
#define HOOK(name)                                                     \
  __attribute__((used, section("__DATA,__interpose"))) static struct { \
    const void* mine;                                                  \
    const void* real;                                                  \
  } hook_##name = {reinterpret_cast<const void*>(&my_##name),          \
                   reinterpret_cast<const void*>(&::name)}
#else
#define WRAP(name) name
#define REAL(name) \
  (reinterpret_cast<decltype(&::name)>(::dlsym(RTLD_NEXT, #name)))
#define HOOK(name) static_assert(true)
#endif

namespace {

// Stays -1 until this library is initialized: the system calls some of these
// functions during startup, before the C++ runtime can allocate.
int g_trace = -1;

__attribute__((constructor)) void Start() {
  if (const char* path = std::getenv("LOGKV_TRACE"))
    g_trace = REAL(open)(path, O_CREAT | O_WRONLY | O_APPEND, 0644);
}

void Log(const std::string& line) {
  int saved = errno;
  std::string s = line + "\n";
  if (REAL(write)(g_trace, s.data(), s.size()) != static_cast<ssize_t>(s.size()))
    std::abort();  // a trace with a missing call would prove nothing
  errno = saved;
}

std::string Hex(const void* data, size_t n) {
  static const char* digits = "0123456789abcdef";
  const auto* p = static_cast<const unsigned char*>(data);
  std::string s;
  s.reserve(2 * n);
  for (size_t i = 0; i < n; ++i) {
    s.push_back(digits[p[i] >> 4]);
    s.push_back(digits[p[i] & 15]);
  }
  return s;
}

[[maybe_unused]] bool IsDir(int fd) {
  struct stat st;
  return ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode);
}

}  // namespace

extern "C" {

int WRAP(open)(const char* path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list ap;
    va_start(ap, flags);
    mode = static_cast<mode_t>(va_arg(ap, int));
    va_end(ap);
  }
  int fd = REAL(open)(path, flags, mode);
  if (g_trace >= 0 && fd >= 0) {
    Log("open " + std::to_string(fd) + (flags & O_CREAT ? " c " : " - ") + path);
    if (flags & O_TRUNC) Log("truncate " + std::to_string(fd) + " 0");
  }
  return fd;
}

int WRAP(close)(int fd) {
  int rc = REAL(close)(fd);
  if (g_trace >= 0 && rc == 0) Log("close " + std::to_string(fd));
  return rc;
}

ssize_t WRAP(pwrite)(int fd, const void* buf, size_t n, off_t off) {
  ssize_t w = REAL(pwrite)(fd, buf, n, off);
  if (g_trace >= 0 && w > 0)
    Log("pwrite " + std::to_string(fd) + " " + std::to_string(off) + " " +
        Hex(buf, static_cast<size_t>(w)));
  return w;
}

ssize_t WRAP(write)(int fd, const void* buf, size_t n) {
  ssize_t w = REAL(write)(fd, buf, n);
  if (g_trace >= 0 && w > 0 && fd == STDOUT_FILENO) Log("out " + Hex(buf, static_cast<size_t>(w)));
  return w;
}

int WRAP(fsync)(int fd) {
  int rc = REAL(fsync)(fd);
#ifdef __APPLE__
  if (g_trace >= 0 && rc == 0 && IsDir(fd)) Log("sync " + std::to_string(fd));
#else
  if (g_trace >= 0 && rc == 0) Log("sync " + std::to_string(fd));
#endif
  return rc;
}

#ifdef __APPLE__
int WRAP(fcntl)(int fd, int cmd, ...) {
  va_list ap;
  va_start(ap, cmd);
  void* arg = va_arg(ap, void*);
  va_end(ap);
  int rc = REAL(fcntl)(fd, cmd, arg);
  if (g_trace >= 0 && rc != -1 && cmd == F_FULLFSYNC) Log("sync " + std::to_string(fd));
  return rc;
}
#else
int WRAP(fdatasync)(int fd) {
  int rc = REAL(fdatasync)(fd);
  if (g_trace >= 0 && rc == 0) Log("sync " + std::to_string(fd));
  return rc;
}
#endif

int WRAP(ftruncate)(int fd, off_t len) {
  int rc = REAL(ftruncate)(fd, len);
  if (g_trace >= 0 && rc == 0) Log("truncate " + std::to_string(fd) + " " + std::to_string(len));
  return rc;
}

int WRAP(rename)(const char* from, const char* to) {
  int rc = REAL(rename)(from, to);
  if (g_trace >= 0 && rc == 0) Log(std::string("rename ") + from + " " + to);
  return rc;
}

int WRAP(unlink)(const char* path) {
  int rc = REAL(unlink)(path);
  if (g_trace >= 0 && rc == 0) Log(std::string("unlink ") + path);
  return rc;
}

int WRAP(mkdir)(const char* path, mode_t mode) {
  int rc = REAL(mkdir)(path, mode);
  if (g_trace >= 0 && rc == 0) Log(std::string("mkdir ") + path);
  return rc;
}

HOOK(open);
HOOK(close);
HOOK(pwrite);
HOOK(write);
HOOK(fsync);
HOOK(ftruncate);
HOOK(rename);
HOOK(unlink);
HOOK(mkdir);
#ifdef __APPLE__
HOOK(fcntl);
#endif

}  // extern "C"
