// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's network interfaces: lo0, and en0, which stands for whatever network the
// Android device is on (the sockets are the host's, see bsd_net.cpp).
#pragma once
#include <cstdint>

#include "trap.h"

namespace idroid::trap {

// en0's index, as getifaddrs, if_nametoindex, IP_OUT_IF and the NECP path give it.
inline constexpr uint32_t kEn0Index = 4;

// sysctl {CTL_NET, PF_ROUTE, 0, family, NET_RT_*, arg}: the interface list (getifaddrs,
// if_nametoindex) and the routing table.
Sys route_sysctl(const int* name, unsigned n, uint64_t oldp, uint64_t oldlenp);

// The interface ioctls of a socket (SIOCGIFFLAGS, SIOCGIFCONF, ...). False: not one of them.
bool if_ioctl(int fd, uint32_t cmd, uint64_t arg, Sys* out);

}  // namespace idroid::trap
