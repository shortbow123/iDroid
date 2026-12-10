// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's network interfaces, as XNU's routing sysctl and interface ioctls describe
// them: lo0, and en0 with the addresses the Android device currently sends from. iOS code
// asks for them on its own account (getifaddrs: an app looking for "en0" to tell whether
// there is a network; getaddrinfo's AI_ADDRCONFIG, which only asks for the address families
// an interface other than the loopback has), apart from Network.framework's path (NECP,
// bsd_net.cpp).
//
// Message and structure layouts: XNU's net/route.h (if_msghdr, ifa_msghdr, if_msghdr2),
// net/if_var.h (if_data, if_data64), net/if_dl.h (sockaddr_dl) and net/if.h (ifreq, ifconf,
// ifmediareq), as the Darwin 27.2 guest's getifaddrs reads them.
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "darwin.h"
#include "ifnet.h"
#include "log.h"
#include "vm.h"

namespace idroid::trap {
namespace {
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }

// Darwin's interface flags (net/if.h) and types (net/if_types.h).
constexpr uint32_t kUp = 0x1, kBroadcast = 0x2, kLoopback = 0x8, kRunning = 0x40, kSimplex = 0x800,
                   kMulticast = 0x8000;
constexpr uint8_t kTypeEther = 0x06, kTypeLoop = 0x18;
constexpr uint8_t kAfInet = 2, kAfLink = 18, kAfInet6 = 30;
// Routing messages (net/route.h).
constexpr uint8_t kRtmVersion = 5, kRtmNewAddr = 0x0c, kRtmIfInfo = 0x0e, kRtmIfInfo2 = 0x12;
constexpr int kRtaNetmask = 0x04, kRtaIfp = 0x10, kRtaIfa = 0x20, kRtaBrd = 0x80;

struct Addr {
  bool v6;
  uint8_t addr[16], mask[16];
  uint8_t brd[4];  // IPv4: the broadcast address (lo0: the address itself, as its destination)
};

struct Interface {
  const char* name;
  uint16_t index;
  uint8_t type, addrlen, hdrlen;
  uint32_t flags, mtu;
  uint8_t mac[6];
  Addr addrs[4];
  int naddrs;
};

void prefix_mask(uint8_t* mask, size_t size, unsigned bits) {
  memset(mask, 0, size);
  for (unsigned i = 0; i < bits && i < size * 8; ++i) mask[i / 8] |= 0x80 >> (i % 8);
}

// The address the host sends from towards the Internet: a UDP connect picks the route and
// the source address without sending anything. False: no route for this family.
bool source_address(int family, uint8_t* out) {
  int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_storage ss{};
  socklen_t len;
  if (family == AF_INET) {
    auto* v4 = reinterpret_cast<sockaddr_in*>(&ss);
    v4->sin_family = AF_INET;
    v4->sin_port = htons(80);
    v4->sin_addr.s_addr = htonl(0xc0000201);  // 192.0.2.1 (TEST-NET-1)
    len = sizeof *v4;
  } else {
    auto* v6 = reinterpret_cast<sockaddr_in6*>(&ss);
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(80);
    inet_pton(AF_INET6, "2001:db8::1", &v6->sin6_addr);  // the documentation prefix
    len = sizeof *v6;
  }
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&ss), len) == 0 &&
            getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len) == 0;
  close(fd);
  if (!ok) return false;
  if (family == AF_INET) {
    const in_addr& a = reinterpret_cast<sockaddr_in*>(&ss)->sin_addr;
    if (!a.s_addr || (ntohl(a.s_addr) >> 24) == 127) return false;
    memcpy(out, &a, 4);
  } else {
    const in6_addr& a = reinterpret_cast<sockaddr_in6*>(&ss)->sin6_addr;
    if (IN6_IS_ADDR_UNSPECIFIED(&a) || IN6_IS_ADDR_LOOPBACK(&a) || IN6_IS_ADDR_LINKLOCAL(&a)) return false;
    memcpy(out, &a, 16);
  }
  return true;
}

