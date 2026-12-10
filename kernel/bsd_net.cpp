// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet and local (Unix-domain) sockets, and Network.framework's network path
// queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "darwin.h"
#include "gen/trap_names.inc"
#include "ifnet.h"
#include "kevent.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = kEn0Index;
constexpr int kIpOutIf = 0x25e0;
// The most of a socket address that is written to the guest (XNU's SOCK_MAXADDRLEN).
constexpr uint32_t kNameMax = 255;

constexpr int kInertBits = 1024;  // descriptors these sets take

// Local datagram sockets made by socket(). XNU never makes their sender wait: a datagram
// for a socket whose buffer is full fails with ENOBUFS, where Linux would block (a client of
// a socket that launchd holds and nothing reads yet would hang).
std::atomic<uint64_t> g_local_dgram[kInertBits / 64];

void set_local_dgram(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_local_dgram[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_local_dgram[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

bool is_local_dgram(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_local_dgram[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

// Tracks inert PF_SYSTEM control socketpairs so blocking sends cannot hang if their
// unread peer buffer fills.
std::atomic<uint64_t> g_inert_ctl[kInertBits / 64];

void set_inert_ctl(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_inert_ctl[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_inert_ctl[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
  if (!v) set_local_dgram(fd, false);  // (a descriptor that is new, or closed)
}

bool is_inert_ctl(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_inert_ctl[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

// sendto's and sendmsg's result on such a socket.
Sys sent(int fd, ssize_t r) {
  if (r < 0 && errno == EAGAIN && is_local_dgram(fd)) return Sys::fail(d::err(ENOBUFS));
  return host(r);
}

bool fill_random(uint8_t* dst, size_t n) {
  uint8_t tmp[16];
  if (n > sizeof tmp) return false;
  size_t got = 0;
  while (got < n) {
    ssize_t r = getrandom(tmp + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  memcpy(dst, tmp, n);
  return true;
}

// Local sockets (AF_UNIX). The name is a guest path, and the host's socket has that path's
// host path. Darwin's sockaddr_un is a length byte, the family byte (1) and the path, which
// need not end in a NUL; Linux's is a 16-bit family and a path of at most 108 bytes.
constexpr uint8_t kAfUnix = 1;
constexpr size_t kUnixPathMax = 252;  // XNU takes a path up to the limit of a socket address

// Where the host path is too long for Linux (the root's own path comes before the guest's,
// and an app's container alone is some 90 bytes), the socket is bound or connected through
// its directory's descriptor, /proc/self/fd/N/name. The host's socket then has that for a
// name, and otherwise the path as it resolved (/tmp/x is /private/var/tmp/x), so what the
// guest gave is kept here for getsockname and getpeername: by the process that made the
// socket and those forked from it. A socket that arrives otherwise (in a message, across an
// exec) has the resolved path for a name there, or none.
struct UnixName {
  std::atomic<int> key;  // 0: free; else 1 + 2 * fd + (its peer's name ? 1 : 0)
  char path[kUnixPathMax + 1];
};
UnixName g_unix_names[64];
std::atomic<int> g_unix_names_used;

int unix_name_key(int fd, bool peer) { return 1 + 2 * fd + (peer ? 1 : 0); }

void forget_unix_names(int fd) {
  if (!g_unix_names_used.load(std::memory_order_relaxed)) return;
  for (UnixName& u : g_unix_names) {
    int key = u.key.load(std::memory_order_relaxed);
    if (key > 0 && (key - 1) / 2 == fd && u.key.compare_exchange_strong(key, 0))
      g_unix_names_used.fetch_sub(1, std::memory_order_relaxed);
  }
}

void keep_unix_name(int fd, bool peer, const char* guest) {
  if (fd < 0) return;
  for (UnixName& u : g_unix_names) {
    int free_key = 0;
    if (!u.key.compare_exchange_strong(free_key, -1)) continue;
    snprintf(u.path, sizeof u.path, "%s", guest);
    u.key.store(unix_name_key(fd, peer));
    g_unix_names_used.fetch_add(1, std::memory_order_relaxed);
    return;
  }
}

bool unix_name(int fd, bool peer, char* out, size_t cap) {
  if (fd < 0 || !g_unix_names_used.load(std::memory_order_relaxed)) return false;
  for (UnixName& u : g_unix_names) {
    if (u.key.load() != unix_name_key(fd, peer)) continue;
    snprintf(out, cap, "%s", u.path);
    return true;
  }
  return false;
}

// A socket address read from the guest or to be written to it, in the host's layout. IPv4
// and IPv6 have the same layout on both after Darwin's length and family bytes.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;
  // A local socket's: the path as the guest gave it, and whether the host's goes through
  // the directory's descriptor, which is open until the address goes.
  char guest_path[kUnixPathMax + 1] = {};
  bool via_dir = false;
  int dirfd = -1;

  Address() = default;
  Address(const Address&) = delete;
  Address& operator=(const Address&) = delete;
  ~Address() { if (dirfd >= 0) close(dirfd); }

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    if (src[1] == kAfUnix) return read_unix(src, size);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  int read_unix(const uint8_t* src, uint32_t size) {
    size_t n = 0, cap = std::min<size_t>(size - 2, kUnixPathMax);
    while (n < cap && src[2 + n]) ++n;
    if (!n) return size > 2 ? d::ENOENT_ : d::EINVAL_;
    memcpy(guest_path, src + 2, n);
    guest_path[n] = 0;
    char host[path::kMax];
    if (int e = path::resolve(guest_path, true, host)) return e;
    auto* un = reinterpret_cast<sockaddr_un*>(&storage);
    un->sun_family = AF_UNIX;
    size_t host_len = strlen(host);
    if (host_len >= sizeof un->sun_path) {
      char* slash = strrchr(host, '/');
      if (!slash || !slash[1]) return d::ENAMETOOLONG_;
      *slash = 0;
      dirfd = open(slash == host ? "/" : host, O_PATH | O_DIRECTORY | O_CLOEXEC);
      if (dirfd < 0) return d::err(errno);
      int w = snprintf(un->sun_path, sizeof un->sun_path, "/proc/self/fd/%d/%s", dirfd, slash + 1);
      if (w < 0 || static_cast<size_t>(w) >= sizeof un->sun_path) return d::ENAMETOOLONG_;
      host_len = static_cast<size_t>(w);
      via_dir = true;
    } else {
      memcpy(un->sun_path, host, host_len + 1);
    }
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + host_len + 1);
    return 0;
  }

  // `fd`: the socket whose own name (or whose peer's) this is, where one is kept for it.
  void write(void* dst, uint32_t* size, int fd = -1, bool peer = false) {
    if (storage.ss_family == AF_UNIX) {
      write_unix(dst, size, fd, peer);
      return;
    }
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(*size, len));
    *size = len;
  }

  // The guest path of the host's: the one kept, or the host path without the root. A socket
  // without a name has XNU's name for one, a bare 16-byte address.
  void write_unix(void* dst, uint32_t* size, int fd, bool peer) {
    const auto* un = reinterpret_cast<const sockaddr_un*>(&storage);
    size_t off = offsetof(sockaddr_un, sun_path);
    size_t host_len = len > off ? strnlen(un->sun_path, std::min<size_t>(len - off, sizeof un->sun_path)) : 0;
    char guest[kUnixPathMax + 1] = {};
    size_t root_len = path::root_len();
    if (host_len && !unix_name(fd, peer, guest, sizeof guest) && host_len > root_len &&
        host_len - root_len <= kUnixPathMax && !strncmp(un->sun_path, path::root(), root_len) &&
        un->sun_path[root_len] == '/')
      memcpy(guest, un->sun_path + root_len, host_len - root_len);
    uint8_t out[2 + kUnixPathMax + 1] = {};
    size_t guest_len = strlen(guest);
    uint32_t total = guest_len ? static_cast<uint32_t>(2 + guest_len + 1) : 16;
    out[0] = static_cast<uint8_t>(total);
    out[1] = kAfUnix;
    memcpy(out + 2, guest, guest_len);
    memcpy(dst, out, std::min(*size, total));
    *size = total;
  }
};

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Control messages. Darwin's cmsghdr is three 32-bit words (length, level, type) and its
// data is aligned to four bytes; Linux's length is 64-bit and its data aligned to eight.
// The one kind that crosses is SCM_RIGHTS, descriptors sent over a local socket (the
// guest's descriptors are the host's).
struct DarwinCmsg { uint32_t len; int32_t level, type; };
constexpr int32_t kSolSocket = 0xffff, kScmRights = 1;
constexpr uint32_t kMaxRights = 64;
using HostControl = char[CMSG_SPACE(sizeof(int) * kMaxRights)];

// The guest's control messages for sendmsg, as the host's. 0 or a Darwin errno.
int control_to_host(const uint8_t* src, uint32_t size, msghdr* msg, char* buf) {
  int fds[kMaxRights];
  uint32_t n = 0;
  for (uint32_t off = 0; size - off >= sizeof(DarwinCmsg);) {
    DarwinCmsg c;
    memcpy(&c, src + off, sizeof c);
    if (c.len < sizeof c || c.len > size - off) return d::EINVAL_;
    if (c.level != kSolSocket || c.type != kScmRights) return d::ENOTSUP_;
    uint32_t count = (c.len - sizeof c) / sizeof(int);
    if (count > kMaxRights - n) return d::EINVAL_;
    memcpy(fds + n, src + off + sizeof c, count * sizeof(int));
    n += count;
    uint32_t step = (c.len + 3) & ~3u;
    if (step > size - off) break;
    off += step;
  }
  if (!n) return 0;
  memset(buf, 0, CMSG_SPACE(n * sizeof(int)));
  auto* cm = reinterpret_cast<cmsghdr*>(buf);
  cm->cmsg_len = CMSG_LEN(n * sizeof(int));
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  memcpy(CMSG_DATA(cm), fds, n * sizeof(int));
  msg->msg_control = buf;
  msg->msg_controllen = CMSG_SPACE(n * sizeof(int));
  return 0;
}

// What recvmsg received, into the guest's buffer. Returns the bytes written.
uint32_t control_to_guest(msghdr* msg, uint8_t* dst, uint32_t cap) {
  uint32_t out = 0;
  for (cmsghdr* cm = CMSG_FIRSTHDR(msg); cm; cm = CMSG_NXTHDR(msg, cm)) {
    if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS || cm->cmsg_len < CMSG_LEN(0)) continue;
    uint32_t count = static_cast<uint32_t>((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
    int fds[kMaxRights];
    count = std::min(count, kMaxRights);
    memcpy(fds, CMSG_DATA(cm), count * sizeof(int));
    uint32_t fit = cap - out >= sizeof(DarwinCmsg) ? static_cast<uint32_t>((cap - out - sizeof(DarwinCmsg)) / sizeof(int)) : 0;
    for (uint32_t i = 0; i < count; ++i) {
      if (i < fit) set_inert_ctl(fds[i], false);
      else close(fds[i]);  // (the host was asked for no more than fit)
    }
    count = std::min(count, fit);
    if (!count) continue;
    DarwinCmsg c{static_cast<uint32_t>(sizeof c + count * sizeof(int)), kSolSocket, kScmRights};
    memcpy(dst + out, &c, sizeof c);
    memcpy(dst + out + sizeof c, fds, count * sizeof(int));
    out += c.len;
  }
  return out;
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  auto& h = *gp<Header>(addr);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  if (h.count > 0) {
    uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
    if (!vm::range_in_guest(iov_addr, static_cast<uint64_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    for (int32_t i = 0; i < h.count; ++i) {
      uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
      if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len))
        return Sys::fail(d::EFAULT_);
    }
  }
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, kNameMax))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  uint32_t control_len = h.control ? h.control_len : 0;
  if (control_len && !vm::range_in_guest(h.control, control_len)) return Sys::fail(d::EFAULT_);
  HostControl control;
  if (!receive) {
    if (control_len) {
      if (int e = control_to_host(gp<uint8_t>(h.control), control_len, &msg, control)) return Sys::fail(e);
    }
    int sflags = flags | MSG_NOSIGNAL | (is_inert_ctl(fd) || is_local_dgram(fd) ? MSG_DONTWAIT : 0);
    return sent(fd, sendmsg(fd, &msg, sflags));
  }
  // As many descriptors as the guest's buffer has room for: the host closes the rest
  // itself and says that it did (MSG_CTRUNC).
  size_t rights = control_len >= sizeof(DarwinCmsg)
                      ? std::min<size_t>((control_len - sizeof(DarwinCmsg)) / sizeof(int), kMaxRights) : 0;
  auto receive_message = [&] {
    msg.msg_control = rights ? control : nullptr;
    msg.msg_controllen = rights ? CMSG_LEN(rights * sizeof(int)) : 0;
    return recvmsg(fd, &msg, flags);
  };
  ssize_t r = receive_message();
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (h.iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(h.iov[i].iov_base), h.iov[i].iov_len))
        prepared = true;
    }
    if (prepared) r = receive_message();
  }
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  h.control_len = rights ? control_to_guest(&msg, gp<uint8_t>(h.control), control_len) : 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u) |
            ((msg.msg_flags & MSG_CTRUNC) ? 0x20u : 0u);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == kAfUnix) {
    if (type != SOCK_STREAM && type != SOCK_DGRAM) return Sys::fail(d::err(ESOCKTNOSUPPORT));
    if (protocol) return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(AF_UNIX, type, 0);
    if (fd >= 0) {
      set_inert_ctl(fd, false);
      set_local_dgram(fd, type == SOCK_DGRAM);
    }
    return host(fd);
  }
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    set_inert_ctl(pair[0], true);
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d", domain, type, protocol);
  return Sys::fail(d::EAFNOSUPPORT_);
}

// Whether a connection's peer is this device itself: 127.0.0.0/8, ::1, or the former mapped
// into IPv6.
bool loopback(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a6) || (IN6_IS_ADDR_V4MAPPED(&a6) && a6.s6_addr[12] == 127);
  }
  return true;  // not an Internet socket: nothing arrives from outside
}

