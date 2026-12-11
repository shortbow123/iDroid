// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the interface list (kernel/iflist.cpp): the records NET_RT_IFLIST gives
// getifaddrs(), checked against the layouts of Darwin's route messages (XNU bsd/net/if.h,
// bsd/net/if_var.h, bsd/net/if_dl.h, 64-bit userland) and read back the way a reader of the
// list walks it.
//   scripts/test-host.sh
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/iflist.h"

namespace {

namespace il = idroid::iflist;

// Darwin's structures, for their sizes and offsets.
struct Timeval32 { int32_t tv_sec, tv_usec; };
struct IfData {
  uint8_t ifi_type, ifi_typelen, ifi_physical, ifi_addrlen, ifi_hdrlen, ifi_recvquota,
      ifi_xmitquota, ifi_unused1;
  uint32_t ifi_mtu, ifi_metric, ifi_baudrate;
  uint32_t ifi_ipackets, ifi_ierrors, ifi_opackets, ifi_oerrors, ifi_collisions, ifi_ibytes,
      ifi_obytes, ifi_imcasts, ifi_omcasts, ifi_iqdrops, ifi_noproto, ifi_recvtiming,
      ifi_xmittiming;
  Timeval32 ifi_lastchange;
  uint32_t ifi_unused2, ifi_hwassist, ifi_reserved1, ifi_reserved2;
};
struct IfMsghdr {
  uint16_t ifm_msglen;
  uint8_t ifm_version, ifm_type;
  int32_t ifm_addrs, ifm_flags;
  uint16_t ifm_index;
  IfData ifm_data;
};
struct IfaMsghdr {
  uint16_t ifam_msglen;
  uint8_t ifam_version, ifam_type;
  int32_t ifam_addrs, ifam_flags;
  uint16_t ifam_index;
  int32_t ifam_metric;
};
struct SockaddrDl {
  uint8_t sdl_len, sdl_family;
  uint16_t sdl_index;
  uint8_t sdl_type, sdl_nlen, sdl_alen, sdl_slen;
  char sdl_data[12];
};
static_assert(sizeof(IfData) == 96);
static_assert(sizeof(IfMsghdr) == il::kIfMsghdr && offsetof(IfMsghdr, ifm_data) == 16);
static_assert(sizeof(IfaMsghdr) == il::kIfaMsghdr);
static_assert(sizeof(SockaddrDl) == il::kSockaddrDl);

int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
  }
}

// The records as a reader takes them: by their length, the ones of this version, an interface
// for each RTM_IFINFO that has its link address.
void read_list(const uint8_t* buf, size_t len) {
  int interfaces = 0;
  for (size_t at = 0; at < len;) {
    IfMsghdr m;
    check(len - at >= 4, "a record's header fits");
    memcpy(&m, buf + at, len - at < sizeof m ? len - at : sizeof m);
    check(m.ifm_msglen >= 4 && at + m.ifm_msglen <= len, "a record's length stays in the list");
    check(m.ifm_msglen % 4 == 0, "a record's length is a multiple of 4");
    if (m.ifm_msglen < 4 || at + m.ifm_msglen > len) return;
    check(m.ifm_version == il::kRtmVersion, "the version is RTM_VERSION");
    check(m.ifm_type == il::kRtmIfinfo, "the record is RTM_IFINFO, no address record");
    if (m.ifm_type == il::kRtmIfinfo) {
      ++interfaces;
      check(m.ifm_msglen == il::kIfMsghdr + il::kSockaddrDl, "RTM_IFINFO: header and link address");
      check(m.ifm_addrs == il::kRtaIfp, "RTM_IFINFO carries RTA_IFP alone");
      check(m.ifm_index == il::kEn0Index, "the index is en0's");
      check((m.ifm_flags & 0x41) == 0x41, "the interface is up and running");
      check(m.ifm_data.ifi_type == 6 && m.ifm_data.ifi_addrlen == 6 && m.ifm_data.ifi_hdrlen == 14,
            "if_data says Ethernet");
      check(m.ifm_data.ifi_mtu == 1500, "the MTU is NECP's");
      SockaddrDl dl;
      memcpy(&dl, buf + at + sizeof(IfMsghdr), sizeof dl);
      check(dl.sdl_len == il::kSockaddrDl && dl.sdl_len % 4 == 0, "sdl_len is the padded size");
      check(dl.sdl_family == 18, "AF_LINK");
      check(dl.sdl_index == m.ifm_index, "the link address's index is the record's");
      check(dl.sdl_nlen == 3 && !memcmp(dl.sdl_data, "en0", 3), "the name is en0");
      check(dl.sdl_alen == 6 && 8 + dl.sdl_nlen + dl.sdl_alen <= dl.sdl_len,
            "the address follows the name inside sdl_len");
    }
    at += m.ifm_msglen;
  }
  check(interfaces == 1, "one interface");
}

}  // namespace

int main() {
  const size_t need = il::encode(nullptr, 0, 0);
  check(need == il::kIfMsghdr + il::kSockaddrDl, "the list's length");

  uint8_t buf[512];
  memset(buf, 0xa5, sizeof buf);
  check(il::encode(buf, sizeof buf, 0) == need, "the length written");
  read_list(buf, need);
  check(buf[need] == 0xa5, "nothing past the list");

  // A nonzero index selects that interface: en0's lists it, another lists nothing.
  uint8_t one[512];
  check(il::encode(one, sizeof one, il::kEn0Index) == need && !memcmp(one, buf, need),
        "en0's index lists en0");
  check(il::encode(one, sizeof one, 7) == 0, "an index the guest has not lists nothing");

  // A buffer too small for the list is left as it was.
  uint8_t small[64];
  memset(small, 0xa5, sizeof small);
  check(il::encode(small, sizeof small, 0) == need, "a small buffer is told the length");
  check(small[0] == 0xa5, "a small buffer is not written");

  if (failures) return 1;
  printf("iflisttest: ok\n");
  return 0;
}