// en0's addresses: the host's source addresses, with the netmask and the broadcast address
// of the host interface that has them (a /24 and a /64 where the host does not say).
void host_addresses(Interface* en0) {
  uint8_t v4[4], v6[16];
  bool has4 = source_address(AF_INET, v4), has6 = source_address(AF_INET6, v6);
  if (!has4 && !has6) return;
  Addr a4{}, a6{};
  if (has4) {
    memcpy(a4.addr, v4, 4);
    prefix_mask(a4.mask, 4, 24);
    for (int i = 0; i < 4; ++i) a4.brd[i] = v4[i] | static_cast<uint8_t>(~a4.mask[i]);
  }
  if (has6) {
    a6.v6 = true;
    memcpy(a6.addr, v6, 16);
    prefix_mask(a6.mask, 16, 64);
  }
  ifaddrs* list = nullptr;
  if (getifaddrs(&list) == 0) {
    for (ifaddrs* i = list; i; i = i->ifa_next) {
      if (!i->ifa_addr || !i->ifa_netmask) continue;
      if (has4 && i->ifa_addr->sa_family == AF_INET &&
          !memcmp(&reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, v4, 4)) {
        memcpy(a4.mask, &reinterpret_cast<sockaddr_in*>(i->ifa_netmask)->sin_addr, 4);
        for (int k = 0; k < 4; ++k) a4.brd[k] = v4[k] | static_cast<uint8_t>(~a4.mask[k]);
      } else if (has6 && i->ifa_addr->sa_family == AF_INET6 &&
                 !memcmp(&reinterpret_cast<sockaddr_in6*>(i->ifa_addr)->sin6_addr, v6, 16)) {
        memcpy(a6.mask, &reinterpret_cast<sockaddr_in6*>(i->ifa_netmask)->sin6_addr, 16);
      }
    }
    freeifaddrs(list);
  }
  if (has4) en0->addrs[en0->naddrs++] = a4;
  if (has6) en0->addrs[en0->naddrs++] = a6;
}

constexpr int kInterfaces = 2;

void interfaces(Interface* out) {
  Interface lo{};
  lo.name = "lo0";
  lo.index = 1;
  lo.type = kTypeLoop;
  lo.flags = kUp | kLoopback | kRunning | kMulticast;
  lo.mtu = 16384;
  Addr l4{};
  l4.addr[0] = 127, l4.addr[3] = 1;
  prefix_mask(l4.mask, 4, 8);
  memcpy(l4.brd, l4.addr, 4);
  Addr l6{};
  l6.v6 = true;
  l6.addr[15] = 1;
  prefix_mask(l6.mask, 16, 128);
  lo.addrs[lo.naddrs++] = l4;
  lo.addrs[lo.naddrs++] = l6;
  out[0] = lo;

  // The link address is what iOS gives every app for any interface's since iOS 7.
  Interface en{};
  en.name = "en0";
  en.index = kEn0Index;
  en.type = kTypeEther;
  en.addrlen = 6;
  en.hdrlen = 14;
  en.flags = kUp | kBroadcast | kRunning | kSimplex | kMulticast;
  en.mtu = 1500;
  en.mac[0] = 0x02;
  host_addresses(&en);
  out[1] = en;
}

void put16(uint8_t* p, uint16_t v) { memcpy(p, &v, 2); }
void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

// Darwin socket addresses (each a multiple of four bytes long, as the messages need).
size_t put_in(uint8_t* p, const uint8_t* addr) {
  memset(p, 0, 16);
  p[0] = 16, p[1] = kAfInet;
  memcpy(p + 4, addr, 4);
  return 16;
}

size_t put_in6(uint8_t* p, const uint8_t* addr) {
  memset(p, 0, 28);
  p[0] = 28, p[1] = kAfInet6;
  memcpy(p + 8, addr, 16);
  return 28;
}

// sockaddr_dl: len, family, index, type, the name's length, the address's, the selector's,
// then the name and the address.
size_t put_dl(uint8_t* p, const Interface& i) {
  memset(p, 0, 20);
  size_t nlen = strlen(i.name);
  p[0] = 20, p[1] = kAfLink;
  put16(p + 2, i.index);
  p[4] = i.type;
  p[5] = static_cast<uint8_t>(nlen);
  p[6] = i.addrlen;
  memcpy(p + 8, i.name, nlen);
  memcpy(p + 8 + nlen, i.mac, i.addrlen);
  return 20;
}

size_t put_addr(uint8_t* p, const Addr& a, const uint8_t* bytes) { return a.v6 ? put_in6(p, bytes) : put_in(p, bytes); }