// Listening sockets take connections from inside the device only. The firmware's launchd
// listens for lockdownd (62078) and remote pairing on every interface; on the Android device
// that would put them on its Wi-Fi. Bound to the loopback interface where the host allows it
// (unprivileged since Linux 5.7), so that nothing from outside is even queued; accept_socket
// turns away what arrives where it does not.
Sys listen_socket(int fd, int backlog) {
  int domain = 0;
  socklen_t len = sizeof domain;
  if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6) &&
      setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) != 0)
    ILOG(kMissing, "listen fd %d: not bound to the loopback interface (%s)", fd, strerror(errno));
  return host(listen(fd, backlog));
}

// (fd, sockaddr* peer, socklen_t* len)
Sys accept_socket(int fd, uint64_t dst, uint64_t len) {
  if (dst && (!vm::range_in_guest(len, 4) || !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kNameMax))))
    return Sys::fail(d::EFAULT_);
  Address peer;
  int conn = accept(fd, peer.ptr(), &peer.len);
  if (conn < 0) return Sys::fail(d::err(errno));
  // Through the loopback interface everything is the device's own, whatever address it used.
  char dev[16] = {};
  socklen_t dev_len = sizeof dev;
  bool local = !getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &dev_len) && !strcmp(dev, "lo");
  if (!local && !loopback(peer.storage)) {
    close(conn);
    return Sys::fail(d::err(ECONNABORTED));
  }
  set_inert_ctl(conn, false);
  // (A local connection's own name is its listener's.)
  if (char name[kUnixPathMax + 1]; unix_name(fd, false, name, sizeof name)) keep_unix_name(conn, false, name);
  // Darwin's new socket has the listener's O_NONBLOCK; Linux's starts without.
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
  if (dst) peer.write(gp<void>(dst), gp<uint32_t>(len));
  return Sys::ok(static_cast<uint64_t>(conn));
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) {
    kevent::socket_connecting(fd);
    if (dst.guest_path[0]) keep_unix_name(fd, true, dst.guest_path);
  }
  return result;
}

