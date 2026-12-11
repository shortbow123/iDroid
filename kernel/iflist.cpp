// SPDX-License-Identifier: GPL-3.0-or-later

// NET_RT_IFLIST's records (iflist.h). XNU's sysctl_iflist writes, for each interface, an
// RTM_IFINFO (if_msghdr, then the interface's link address as the one sockaddr, RTA_IFP), and
// after it an RTM_NEWADDR (ifa_msghdr, then its sockaddrs) for each address. getifaddrs()
// walks the records by their length, skips any whose version is not RTM_VERSION, and takes
// an interface's name from the link address's sdl_data.
//
// The guest's sockets are the host's, so one interface, en0, stands for the host's network.
// Its list is the link record alone, and that is deliberate. With an RTM_NEWADDR after it,
// measured on a device, the system did not come up: launchd calls reboot(2), and when that
// fails, asserts; answered EBUSY, launchd went on and SpringBoard trapped. Of the four shapes
// that were tried, the layouts explain two as records no reader can take:
//   - the address record's ifam_index 0: getifaddrs() aborts the process that calls it when an
//     RTM_NEWADDR's index is not that of the RTM_IFINFO before it, so every program that lists
//     the interfaces crashed;
//   - the address before its netmask: the sockaddrs of a route message come in the order of
//     their RTA_ bits - RTA_NETMASK (0x4), then RTA_IFA (0x20), then RTA_BRD (0x80) - and are
//     read in that order, so the address is read as the netmask and the netmask as the
//     address.
// A daemon that crashes on its interface list, and launchd rebooting for it, fits what was
// seen better than a policy of launchd's. But the other two shapes - the address alone, and
// netmask then address with en0's index - are well formed by those rules (ifa_msghdr is 20
// bytes, each sockaddr is padded to 4, ifam_msglen covers them), and why they stopped the boot
// was not found. So no address is listed until a record is shown on a device to boot; one
// must then be the host's own address, read when asked, not a fixed one. Until then a reader
// that needs en0's address to source its traffic (mDNSResponder) does not find one here.
#include "iflist.h"

#include <cstring>

namespace idroid::iflist {
namespace {

constexpr uint8_t kAfLink = 18;
constexpr uint8_t kIftEther = 6;
// IFF_UP | IFF_RUNNING | IFF_MULTICAST: the flags measured to boot. XNU puts if_flags in
// ifm_flags cut to 16 bits.
constexpr uint32_t kEn0Flags = 0x1 | 0x40 | 0x8000;
constexpr uint32_t kMtu = 1500;  // as NECP gives en0's

void put16(uint8_t* p, uint16_t v) { memcpy(p, &v, sizeof v); }
void put32(uint8_t* p, uint32_t v) { memcpy(p, &v, sizeof v); }

// en0's RTM_IFINFO and its link address.
void en0_link(uint8_t* p) {
  memset(p, 0, kIfMsghdr + kSockaddrDl);
  put16(p + 0, static_cast<uint16_t>(kIfMsghdr + kSockaddrDl));  // ifm_msglen
  p[2] = kRtmVersion;
  p[3] = kRtmIfinfo;
  put32(p + 4, kRtaIfp);                       // ifm_addrs: the link address alone
  put32(p + 8, kEn0Flags);                     // ifm_flags
  put16(p + 12, kEn0Index);                    // ifm_index
  // ifm_data (if_data) at 16: ifi_type, ifi_typelen, ifi_physical, ifi_addrlen, ifi_hdrlen, ...,
  // then ifi_mtu at 8. The counters stay 0.
  uint8_t* data = p + 16;
  data[0] = kIftEther;
  data[3] = 6;                                 // ifi_addrlen: an Ethernet address
  data[4] = 14;                                // ifi_hdrlen: an Ethernet header
  put32(data + 8, kMtu);
  // sockaddr_dl: len, family, index, type, nlen, alen, slen, then the name and the address.
  uint8_t* dl = p + kIfMsghdr;
  dl[0] = static_cast<uint8_t>(kSockaddrDl);
  dl[1] = kAfLink;
  put16(dl + 2, kEn0Index);
  dl[4] = kIftEther;
  dl[5] = 3;                                   // sdl_nlen
  dl[6] = 6;                                   // sdl_alen
  memcpy(dl + 8, "en0", 3);
  // A locally administered address: Android does not give an app the device's own.
  static constexpr uint8_t kMac[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
  memcpy(dl + 8 + 3, kMac, sizeof kMac);
}

}  // namespace

size_t encode(uint8_t* out, size_t cap, uint32_t only) {
  if (only && only != kEn0Index) return 0;
  constexpr size_t kLen = kIfMsghdr + kSockaddrDl;
  if (out && cap >= kLen) en0_link(out);
  return kLen;
}

}  // namespace idroid::iflist
