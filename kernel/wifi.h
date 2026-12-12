// SPDX-License-Identifier: GPL-3.0-or-later

// Android's Wi-Fi as iOS's: the 802.11 side of en0 (IO80211 in IOKit, Apple80211
// ioctls, PF_SYSTEM 802.11 events) for wifid, configd and Settings. Android's live Wi-Fi
// state arrives over the wifi link (hostlink.h) into shared memory, so every guest process
// sees the same network. Based on tiann/iDroid PR #235 (LemonFan-maker).
//
// Off unless ikernel is given --wifi-socket: then en0 stays the Ethernet interface it is
// without the bridge, and launchd does not start wifid. Either way en0's addresses, routes
// and link state are Android's connection (bsd_if.cpp), so iOS stays online while Android
// is on mobile data and the Wi-Fi here shows no network.
#pragma once
#include <cstdint>

#include "trap.h"

namespace idroid::wifi {

// Wire record from Android's WifiLink (after the 4-byte 'IDWF' magic).
struct Report {
  uint32_t powered;     // 1 when host Wi-Fi radio is enabled
  uint32_t associated;  // 1 when host Wi-Fi is connected to an AP
  int32_t rssi;         // dBm (e.g. -55)
  uint32_t frequency;   // MHz (e.g. 2437, 5180)
  uint32_t link_speed;  // Mbps (e.g. 866)
  uint32_t ipv4_addr;   // network byte order, 0 if none (logged only; en0's address is bsd_if's)
  uint32_t ipv4_mask;   // network byte order, 0 if none
  uint32_t ipv4_gw;     // network byte order, 0 if none
  uint32_t ssid_len;    // 0..32
  uint8_t ssid[32];     // UTF-8 SSID bytes (not NUL-terminated)
  uint8_t bssid[6];     // AP MAC address
  uint8_t reserved[10];
};
static_assert(sizeof(Report) == 84);

// Turns the bridge on (main.cpp, for --wifi-socket), before iokit::init and the first fork.
void set_enabled();
bool enabled();

// Allocates the shared Wi-Fi state in the arena (before the first fork). Does nothing
// when the bridge is off.
void init();

// Waits briefly for the host's first Wi-Fi report; returns false if none arrived.
bool wait_for_report();

// Publishes a new host Wi-Fi state from the wifi link thread, waking any watchers.
void report(const Report& r);

// Reads the current Wi-Fi state: radio on and no network until the first report.
void current(Report* out);

// SIOCGA80211 / SIOCSA80211 on en0. Returns true if the ioctl was handled; false when
// the bridge is off or the ioctl is another one.
bool handle_ioctl(int fd, uint32_t cmd, uint64_t arg, trap::Sys* out);

// PF_SYSTEM SYSPROTO_EVENT sockets that receive 802.11 events (bridge on only).
int open_kev_socket();
// SIOCSKEVFILT: false when fd is not one of this process's event sockets.
bool set_kev_filter(int fd, uint64_t arg, trap::Sys* out);

void on_fd_closed(int fd);

void before_fork();
void after_fork(bool child);

}  // namespace idroid::wifi