// What sooptcopyout does: as much of the value as the caller's buffer takes, and that length.
Sys option_out(const void* value, uint32_t size, uint64_t dst, uint32_t* len) {
  uint32_t n = std::min(*len, size);
  if (n && !vm::range_in_guest(dst, n)) return Sys::fail(d::EFAULT_);
  memcpy(gp<void>(dst), value, n);
  *len = n;
  return Sys::ok();
}

// A local socket's own options (level SOL_LOCAL, 0): who is at the other end. The host knows
// its process (SO_PEERCRED: the one that connected, or that listened), and the process table
// who that is in the guest.
Sys local_option(int fd, const uint64_t* a, bool get) {
  if (!get) return Sys::fail(d::EOPNOTSUPP_);
  if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<uint32_t>(a[4]);
  int opt = static_cast<int>(a[2]);
  if (opt < 1 || opt > 6) return Sys::fail(d::EOPNOTSUPP_);
  ucred peer{};
  socklen_t size = sizeof peer;
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) < 0) return Sys::fail(d::err(errno));
  int32_t pid = peer.pid > 0 ? proc::pid_of_host(peer.pid) : -1;
  proc::Cred cr{};
  if (pid < 0 || !proc::cred_of_pid(pid, &cr)) return Sys::fail(d::err(ENOTCONN));
  switch (opt) {
    case 1: {  // LOCAL_PEERCRED: struct xucred (version, uid, the number of groups, 16 groups)
      struct { uint32_t version, uid; int16_t ngroups; uint32_t groups[16]; } x{};
      static_assert(sizeof x == 76);
      x.uid = cr.euid;
      x.ngroups = 1;
      x.groups[0] = cr.egid;
      return option_out(&x, sizeof x, a[3], len);
    }
    case 2: case 3:  // LOCAL_PEERPID, LOCAL_PEEREPID
      return option_out(&pid, sizeof pid, a[3], len);
    case 4: case 5: {  // LOCAL_PEERUUID, LOCAL_PEEREUUID: its executable's, which is not kept
      uint8_t uuid[16] = {};
      return option_out(uuid, sizeof uuid, a[3], len);
    }
    default: {  // LOCAL_PEERTOKEN: an audit token, as a task's (mig.cpp, TASK_AUDIT_TOKEN)
      int32_t token[8] = {-1, static_cast<int32_t>(cr.euid), static_cast<int32_t>(cr.egid),
                          static_cast<int32_t>(cr.ruid), static_cast<int32_t>(cr.rgid), pid, pid, 1};
      if (*len != sizeof token) return Sys::fail(d::EINVAL_);
      return option_out(token, sizeof token, a[3], len);
    }
  }
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) < 0) {
    if (errno == EBADF) return Sys::fail(d::EBADF_);
    // Non-socket descriptors (e.g. eventfd for PF_SYSTEM): advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  if (domain != AF_INET && domain != AF_INET6) {
    // A local socket has its peer's identity, and the socket-level options that are the
    // host's as well: its type, its error, what is there to read, its buffers and timeouts.
    // Its other options, and all of an inert control socket's, are advisory.
    bool real = false;
    if (domain == AF_UNIX && !is_inert_ctl(fd)) {
      if (level == 0) return local_option(fd, a, get);
      real = level == 0xffff && (opt == 0x1001 || opt == 0x1002 || opt == 0x1005 || opt == 0x1006 ||
                                 (get && (opt == 0x1007 || opt == 0x1008 || opt == 0x1020 || opt == 0x1022)));
    }
    if (!real) {
      if (get && a[3] && a[4]) {
        if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
        uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
        if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
        if (n) memset(gp<void>(a[3]), 0, n);
      }
      return Sys::ok();
    }
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  bool nosigpipe = false;
  bool nread = false;
  bool is_timeval = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 0x1020:  // SO_NREAD: the bytes there are to read (of the next datagram)
        if (!get) return Sys::fail(d::ENOPROTOOPT_);
        nread = true;
        break;
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; is_timeval = true; break;
      case 0x1006: opt = SO_RCVTIMEO; is_timeval = true; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1022:
        if (!get) return Sys::ok();  // send uses MSG_NOSIGNAL
        nosigpipe = true;
        break;
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP && opt == 3) {
    opt = IP_TOS;
  } else if (level == IPPROTO_TCP && opt == 1) {
    opt = TCP_NODELAY;
  } else if (level == IPPROTO_IPV6 && opt == 27) {
    opt = IPV6_V6ONLY;
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  // Darwin arm64 struct timeval has 32-bit tv_usec + 4-byte padding; Linux uses 64-bit tv_usec.
  struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
  static_assert(sizeof(DarwinTimeval) == 16);
  if (is_timeval) {
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv;
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      timeval ltv{dtv.sec, dtv.usec};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{ltv.tv_sec, static_cast<int32_t>(ltv.tv_usec), 0};
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    *len = sizeof dtv;
    return Sys::ok();
  }
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  if (out_if || nosigpipe || nread || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    *len = sizeof value;
    if (nosigpipe) {
      value = 1;
    } else if (nread) {
      if (ioctl(fd, FIONREAD, &value) < 0) value = 0;
    } else if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), len));
}

