// The dynamic linker routes libpq's send() and recv() calls through these wrappers.
// Forward the calls to the kernel unchanged and count the bytes actually transferred
// in each direction. That includes the PostgreSQL protocol but excludes kernel framing.
// These connections use local Unix sockets without TLS.
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <atomic>
#include "executor/pg_source.hpp"

namespace {
constexpr int kMaxFd = 4096;  // net_bytes rejects descriptors at or above this limit
std::atomic<int64_t> sent[kMaxFd], received[kMaxFd];
}  // namespace

extern "C" ssize_t send(int fd, const void* buf, size_t n, int flags) {
  const ssize_t r = syscall(SYS_sendto, fd, buf, n, flags, nullptr, 0);
  if (r > 0 && fd < kMaxFd) sent[fd] += r;
  return r;
}
extern "C" ssize_t recv(int fd, void* buf, size_t n, int flags) {
  const ssize_t r = syscall(SYS_recvfrom, fd, buf, n, flags, nullptr, nullptr);
  if (r > 0 && fd < kMaxFd) received[fd] += r;
  return r;
}

namespace fedsql {
NetBytes net_bytes(int fd) {
  if (fd < 0 || fd >= kMaxFd) throw Error("descriptor out of metered range");
  return {sent[fd], received[fd]};
}
}  // namespace fedsql
