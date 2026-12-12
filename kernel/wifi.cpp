// SPDX-License-Identifier: GPL-3.0-or-later

// The 802.11 side of en0 (wifi.h), from tiann/iDroid PR #235 by LemonFan-maker:
// - Stores Android's live Wi-Fi snapshot in the shared memory arena.
// - Answers Apple80211 (SIOCGA80211 / SIOCSA80211) ioctls for wifid.
// - Delivers Darwin PF_SYSTEM KEV_IEEE80211_CLASS events.
// The interface itself (flags, addresses, media status, routes) stays bsd_if.cpp's, which
// follows Android's connection whatever its transport.
//
// Darwin ABI struct layouts and ioctl numbers follow XNU headers (sys/sockio.h,
// net/if.h, sys/kern_event.h) and observed iOS 27.2.1 (24B156) wifid/configd calls.
#include "wifi.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <new>
#include <vector>

#include "darwin.h"
#include "log.h"
#include "shm.h"
#include "signals.h"

namespace idroid::wifi {
namespace {

namespace d = idroid::darwin;
using trap::Sys;
using trap::copy_in;
using trap::copy_out;

bool g_enabled = false;

// ---- Darwin kernel event constants (sys/kern_event.h) ----

constexpr uint32_t kKevVendorApple = 1;
constexpr uint32_t kKevClassIeee80211 = 6;
constexpr uint32_t kKevSubclass80211 = 1;

// Apple80211 event codes (KEV_IEEE80211_CLASS, subclass 1).
constexpr uint32_t kEvtPowerChanged = 1;
constexpr uint32_t kEvtSsidChanged = 2;
constexpr uint32_t kEvtBssidChanged = 3;
constexpr uint32_t kEvtLinkChanged = 4;
constexpr uint32_t kEvtAssocDone = 9;
constexpr uint32_t kEvtScanDone = 10;

// Apple80211 channel flags.
constexpr uint32_t kChanFlag20MHz = 0x0002;
constexpr uint32_t kChanFlag2GHz = 0x0008;
constexpr uint32_t kChanFlag5GHz = 0x0010;
constexpr uint32_t kChanFlagActive = 0x0080;
constexpr uint32_t kChanFlag80MHz = 0x0400;

struct KevHeader {
  uint32_t total_size;
  uint32_t vendor_code;
  uint32_t kev_class;
  uint32_t kev_subclass;
  uint32_t id;
  uint32_t event_code;
};
static_assert(sizeof(KevHeader) == 24);

struct LinkChangedData {
  uint8_t down;
  uint8_t pad0[3];
  int32_t rssi;
  uint16_t snr;
  uint16_t noise;
  uint8_t pad1[4];
  uint8_t involuntary;
  uint8_t pad2[3];
  uint32_t reason;
  uint32_t subreason;
  uint8_t pad3[4];
};
static_assert(sizeof(LinkChangedData) == 32);

struct A80211Req {
  char if_name[16];
  int32_t req_type;
  int32_t req_val;
  uint32_t req_len;
  uint64_t req_data;
};
static_assert(sizeof(A80211Req) == 40);

struct A80211Channel {
  uint32_t version;
  uint32_t channel;
  uint32_t flags;
};
static_assert(sizeof(A80211Channel) == 12);

// Shared arena state across all guest processes.
struct SharedEvent {
  uint32_t seq;
  uint32_t kev_class;
  uint32_t kev_subclass;
  uint32_t event_code;
  uint32_t data_len;
  uint8_t data[64];
};

constexpr size_t kEventRingSize = 32;

struct Shared {
  shm::Lock lock;
  std::atomic<uint32_t> generation{0};
  std::atomic<uint32_t> event_seq{0};
  bool has_report = false;
  Report report{};
  uint32_t scan_index = 0;
  SharedEvent events[kEventRingSize]{};
};

Shared* g_shared = nullptr;

// Per-process PF_SYSTEM SYSPROTO_EVENT sockets.
struct KevSocket {
  int guest_fd;
  int write_fd;
  uint32_t vendor;
  uint32_t kev_class;
  uint32_t kev_subclass;
  bool filtered;
};

std::mutex g_kev_lock;
std::vector<KevSocket> g_kev_sockets;
bool g_kev_watching = false;
uint32_t g_kev_id_counter = 1;

uint32_t freq_to_channel(uint32_t freq) {
  if (freq == 2484) return 14;
  if (freq >= 2412 && freq <= 2472) return (freq - 2407) / 5;
  if (freq >= 5180 && freq <= 5885) return (freq - 5000) / 5;
  if (freq >= 5955 && freq <= 7115) return (freq - 5950) / 5;
  return 36;
}

A80211Channel make_channel(uint32_t freq) {
  A80211Channel c{};
  c.version = 1;
  c.channel = freq_to_channel(freq);
  bool is_2g = freq < 4000;
  c.flags = (is_2g ? (kChanFlag2GHz | kChanFlag20MHz) : (kChanFlag5GHz | kChanFlag80MHz)) |
            kChanFlagActive;
  return c;
}

// Before Android's first report: the radio on and no network, rather than a made-up one.
Report no_report() {
  Report r{};
  r.powered = 1;
  r.rssi = -100;
  r.frequency = 5180;
  return r;
}

void push_shared_event_locked(uint32_t kev_class, uint32_t kev_subclass, uint32_t code,
                              const void* payload, uint32_t payload_len) {
  uint32_t seq = g_shared->event_seq.load(std::memory_order_relaxed) + 1;
  SharedEvent& slot = g_shared->events[seq % kEventRingSize];
  slot.seq = seq;
  slot.kev_class = kev_class;
  slot.kev_subclass = kev_subclass;
  slot.event_code = code;
  slot.data_len = std::min<uint32_t>(payload_len, sizeof slot.data);
  if (slot.data_len && payload) memcpy(slot.data, payload, slot.data_len);
  g_shared->event_seq.store(seq, std::memory_order_release);
}

void push_80211_event_locked(uint32_t code, const void* extra = nullptr, uint32_t extra_len = 0) {
  uint8_t buf[64] = {};
  memcpy(buf, "en0", 4);
  uint32_t n = 16;
  if (extra && extra_len) {
    uint32_t copy = std::min<uint32_t>(extra_len, sizeof(buf) - n);
    memcpy(buf + n, extra, copy);
    n += copy;
  }
  push_shared_event_locked(kKevClassIeee80211, kKevSubclass80211, code, buf, n);
}

LinkChangedData link_data(const Report& r, bool assoc) {
  LinkChangedData lc{};
  lc.down = assoc ? 0 : 1;
  lc.rssi = std::clamp(r.rssi, -100, -20);
  lc.noise = static_cast<uint16_t>(static_cast<int16_t>(-95));
  lc.snr = static_cast<uint16_t>(std::max(0, lc.rssi + 95));
  return lc;
}

void deliver_event_to_local_sockets(const SharedEvent& ev) {
  uint8_t pkt[sizeof(KevHeader) + sizeof(ev.data)] = {};
  KevHeader hdr{};
  hdr.total_size = sizeof(KevHeader) + ev.data_len;
  hdr.vendor_code = kKevVendorApple;
  hdr.kev_class = ev.kev_class;
  hdr.kev_subclass = ev.kev_subclass;
  hdr.event_code = ev.event_code;

  std::lock_guard<std::mutex> hold(g_kev_lock);
  hdr.id = g_kev_id_counter++;
  memcpy(pkt, &hdr, sizeof hdr);
  if (ev.data_len) memcpy(pkt + sizeof hdr, ev.data, ev.data_len);
  for (const auto& s : g_kev_sockets) {
    if (!s.filtered) continue;
    if (s.vendor != 0 && s.vendor != hdr.vendor_code) continue;
    if (s.kev_class != 0 && s.kev_class != hdr.kev_class) continue;
    if (s.kev_subclass != 0 && s.kev_subclass != hdr.kev_subclass) continue;
    send(s.write_fd, pkt, hdr.total_size, MSG_DONTWAIT | MSG_NOSIGNAL);
  }
}

void* kev_watch_main(void* arg) {
  uint32_t seen = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
  while (true) {
    shm::wait(&g_shared->event_seq, seen, -1);
    uint32_t now = g_shared->event_seq.load(std::memory_order_acquire);
    if (now == seen) continue;
    if (now - seen > kEventRingSize) seen = now - kEventRingSize;
    while (seen < now) {
      ++seen;
      SharedEvent copy{};
      {
        shm::Hold hold(g_shared->lock);
        copy = g_shared->events[seen % kEventRingSize];
      }
      if (copy.seq == seen) deliver_event_to_local_sockets(copy);
    }
  }
}

void ensure_kev_watcher_locked() {
  if (g_kev_watching || !g_shared) return;
  pthread_t t;
  uint32_t start = g_shared->event_seq.load(std::memory_order_acquire);
  if (create_host_thread(&t, nullptr, kev_watch_main,
                         reinterpret_cast<void*>(static_cast<uintptr_t>(start))) == 0) {
    pthread_detach(t);
    g_kev_watching = true;
  }
}

// Builds minimal IEEE 802.11 Information Elements (SSID + Supported Rates + WPA2 RSN).
size_t build_ies(const Report& r, uint8_t* dst, size_t cap) {
  size_t pos = 0;
  auto push_ie = [&](uint8_t id, const void* data, uint8_t len) {
    if (pos + 2 + len > cap) return;
    dst[pos++] = id;
    dst[pos++] = len;
    if (len) memcpy(dst + pos, data, len);
    pos += len;
  };
  uint8_t slen = static_cast<uint8_t>(std::min<uint32_t>(r.ssid_len, 32));
  push_ie(0, r.ssid, slen);  // SSID
  static constexpr uint8_t kRates[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
  push_ie(1, kRates, sizeof kRates);  // Supported Rates
  static constexpr uint8_t kExtRates[] = {0x30, 0x48, 0x60, 0x6c};
  push_ie(50, kExtRates, sizeof kExtRates);  // Extended Supported Rates
  // RSN IE: version 1, CCMP group cipher, 1 pairwise CCMP, 1 AKM PSK, RSN caps 0.
  static constexpr uint8_t kRsn[] = {
      0x01, 0x00,
      0x00, 0x0f, 0xac, 0x04,
      0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
      0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
      0x00, 0x00,
  };
  push_ie(48, kRsn, sizeof kRsn);
  return pos;
}

bool give_guest(const A80211Req& req, const void* src, size_t len) {
  if (!req.req_data || req.req_len == 0) return true;
  return copy_out(req.req_data, src, std::min<size_t>(len, req.req_len));
}

Sys answer_val(uint64_t arg, A80211Req& req, int32_t val) {
  req.req_val = val;
  return copy_out(arg, &req, sizeof req) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

Sys answer_data(const A80211Req& req, const void* src, size_t len) {
  return give_guest(req, src, len) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

// Writes an apple80211_scan_result (used by SCAN_RESULT=11 and CURRENT_NETWORK=103).
Sys fill_scan_result(const A80211Req& req, const Report& r) {
  if (!req.req_data || req.req_len < 0x8c || req.req_len > 0x8c + 4096) return Sys::fail(d::EINVAL_);

  // The caller says in the header how much room it has for information elements.
  std::vector<uint8_t> buf(req.req_len, 0);
  uint16_t caller_ie_room = 0;
  if (!copy_in(&caller_ie_room, req.req_data + 0x8a, 2)) return Sys::fail(d::EFAULT_);
  size_t max_ie = std::min<size_t>(req.req_len - 0x8c, 1024);
  if (caller_ie_room > 0 && caller_ie_room < max_ie) max_ie = caller_ie_room;

  uint32_t ver = 1;
  A80211Channel ch = make_channel(r.frequency);
  uint16_t noise_known = 1;
  int16_t noise = -95;
  int16_t rssi = static_cast<int16_t>(std::clamp(r.rssi, -100, -20));
  int16_t snr = static_cast<int16_t>(std::max(0, rssi - noise));
  uint16_t beacon_iv = 100;
  uint16_t cap = 0x0431;  // ESS | Privacy | ShortPreamble | ShortSlot
  uint8_t rate_count = 12;
  static constexpr uint32_t kRates[12] = {1, 2, 5, 11, 6, 9, 12, 18, 24, 36, 48, 54};
  uint8_t slen = static_cast<uint8_t>(std::min<uint32_t>(r.ssid_len, 32));

  memcpy(buf.data() + 0x00, &ver, 4);
  memcpy(buf.data() + 0x04, &ch, sizeof ch);
  memcpy(buf.data() + 0x10, &noise_known, 2);
  memcpy(buf.data() + 0x12, &noise, 2);
  memcpy(buf.data() + 0x14, &snr, 2);
  memcpy(buf.data() + 0x16, &rssi, 2);
  memcpy(buf.data() + 0x18, &beacon_iv, 2);
  memcpy(buf.data() + 0x1a, &cap, 2);
  memcpy(buf.data() + 0x1c, r.bssid, 6);
  buf[0x22] = rate_count;
  memcpy(buf.data() + 0x24, kRates, sizeof kRates);
  buf[0x60] = slen;
  if (slen) memcpy(buf.data() + 0x61, r.ssid, slen);
  // age_ms = 0 at 0x84, flags = 0 at 0x88
  size_t ie_len = max_ie ? build_ies(r, buf.data() + 0x8c, max_ie) : 0;
  uint16_t ie_len16 = static_cast<uint16_t>(ie_len);
  memcpy(buf.data() + 0x8a, &ie_len16, 2);

  return copy_out(req.req_data, buf.data(), buf.size()) ? Sys::ok() : Sys::fail(d::EFAULT_);
}

constexpr uint16_t kSupportedFreqs[] = {
    2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
    5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
    5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
    5745, 5765, 5785, 5805, 5825,
};
constexpr size_t kNumSupportedFreqs = sizeof(kSupportedFreqs) / sizeof(kSupportedFreqs[0]);

Sys handle_get_a80211(uint64_t arg, A80211Req& req) {
  Report r{};
  current(&r);
  bool assoc = (r.powered != 0 && r.associated != 0);

  switch (req.req_type) {
    case 12: {  // CARD_CAPABILITIES: raw bitmask bytes (no version prefix)
      uint8_t bits[32] = {};
      static constexpr uint8_t kCaps[] = {2, 3, 6, 9, 10, 14, 17, 19, 20};
      for (uint8_t bit : kCaps) bits[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
      return answer_data(req, bits, sizeof bits);
    }
    case 19: {  // POWER
      struct { uint32_t version, num_radios, state[4]; } ans = {1, 1, {r.powered ? 1u : 0u, 0, 0, 0}};
      return answer_data(req, &ans, sizeof ans);
    }
    case 15: return answer_val(arg, req, 1);  // OP_MODE: station (APPLE80211_M_STA)
    case 5:   // POWERSAVE
    case 18:  // INT_MIT
    case 96:  // VIRTUAL_IF_ROLE (0 = primary infrastructure interface)
      return answer_val(arg, req, 0);
    case 97: {  // VIRTUAL_IF_PARENT
      char parent[16] = "en0";
      return answer_data(req, parent, sizeof parent);
    }
    case 7: return answer_val(arg, req, 20);  // TXPOWER (dBm)
    case 8:  // RATE (Mbps)
      return answer_val(arg, req, assoc ? static_cast<int32_t>(r.link_speed ? r.link_speed : 866) : 0);
    case 13: return answer_val(arg, req, assoc ? 4 : 0);  // STATE: 4=RUN, 0=INIT
    case 14: {  // PHY_MODE
      uint32_t active = r.frequency < 4000 ? 0x10u : 0x80u;  // 11n / 11ac
      struct { uint32_t version, supported, active; } ans = {1, 0x1ffu, assoc ? active : 0u};
      return answer_data(req, &ans, sizeof ans);
    }
    case 21: return answer_val(arg, req, 0);  // ASSOC_RESULT (0 = success)
    case 28: return answer_val(arg, req, 1);  // LOCALE (1 = FCC/US)
    case 39: return answer_val(arg, req, 2);  // TX_NSS
    case 43:  // DRIVER_VERSION
    case 44: {  // HARDWARE_VERSION
      char ver[256] = "iDroid Android Wi-Fi Bridge";
      return answer_data(req, ver, sizeof ver);
    }
    case 50:   // COUNTRY_CODE
    case 51: { // COUNTRY_CODE (short form, 3 bytes)
      char cc[4] = "US";
      if (!give_guest(req, cc, 3)) return Sys::fail(d::EFAULT_);
      req.req_len = 2;
      return copy_out(arg, &req, sizeof req) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 57: return answer_val(arg, req, 0);  // WOW_PARAMETERS / WoW state
    case 207: {  // CHANNELS_INFO (10016 bytes)
      constexpr size_t kInfoSize = 10016;
      if (req.req_len < kInfoSize) return Sys::fail(d::EINVAL_);
      std::vector<uint8_t> buf(kInfoSize, 0);
      uint16_t count = static_cast<uint16_t>(kNumSupportedFreqs);
      memcpy(buf.data() + 12, &count, 2);
      for (size_t i = 0; i < kNumSupportedFreqs; ++i) {
        A80211Channel ch = make_channel(kSupportedFreqs[i]);
        buf[0x32e + i] = static_cast<uint8_t>(ch.channel);
        memcpy(buf.data() + 0x12d0 + i * 4, &ch.flags, 4);
      }
      return answer_data(req, buf.data(), buf.size());
    }
    case 27:    // SUPPORTED_CHANNELS
    case 254: { // SUPPORTED_CHANNELS_EXT
      std::vector<uint8_t> buf(8 + kNumSupportedFreqs * sizeof(A80211Channel), 0);
      uint32_t ver = 1;
      uint32_t count = static_cast<uint32_t>(kNumSupportedFreqs);
      memcpy(buf.data() + 0, &ver, 4);
      memcpy(buf.data() + 4, &count, 4);
      for (size_t i = 0; i < kNumSupportedFreqs; ++i) {
        A80211Channel ch = make_channel(kSupportedFreqs[i]);
        memcpy(buf.data() + 8 + i * sizeof(A80211Channel), &ch, sizeof ch);
      }
      return answer_data(req, buf.data(), buf.size());
    }
    case 1: {  // SSID
      if (!assoc || r.ssid_len == 0) return Sys::fail(d::ENXIO_);
      uint32_t slen = std::min<uint32_t>(r.ssid_len, 32);
      if (!give_guest(req, r.ssid, slen)) return Sys::fail(d::EFAULT_);
      req.req_len = slen;
      return copy_out(arg, &req, sizeof req) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 2: {  // AUTH_TYPE: open lower (1), WPA2-PSK upper (8)
      if (!assoc) return Sys::fail(d::ENXIO_);
      struct { uint32_t version, lower, upper, extended; } ans = {1, 1, 8, 0};
      return answer_data(req, &ans, sizeof ans);
    }
    case 4: {  // CHANNEL
      if (!assoc) return Sys::fail(d::ENXIO_);
      struct { uint32_t version; A80211Channel ch; } ans = {1, make_channel(r.frequency)};
      return answer_data(req, &ans, sizeof ans);
    }
    case 9:  // BSSID
      if (!assoc) return Sys::fail(d::ENXIO_);
      return answer_data(req, r.bssid, 6);
    case 16: {  // RSSI (52 bytes on iOS 27; first 44 bytes match classic layout)
      if (!assoc) return Sys::fail(d::ENXIO_);
      int32_t v = std::clamp(r.rssi, -100, -20);
      struct {
        uint32_t version, num_radios, unit;
        int32_t rssi[4], aggregate, rssi_ext[4], aggregate_ext;
        int32_t extra[2];
      } ans = {1, 1, 1 /* APPLE80211_UNIT_DBM */, {v, 0, 0, 0}, v, {v, 0, 0, 0}, v, {0, 0}};
      return answer_data(req, &ans, sizeof ans);
    }
    case 17: {  // NOISE (52 bytes on iOS 27; first 44 bytes match classic layout)
      if (!assoc) return Sys::fail(d::ENXIO_);
      int32_t v = -95;
      struct {
        uint32_t version, num_radios, unit;
        int32_t noise[4], aggregate, noise_ext[4], aggregate_ext;
        int32_t extra[2];
      } ans = {1, 1, 1 /* APPLE80211_UNIT_DBM */, {v, 0, 0, 0}, v, {v, 0, 0, 0}, v, {0, 0}};
      return answer_data(req, &ans, sizeof ans);
    }
    case 11: {  // SCAN_RESULT: yield current network once, then EIO
      uint32_t idx = 0;
      if (g_shared) {
        shm::Hold hold(g_shared->lock);
        idx = g_shared->scan_index++;
      }
      if (!assoc || idx > 0) return Sys::fail(d::EIO_);
      return fill_scan_result(req, r);
    }
    case 103:  // CURRENT_NETWORK
      if (!assoc) return Sys::fail(d::ENXIO_);
      return fill_scan_result(req, r);
    case 80: {  // LINK_CHANGED_EVENT_DATA
      LinkChangedData lc = link_data(r, assoc);
      return answer_data(req, &lc, sizeof lc);
    }
    default:
      ILOG(kMissing, "SIOCGA80211 type=%d val=%d len=%u", req.req_type, req.req_val, req.req_len);
      return Sys::fail(d::EOPNOTSUPP_);
  }
}

Sys handle_set_a80211(const A80211Req& req) {
  switch (req.req_type) {
    case 10:   // SCAN_REQ
    case 86: { // SCAN_REQ_MULTIPLE
      if (g_shared) {
        {
          shm::Hold hold(g_shared->lock);
          g_shared->scan_index = 0;
          push_80211_event_locked(kEvtScanDone);
        }
        shm::futex_wake_all(&g_shared->event_seq);
      }
      return Sys::ok();
    }
    case 19: {  // POWER: Android owns the radio; say it changed so wifid reads it again
      if (g_shared) {
        {
          shm::Hold hold(g_shared->lock);
          push_80211_event_locked(kEvtPowerChanged);
        }
        shm::futex_wake_all(&g_shared->event_seq);
      }
      return Sys::ok();
    }
    case 20: {  // ASSOCIATE: report current host state
      Report r{};
      current(&r);
      if (g_shared && r.powered && r.associated) {
        LinkChangedData lc = link_data(r, true);
        {
          shm::Hold hold(g_shared->lock);
          push_80211_event_locked(kEvtAssocDone);
          push_80211_event_locked(kEvtLinkChanged, &lc, sizeof lc);
        }
        shm::futex_wake_all(&g_shared->event_seq);
      }
      return Sys::ok();
    }
    case 22:  // DISASSOCIATE
    case 5:   // POWERSAVE
    case 28:  // LOCALE
    case 50:  // COUNTRY_CODE
      return Sys::ok();
    default:
      ILOG(kMissing, "SIOCSA80211 type=%d val=%d len=%u", req.req_type, req.req_val, req.req_len);
      return Sys::ok();
  }
}

}  // namespace

void set_enabled() { g_enabled = true; }
bool enabled() { return g_enabled; }

void init() {
  if (!g_enabled) return;
  g_shared = new (shm::alloc(sizeof(Shared))) Shared();
}

bool wait_for_report() {
  if (!g_shared) return false;
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::seconds(2);
  while (g_shared->generation.load(std::memory_order_acquire) == 0) {
    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now()).count();
    if (left <= 0) return false;
    shm::wait(&g_shared->generation, 0, left);
  }
  return true;
}

void report(const Report& r) {
  if (!g_shared) return;
  bool first = false;
  bool notify_events = false;
  {
    shm::Hold hold(g_shared->lock);
    first = !g_shared->has_report;
    Report prev = g_shared->has_report ? g_shared->report : no_report();
    g_shared->report = r;
    g_shared->has_report = true;
    g_shared->generation.fetch_add(1, std::memory_order_release);

    bool prev_assoc = prev.powered && prev.associated;
    bool now_assoc = r.powered && r.associated;
    if (prev.powered != r.powered) {
      push_80211_event_locked(kEvtPowerChanged);
      notify_events = true;
    }
    if (prev_assoc != now_assoc || prev.ssid_len != r.ssid_len ||
        memcmp(prev.ssid, r.ssid, std::min<uint32_t>(r.ssid_len, 32)) != 0 ||
        memcmp(prev.bssid, r.bssid, 6) != 0) {
      LinkChangedData lc = link_data(r, now_assoc);
      push_80211_event_locked(kEvtSsidChanged);
      push_80211_event_locked(kEvtBssidChanged);
      push_80211_event_locked(kEvtLinkChanged, &lc, sizeof lc);
      notify_events = true;
    }
  }
  shm::futex_wake_all(&g_shared->generation);
  if (notify_events) shm::futex_wake_all(&g_shared->event_seq);

  if (first || notify_events) {
    uint32_t slen = std::min<uint32_t>(r.ssid_len, 32);
    logf("ikernel: wifi: %s, %s, ssid=\"%.*s\", rssi=%d dBm, freq=%u MHz, %u Mbps",
         r.powered ? "on" : "off", r.associated ? "associated" : "idle",
         static_cast<int>(slen), reinterpret_cast<const char*>(r.ssid),
         r.rssi, r.frequency, r.link_speed);
  }
}

void current(Report* out) {
  if (g_shared) {
    shm::Hold hold(g_shared->lock);
    if (g_shared->has_report) {
      *out = g_shared->report;
      return;
    }
  }
  *out = no_report();
}

int open_kev_socket() {
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) return -1;
  int write_fd = fcntl(pair[1], F_DUPFD_CLOEXEC, 920);
  close(pair[1]);
  if (write_fd < 0) {
    close(pair[0]);
    return -1;
  }
  std::lock_guard<std::mutex> hold(g_kev_lock);
  g_kev_sockets.push_back(KevSocket{pair[0], write_fd, 0, 0, 0, false});
  ensure_kev_watcher_locked();
  return pair[0];
}

bool set_kev_filter(int fd, uint64_t arg, Sys* out) {
  std::lock_guard<std::mutex> hold(g_kev_lock);
  for (auto& s : g_kev_sockets) {
    if (s.guest_fd != fd) continue;
    uint32_t req[3];
    if (!arg || !copy_in(req, arg, sizeof req)) {
      *out = Sys::fail(d::EFAULT_);
      return true;
    }
    s.vendor = req[0];
    s.kev_class = req[1];
    s.kev_subclass = req[2];
    s.filtered = true;
    *out = Sys::ok();
    return true;
  }
  return false;
}

void on_fd_closed(int fd) {
  if (!g_enabled) return;
  std::lock_guard<std::mutex> hold(g_kev_lock);
  std::erase_if(g_kev_sockets, [&](const KevSocket& s) {
    if (s.guest_fd != fd) return false;
    close(s.write_fd);
    return true;
  });
}

bool handle_ioctl(int /*fd*/, uint32_t cmd, uint64_t arg, Sys* out) {
  if (!g_enabled || (cmd != 0xc02869c9u && cmd != 0x802869c8u)) return false;  // SIOCGA80211 / SIOCSA80211
  A80211Req req{};
  if (!arg || !copy_in(&req, arg, sizeof req)) {
    *out = Sys::fail(d::EFAULT_);
    return true;
  }
  req.if_name[15] = 0;
  if (strcmp(req.if_name, "en0") != 0) {
    *out = Sys::fail(d::ENXIO_);
    return true;
  }
  *out = cmd == 0xc02869c9u ? handle_get_a80211(arg, req) : handle_set_a80211(req);
  return true;
}

void before_fork() {
  if (g_enabled) g_kev_lock.lock();
}

void after_fork(bool child) {
  if (!g_enabled) return;
  if (child) {
    for (const auto& s : g_kev_sockets) close(s.write_fd);
    g_kev_sockets.clear();
    g_kev_watching = false;
  }
  g_kev_lock.unlock();
}

}  // namespace idroid::wifi