// A UDP connect selects a route without sending any packets.
bool ipv4_route() {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = htonl(0xc0000201);
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
  close(fd);
  return ok;
}

Sys necp_action(const uint64_t* a) {
  if (fcntl(static_cast<int>(a[0]), F_GETFD) < 0) return Sys::fail(d::EBADF_);
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE
    struct Interface {
      char name[16];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    memcpy(&req_index, id, sizeof req_index);
    Interface iface{};
    if (req_index == kInterfaceIndex) iface = {"en0", kInterfaceIndex, 1, 3, 0, 0x1400, 1500};
    else if (req_index == 1) iface = {"lo0", 1, 1, 1, 0, 0, 16384};
    else return Sys::fail(d::ENOENT_);
    memset(buf, 0, size);
    memcpy(buf, &iface, sizeof iface);
    return Sys::ok();
  }
  if (a[3] != 16) return Sys::fail(d::EINVAL_);
  switch (a[1]) {
    case 1:  // ADD
      if (!fill_random(id, 16)) return Sys::fail(d::EIO_);
      id[9] &= ~1;
      return Sys::ok();
    case 2: case 18: return Sys::ok();
    case 4: case 16: case 26: {
      static constexpr uint8_t empty[16]{};
      if (!memcmp(id, empty, 16)) return Sys::fail(d::ENOENT_);
      // NECP results use packed TLVs with a one-byte type and a native 32-bit length.
      struct __attribute__((packed)) Field { uint8_t type; uint32_t length, value; };
      bool up = ipv4_route();
      Field result[] = {{7, 4, up ? 0x24u : 0u}, {2, 4, 1}, {5, 4, kInterfaceIndex}, {10, 4, 1500}};
      if (size < sizeof result) return Sys::fail(d::ERANGE_);
      memcpy(buf, result, sizeof result);
      return Sys::ok(sizeof result);
    }
    case 17:  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      if (!fill_random(buf + 16, 16)) return Sys::fail(d::EIO_);
      buf[25] |= 1;
      return Sys::ok();
    default: return Sys::fail(d::ENOTSUP_);
  }
}
}  // namespace

