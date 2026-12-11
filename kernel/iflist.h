// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's interface list, as the route sysctl NET_RT_IFLIST gives it to getifaddrs(): the
// records, laid out as Darwin's route messages are (XNU bsd/net/if.h: if_msghdr, ifa_msghdr;
// bsd/net/if_var.h: if_data; bsd/net/if_dl.h: sockaddr_dl; 64-bit userland).
#pragma once

#include <cstddef>
#include <cstdint>

namespace idroid::iflist {

// en0's interface index, wherever the kernel names the guest's interface (NECP's paths and
// interfaces, IP_OUT_IF, IP_BOUND_IF, connectx's source interface, this list).
inline constexpr uint32_t kEn0Index = 4;
// lo0's, which NECP also knows.
inline constexpr uint32_t kLo0Index = 1;

// Darwin's sizes: if_msghdr is 112 bytes (its if_data, 96 bytes of 4-byte fields with a 32-bit
// timeval, at offset 16); ifa_msghdr is 20; en0's sockaddr_dl is 20 (8 bytes of header, "en0"
// and a 6-byte address, rounded to 4, as XNU sizes an interface's link address).
inline constexpr size_t kIfMsghdr = 112;
inline constexpr size_t kIfaMsghdr = 20;
inline constexpr size_t kSockaddrDl = 20;
inline constexpr uint8_t kRtmVersion = 5;
inline constexpr uint8_t kRtmIfinfo = 0xe;
inline constexpr uint8_t kRtmNewaddr = 0xc;
inline constexpr int kRtaIfp = 0x10;

// Writes the records of NET_RT_IFLIST for the interface `only` (0: every interface) to `out`,
// if `cap` holds them, and returns the length they take either way (0: no interface matches).
size_t encode(uint8_t* out, size_t cap, uint32_t only);

}  // namespace idroid::iflist