// The leading bytes of if_data and if_data64 alike: type, typelen, physical, addrlen,
// hdrlen, recvquota, xmitquota, unused; then the MTU. The counters stay zero.
void put_if_data(uint8_t* p, const Interface& i) {
  p[0] = i.type;
  p[3] = i.addrlen;
  p[4] = i.hdrlen;
  put32(p + 8, i.mtu);
}

// One interface's messages: RTM_IFINFO (if_msghdr, 112 bytes) or RTM_IFINFO2 (if_msghdr2,
// 160 bytes) with its link address, then an RTM_NEWADDR (ifa_msghdr, 20 bytes) per address
// with the netmask, the address and, for IPv4, the broadcast address.
size_t put_interface(uint8_t* p, const Interface& i, bool v2, int family) {
  size_t header = v2 ? 160 : 112;
  memset(p, 0, header);
  size_t n = header + put_dl(p + header, i);
  put16(p, static_cast<uint16_t>(n));
  p[2] = kRtmVersion;
  p[3] = v2 ? kRtmIfInfo2 : kRtmIfInfo;
  put32(p + 4, kRtaIfp);
  put32(p + 8, i.flags);
  put16(p + 12, i.index);
  put_if_data(p + (v2 ? 32 : 16), i);
  for (int k = 0; k < i.naddrs; ++k) {
    const Addr& a = i.addrs[k];
    if (family && family != (a.v6 ? kAfInet6 : kAfInet)) continue;
    uint8_t* m = p + n;
    memset(m, 0, 20);
    size_t len = 20;
    len += put_addr(m + len, a, a.mask);
    len += put_addr(m + len, a, a.addr);
    if (!a.v6) len += put_in(m + len, a.brd);
    put16(m, static_cast<uint16_t>(len));
    m[2] = kRtmVersion;
    m[3] = kRtmNewAddr;
    put32(m + 4, kRtaNetmask | kRtaIfa | (a.v6 ? 0 : kRtaBrd));
    put32(m + 8, 1);  // RTF_UP
    put16(m + 12, i.index);
    n += len;
  }
  return n;
}

// The largest of one interface: the header, its link address, four IPv6 addresses.
constexpr size_t kInterfaceMax = 160 + 20 + 4 * (20 + 28 + 28);

// sysctl's way with a buffer: the size alone without one, ENOMEM with what fits in one too
// small.
Sys sysctl_out(const uint8_t* data, size_t size, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return Sys::ok();
  if (!vm::range_in_guest(oldlenp, 8)) return Sys::fail(d::EFAULT_);
  uint64_t cap = *gp<uint64_t>(oldlenp);
  if (!oldp) {
    *gp<uint64_t>(oldlenp) = size;
    return Sys::ok();
  }
  uint64_t n = std::min<uint64_t>(cap, size);
  if (n && !vm::range_in_guest(oldp, n)) return Sys::fail(d::EFAULT_);
  memcpy(gp<void>(oldp), data, n);
  *gp<uint64_t>(oldlenp) = n;
  return cap < size ? Sys::fail(d::ENOMEM_) : Sys::ok();
}

const Interface* by_name(const Interface* list, const char* name) {
  for (int i = 0; i < kInterfaces; ++i)
    if (!strncmp(list[i].name, name, 16)) return &list[i];
  return nullptr;
}

}  // namespace

Sys route_sysctl(const int* name, unsigned n, uint64_t oldp, uint64_t oldlenp) {
  if (n != 6) return Sys::fail(d::EINVAL_);
  int family = name[3], op = name[4], arg = name[5];
  switch (op) {
    case 3: case 6: {  // NET_RT_IFLIST, NET_RT_IFLIST2
      Interface list[kInterfaces];
      interfaces(list);
      uint8_t buf[kInterfaces * kInterfaceMax];
      size_t size = 0;
      for (const Interface& i : list)
        if (!arg || arg == i.index) size += put_interface(buf + size, i, op == 6, family);
      return sysctl_out(buf, size, oldp, oldlenp);
    }
    case 1: case 2: case 7:  // NET_RT_DUMP, NET_RT_FLAGS, NET_RT_DUMP2: the host's routes are not the guest's to read
      return sysctl_out(nullptr, 0, oldp, oldlenp);
    default:
      ILOG(kMissing, "sysctl net.route operation %d", op);
      return Sys::fail(d::EINVAL_);
  }
}