void net_fd_closed(int fd) {
  set_inert_ctl(fd, false);
  forget_unix_names(fd);
}

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ') return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  *len = 0;
  if (!cap) return Sys::ok();
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0 &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    static_assert(sizeof(Result) == 40);
    while (*len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET && !result.canon_len) {
      memcpy(gp<uint8_t>(a[2]) + *len, &result.addr.sin_addr, 4);
      *len += 4;
    }
  }
  close(fd);
  return Sys::ok();
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) {
        set_inert_ctl(pair[0], false);
        set_inert_ctl(pair[1], false);
        memcpy(gp<void>(a[3]), pair, sizeof pair);
      }
      return true;
    }
    case B_connectx: {
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[6] && !vm::range_in_guest(a[6], sizeof(size_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if ((ep.srcif && ep.srcif != kInterfaceIndex) || a[5]) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating.
      if (!e && dst.storage.ss_family == AF_INET &&
          reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443) &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len);
        if (!e && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      if (!out->err || out->err == d::EINPROGRESS_) {
        if (a[6]) *gp<size_t>(a[6]) = 0;
        if (a[7]) *gp<uint32_t>(a[7]) = 1;
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2]);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else if (n != B_bind) *out = connect_socket(fd, addr);
      else {
        *out = host(bind(fd, addr.ptr(), addr.len));
        if (!out->err && addr.guest_path[0]) keep_unix_name(fd, false, addr.guest_path);
      }
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kNameMax)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len), recv ? -1 : fd, n == B_getpeername);
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (is_inert_ctl(fd) || is_local_dgram(fd) ? MSG_DONTWAIT : 0);
      *out = e ? Sys::fail(e) : sent(fd, sendto(fd, gp<void>(a[1]), a[2], sflags,
                                                a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0));
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
      *out = socket_message(fd, a[1], message_flags(a[2]), n == B_recvmsg || n == B_recvmsg_nocancel);
      return true;
    case B_listen: *out = listen_socket(fd, static_cast<int>(a[1])); return true;
    case B_accept: case B_accept_nocancel: *out = accept_socket(fd, a[1], a[2]); return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