bool if_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out) {
  switch (cmd) {
    case 0xc0206911u: case 0xc0206933u: case 0xc0206917u: case 0xc0206921u: case 0xc0206922u:
    case 0xc0206923u: case 0xc0206925u: case 0xc02069adu: case 0xc00c6924u: case 0xc02c6938u:
    case 0xc0306938u:
      break;
    default: return false;
  }
  struct stat st;
  if (fstat(fd, &st) != 0) { *out = Sys::fail(d::EBADF_); return true; }
  if (!S_ISSOCK(st.st_mode)) { *out = Sys::fail(d::ENOTTY_); return true; }
  size_t size = (cmd >> 16) & 0x1fff;
  if (!vm::range_in_guest(arg, size)) { *out = Sys::fail(d::EFAULT_); return true; }
  Interface list[kInterfaces];
  interfaces(list);
  auto* req = gp<uint8_t>(arg);
  if (cmd == 0xc00c6924u) {
    // SIOCGIFCONF (struct ifconf: the buffer's length, then its address): an ifreq per
    // address of every interface, the name and a socket address of its own length.
    int32_t cap;
    uint64_t buf;
    memcpy(&cap, req, 4);
    memcpy(&buf, req + 4, 8);
    if (cap < 0 || (cap && !vm::range_in_guest(buf, static_cast<uint32_t>(cap)))) { *out = Sys::fail(d::EFAULT_); return true; }
    int32_t used = 0;
    auto entry = [&](const Interface& i, const uint8_t* sa, size_t sa_len) {
      size_t len = 16 + std::max<size_t>(sa_len, 16);
      if (used + static_cast<int32_t>(len) > cap) return;
      uint8_t* e = gp<uint8_t>(buf) + used;
      memset(e, 0, len);
      strncpy(reinterpret_cast<char*>(e), i.name, 15);
      memcpy(e + 16, sa, sa_len);
      used += static_cast<int32_t>(len);
    };
    for (const Interface& i : list) {
      uint8_t sa[28];
      entry(i, sa, put_dl(sa, i));
      for (int k = 0; k < i.naddrs; ++k) entry(i, sa, put_addr(sa, i.addrs[k], i.addrs[k].addr));
    }
    memcpy(req, &used, 4);
    *out = Sys::ok();
    return true;
  }
  char name[17] = {};
  memcpy(name, req, 16);
  const Interface* i = by_name(list, name);
  if (!i) { *out = Sys::fail(d::err(ENXIO)); return true; }
  uint8_t* value = req + 16;
  const Addr* v4 = nullptr;
  for (int k = 0; k < i->naddrs && !v4; ++k)
    if (!i->addrs[k].v6) v4 = &i->addrs[k];
  *out = Sys::ok();
  switch (cmd) {
    case 0xc0206911u: put16(value, static_cast<uint16_t>(i->flags)); break;  // SIOCGIFFLAGS
    case 0xc0206933u: put32(value, i->mtu); break;                            // SIOCGIFMTU
    case 0xc0206917u: put32(value, 0); break;                                 // SIOCGIFMETRIC
    case 0xc02069adu:  // SIOCGIFFUNCTIONALTYPE: IFRTYPE_FUNCTIONAL_LOOPBACK, _WIFI_INFRA (as the NECP path says)
      put32(value, i->type == kTypeLoop ? 1 : 3);
      break;
    case 0xc0206921u: case 0xc0206922u: case 0xc0206923u: case 0xc0206925u:  // SIOCGIFADDR, DSTADDR, BRDADDR, NETMASK
      if (!v4) *out = Sys::fail(d::err(EADDRNOTAVAIL));
      else put_in(value, cmd == 0xc0206921u ? v4->addr : cmd == 0xc0206925u ? v4->mask : v4->brd);
      break;
    default:  // SIOCGIFMEDIA (struct ifmediareq): current, mask, status, active, count
      if (i->type == kTypeLoop) { *out = Sys::fail(d::EOPNOTSUPP_); break; }
      put32(value, 0x20);       // IFM_ETHER | IFM_AUTO
      put32(value + 4, 0);
      put32(value + 8, 0x3);    // IFM_AVALID | IFM_ACTIVE
      put32(value + 12, 0x20);
      put32(value + 16, 0);     // no media list
      break;
  }
  return true;
}

}  // namespace idroid::trap
