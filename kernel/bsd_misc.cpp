// SPDX-License-Identifier: GPL-3.0-or-later

// Policy, accounting and diagnostics calls: jetsam (memorystatus), coalitions, personas,
// I/O policy, work intervals, ledgers, audit sessions, stackshots... They configure
// kernel subsystems that do not exist here; each answers what a system with the feature
// idle would answer.
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <sys/syscall.h>
#include <fcntl.h>

#include <atomic>
#include <cstring>
#include <string>

#include "darwin.h"
#include "identity.h"
#include "ipc.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "trap.h"
#include "gen/trap_names.inc"

namespace idroid::trap {
namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

// Zeroes n bytes of the guest's memory at dst as copyout would: false where it is not the
// guest's (EFAULT).
bool zero_out(uint64_t dst, uint64_t n) {
  static const uint8_t kZeroes[4096] = {};
  for (uint64_t done = 0; done < n;) {
    uint64_t k = n - done < sizeof kZeroes ? n - done : sizeof kZeroes;
    if (!copy_out(dst + done, kZeroes, k)) return false;
    done += k;
  }
  return true;
}

std::atomic<uint64_t> g_next_coalition{100};

// Personas (usermanagerd registers them; others look them up). Kept in the shared arena so
// every process sees the same set; no process is ever in a persona (PIDINFO/GET: ESRCH).
struct PersonaTable {
  shm::Lock lock;
  uint32_t next_id;
  int n;
  uint8_t info[64][348];  // struct kpersona_info
};
PersonaTable* g_personas;
using proc::kSystemPersona;

// Audit sessions (Security.framework SessionCreate/SessionGetInfo, libbsm audit_get/set_sflags,
// logind, securityd). Shared across processes so A_GETSINFO_ADDR / A_GETSFLAGS / A_SETSFLAGS
// and audit_session_join observe the same session table.
struct AuditSession {
  bool used;
  int32_t asid;
  int32_t auid;
  uint32_t mask_s, mask_f;
  uint8_t termid[24];
  uint64_t flags;
};
struct AuditTable {
  shm::Lock lock;
  int32_t next_asid;
  AuditSession sessions[128];
};
AuditTable* g_audit;

AuditTable* audit_table() {
  if (!g_audit) {
    g_audit = static_cast<AuditTable*>(proc::shared_slot("audit", sizeof(AuditTable)));
    shm::Hold h(g_audit->lock);
    if (g_audit->next_asid == 0) {
      g_audit->next_asid = 100001;
      auto& s = g_audit->sessions[0];
      s.used = true;
      s.asid = 100000;
      s.auid = -1;
      s.flags = 0x1;  // AU_SESSION_FLAG_IS_INITIAL
    }
  }
  return g_audit;
}

AuditSession* audit_find_locked(AuditTable* t, int32_t asid) {
  for (auto& s : t->sessions)
    if (s.used && s.asid == asid) return &s;
  return nullptr;
}

AuditSession* audit_alloc_locked(AuditTable* t, int32_t asid) {
  if (auto* s = audit_find_locked(t, asid)) return s;
  for (auto& s : t->sessions) {
    if (!s.used) {
      memset(&s, 0, sizeof s);
      s.used = true;
      s.asid = asid;
      s.auid = -1;
      return &s;
    }
  }
  return nullptr;
}

// The session as struct auditinfo_addr (48 bytes), into len bytes of the guest's memory at dst;
// what is past it reads zero. False where the guest cannot be written there (EFAULT).
bool audit_write_addr(const AuditSession& s, uint64_t dst, size_t len) {
  uint8_t b[48] = {};
  if (len >= 4) memcpy(b + 0, &s.auid, 4);
  if (len >= 12) {
    memcpy(b + 4, &s.mask_s, 4);
    memcpy(b + 8, &s.mask_f, 4);
  }
  if (len >= 36) memcpy(b + 12, s.termid, 24);
  if (len >= 40) memcpy(b + 36, &s.asid, 4);
  if (len >= 48) memcpy(b + 40, &s.flags, 8);
  const size_t n = len < sizeof b ? len : sizeof b;
  return copy_out(dst, b, n) && zero_out(dst + n, len - n);
}

void persona_fill(uint8_t* info, uint32_t id, int32_t type, uint32_t uid, const char* name) {
  memset(info, 0, 348);
  uint32_t v = 2;  // PERSONA_INFO_V2
  memcpy(info, &v, 4);
  memcpy(info + 4, &id, 4);
  memcpy(info + 8, &type, 4);
  memcpy(info + 12, &uid, 4);   // gid
  memcpy(info + 84, &uid, 4);   // gmuid
  snprintf(reinterpret_cast<char*>(info + 88), 256, "%s", name);
  memcpy(info + 344, &uid, 4);  // uid
}

PersonaTable* personas() {
  if (!g_personas) {
    g_personas = static_cast<PersonaTable*>(proc::shared_slot("personas", sizeof(PersonaTable)));
    // What a set-up device has before anything asks: the mobile user's personal persona
    // (every process runs in it here) and the system proxy persona launchd looks up.
    shm::Hold h(g_personas->lock);
    if (g_personas->n == 0) {
      persona_fill(g_personas->info[0], 1000, 5 /*PERSONA_DEFAULT*/, 501, "mobile");
      persona_fill(g_personas->info[1], 1001, 6 /*PERSONA_SYSTEM_PROXY*/, 0, "systemproxy");
      g_personas->n = 2;
      g_personas->next_id = 2;
      // A watch's launchd spawns nothing into a persona, and its daemons still ask for the
      // caller's (containermanagerd refuses a client without one): there every process is
      // in the kernel's system persona unless it was put in another.
      if (identity::watch()) {
        persona_fill(g_personas->info[2], kSystemPersona, 4 /*PERSONA_SYSTEM*/, 0, "system");
        g_personas->n = 3;
      }
    }
  }
  return g_personas;
}

// Fileports: a descriptor sent in a Mach message (xpc_fd_create). The sender keeps a
// duplicate at a high descriptor; another process takes it over with pidfd_getfd (or, if
// that is refused, reopens it through /proc, which works for files).
struct Fileport { int32_t host_pid; int32_t fd; };
struct FileportTable {
  shm::Lock lock;
  uint32_t n;
  Fileport f[4096];
};
FileportTable* fileports() {
  static FileportTable* t;
  if (!t) t = static_cast<FileportTable*>(proc::shared_slot("fileports", sizeof(FileportTable)));
  return t;
}

Sys fileport_makeport(int fd, uint64_t name_out) {
  FileportTable* t = fileports();
  if (!t) return Sys::fail(d::ENOMEM_);
  int keep = fcntl(fd, F_DUPFD_CLOEXEC, 2000);
  if (keep < 0) return Sys::fail(d::err(errno));
  uint32_t idx;
  {
    shm::Hold h(t->lock);
    idx = t->n++ % 4096;
    t->f[idx] = {static_cast<int32_t>(getpid()), keep};
  }
  uint32_t name = ipc::kobject_port(mig::Kobj::kFileport, idx);
  if (copy_out(name_out, &name, 4)) return Sys::ok(0);
  // Nobody was told the name: the descriptor kept for it goes, and its place if still ours.
  {
    shm::Hold h(t->lock);
    if (t->f[idx].host_pid == static_cast<int32_t>(getpid()) && t->f[idx].fd == keep) t->f[idx] = {0, -1};
  }
  close(keep);
  return Sys::fail(d::EFAULT_);
}

Sys fileport_makefd(uint32_t name) {
  uint64_t idx = 0;
  if (ipc::kobject_of(name, &idx) != mig::Kobj::kFileport) return Sys::fail(d::EINVAL_);
  FileportTable* t = fileports();
  Fileport fp;
  {
    shm::Hold h(t->lock);
    fp = t->f[idx % 4096];
  }
  int fd = -1;
  if (fp.host_pid == getpid()) {
    fd = fcntl(fp.fd, F_DUPFD, 0);
  } else {
    int pfd = static_cast<int>(syscall(SYS_pidfd_open, fp.host_pid, 0));
    if (pfd >= 0) {
      fd = static_cast<int>(syscall(SYS_pidfd_getfd, pfd, fp.fd, 0));
      close(pfd);
    }
    if (fd < 0) {
      char p[64];
      snprintf(p, sizeof p, "/proc/%d/fd/%d", fp.host_pid, fp.fd);
      fd = open(p, O_RDWR);
      if (fd < 0) fd = open(p, O_RDONLY);
    }
  }
  if (fd < 0) {
    ILOG(kMissing, "fileport_makefd: pid %d fd %d: %s", fp.host_pid, fp.fd, strerror(errno));
    return Sys::fail(d::err(errno));
  }
  return Sys::ok(static_cast<uint64_t>(fd));
}

Sys persona_call(const uint64_t* a) {
  // persona(operation, flags, kpersona_info* info, uid_t* id, size_t* idlen, char* path)
  uint32_t op = static_cast<uint32_t>(a[0]);
  PersonaTable* t = personas();
  if (!t) return Sys::fail(d::ENOMEM_);
  // The process an operation is about: the caller, a pid (PIDINFO) or an audit token's.
  // What the operation reads from the caller is copied in before the table is held.
  int32_t about = proc::self_pid();
  if (op == 6 && a[3] && !copy_in(&about, a[3], 4)) return Sys::fail(d::EFAULT_);
  if (op == 10 && a[3] && !copy_in(&about, a[3] + 20, 4)) return Sys::fail(d::EFAULT_);
  uint8_t info[348];
  if ((op == 1 || op == 2) && a[2] && !copy_in(info, a[2], sizeof info)) return Sys::fail(d::EFAULT_);
  uint32_t id_in = 0;
  if ((op == 3 || op == 5) && a[3] && !copy_in(&id_in, a[3], 4)) return Sys::fail(d::EFAULT_);
  int32_t want_type = -1;
  if (op == 9 && a[2] && !copy_in(&want_type, a[2] + 8, 4)) return Sys::fail(d::EFAULT_);
  uint64_t cap = 0;
  if ((op == 7 || op == 9) && a[4] && !copy_in(&cap, a[4], 8)) return Sys::fail(d::EFAULT_);
  uint32_t current = proc::persona_of_pid(about);
  shm::Hold h(t->lock);
  auto id_of = [&](int i) { uint32_t v; memcpy(&v, t->info[i] + 4, 4); return v; };
  auto type_of = [&](int i) { int32_t v; memcpy(&v, t->info[i] + 8, 4); return v; };
  switch (op) {
    case 1: case 2: {  // ALLOC, PALLOC
      if (!a[2] || t->n >= 64) return Sys::fail(d::EINVAL_);
      uint32_t id;
      memcpy(&id, info + 4, 4);
      if (id == 0 || id == 0xffffffffu) id = 1000 + t->next_id++;  // PERSONA_ID_NONE: kernel picks
      memcpy(info + 4, &id, 4);
      memcpy(t->info[t->n++], info, sizeof info);
      if (a[3] && !copy_out(a[3], &id, 4)) return Sys::fail(d::EFAULT_);
      ILOG(kLoad, "persona alloc id %u type %d", id, type_of(t->n - 1));
      return Sys::ok(0);
    }
    case 3: {  // DEALLOC (id*)
      uint32_t id = id_in;
      for (int i = 0; i < t->n; ++i)
        if (id_of(i) == id) { memmove(t->info[i], t->info[i + 1], 348 * (t->n - i - 1)); --t->n; return Sys::ok(0); }
      return Sys::fail(d::ESRCH_);
    }
    case 4: case 6: case 10: {  // GET (own id), PIDINFO (pid*), PIDINFO by audit token
      for (int i = 0; i < t->n; ++i) {
        if (id_of(i) != current) continue;
        if (op == 4 && a[3] && !copy_out(a[3], &current, 4)) return Sys::fail(d::EFAULT_);
        if (op != 4 && a[2] && !copy_out(a[2], t->info[i], 348)) return Sys::fail(d::EFAULT_);
        return Sys::ok(0);
      }
      return Sys::fail(d::ESRCH_);  // no persona, or it is gone
    }
    case 5: {  // INFO (id*, 0: the caller's) -> info
      uint32_t id = id_in ? id_in : current;
      for (int i = 0; i < t->n; ++i) {
        if (id_of(i) != id) continue;
        if (a[2] && !copy_out(a[2], t->info[i], 348)) return Sys::fail(d::EFAULT_);
        return Sys::ok(0);
      }
      return Sys::fail(d::ESRCH_);
    }
    case 7: case 9: {  // FIND (by name/uid in info), FIND_BY_TYPE (info->persona_type)
      uint64_t found = 0;
      for (int i = 0; i < t->n; ++i) {
        if (op == 9 && type_of(i) != want_type) continue;
        if (a[3] && found < cap) {
          uint32_t id = id_of(i);
          if (!copy_out(a[3] + 4 * found, &id, 4)) return Sys::fail(d::EFAULT_);
        }
        ++found;
      }
      if (a[4] && !copy_out(a[4], &found, 8)) return Sys::fail(d::EFAULT_);
      return Sys::ok(0);
    }
    default:
      ILOG(kMissing, "persona op %u", op);
      return Sys::fail(d::ENOTSUP_);
  }
}



}  // namespace

int32_t audit_auid_of(int32_t asid) {
  auto* t = audit_table();
  shm::Hold h(t->lock);
  auto* s = audit_find_locked(t, asid ? asid : 100000);
  return s ? s->auid : -1;
}

bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out) {
  switch (n) {
    case B_reboot: {
      // reboot(howto, message): launchd ends a shut down (RB_HALT) or a restart with it once
      // its jobs have ended, and takes any answer but EBUSY ("a shutdown is under way") for a
      // broken kernel and aborts (tiann/iDroid#264: Power Off left the spinner, the call was
      // ENOSYS). As on XNU: the caller must be root (EPERM), a second call while the first
      // ends the system is EBUSY, and otherwise the call does not return: the system ends. A
      // file beside the root ("halt" or "restart") tells whoever started ikernel which end it
      // was; RB_PANIC, a userspace panic, writes none, and so ends as a failure would. Nothing
      // is synced first: the guest's files are the host's, written through.
      const uint32_t howto = static_cast<uint32_t>(a[0]);
      constexpr uint32_t kHalt = 0x8, kPanic = 0x800;  // RB_HALT, RB_PANIC (<sys/reboot.h>)
      const int32_t pid = proc::self_pid();
      char who[300];
      char exe[256] = "";
      proc::path_of(pid, exe, sizeof exe);
      snprintf(who, sizeof who, "ikernel: reboot(%#x) from pid %d (%s)", howto, pid, exe);
      if (proc::cred().euid != 0) {
        logf("%s: not root, EPERM", who);
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      if (!proc::begin_shutdown()) {
        logf("%s: the system is ending already, EBUSY", who);
        *out = Sys::fail(d::EBUSY_);
        return true;
      }
      if (howto & kPanic) {
        // The message is the guest's pointer: read a byte at a time, up to where it ends or
        // is not mapped, so a bad one costs the message and not this call (the shutdown has
        // begun: a fault here would leave every later reboot answered EBUSY).
        char said[201] = "";
        for (size_t i = 0; a[1] && i + 1 < sizeof said; ++i)
          if (!copy_in(&said[i], a[1] + i, 1) || !said[i]) break;
        said[sizeof said - 1] = 0;
        logf("%s: userspace panic: %s", who, said);
      } else {
        const char* how = howto & kHalt ? "halt" : "restart";
        logf("%s: %s", who, how);
        std::string marker(path::root());  // beside the root: the app's files directory
        const size_t slash = marker.find_last_of('/');
        marker.resize(slash == std::string::npos ? 0 : slash + 1);
        marker += "ikernel.reboot";
        if (FILE* f = fopen(marker.c_str(), "w")) {
          fprintf(f, "%s\n", how);
          fclose(f);
        } else {
          logf("ikernel: cannot write %s: %s", marker.c_str(), strerror(errno));
        }
      }
      proc::end_system();
    }
    case B_memorystatus_control: {
      // (command, pid, flags, buffer, buffersize)
      uint32_t cmd = static_cast<uint32_t>(a[0]);
      switch (cmd) {
        case 1:   // GET_PRIORITY_LIST: no entries
        case 3:   // GET_SNAPSHOT
          *out = Sys::ok(0);
          return true;
        case 2:   // SET_PRIORITY_PROPERTIES
        default:
          ILOG(kTrap, "  memorystatus_control cmd %u pid %d", cmd, static_cast<int>(a[1]));
          *out = Sys::ok(0);
          return true;
      }
    }
    case B_memorystatus_get_level:
      if (a[0]) {
        int32_t lvl = proc::memorystatus_level();
        if (!copy_out(a[0], &lvl, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
      }
      *out = Sys::ok();
      return true;
    case B_proc_rlimit_control:
    case B_process_policy:
    case B_proc_uuid_policy:
    case B_usrctl:
    case B_ledger:
    case B_vfs_purge:
    case B_sfi_ctl:
    case B_sfi_pidctl:
    case B_system_override:
    case B_telemetry:
    case B_log_data:
    case B_debug_syscall_reject:
    case B_debug_syscall_reject_config:
    case B_coalition_ledger:
    case B_objc_bp_assist_cfg_np:
    case B_pid_shutdown_sockets:
      *out = Sys::ok(0);
      return true;
    case B_auditon: {
      // (cmd, data, length)
      const int32_t cmd = static_cast<int32_t>(a[0]);
      const uint32_t len = static_cast<uint32_t>(a[2]);
      if (cmd == 32 /*A_GETSINFO_ADDR*/) {
        if (!a[1] || len < 48) { *out = Sys::fail(d::EINVAL_); return true; }
        int32_t req = 0;
        if (!copy_in(&req, a[1] + 36, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        auto* t = audit_table();
        shm::Hold h(t->lock);
        auto* s = audit_find_locked(t, req ? req : proc::asid());
        if (!s) { *out = Sys::fail(d::EINVAL_); return true; }
        if (!audit_write_addr(*s, a[1], len)) { *out = Sys::fail(d::EFAULT_); return true; }
        *out = Sys::ok(0);
        return true;
      }
      if (cmd == 39 /*A_GETSFLAGS*/) {
        if (!a[1] || len < 8) { *out = Sys::fail(d::EINVAL_); return true; }
        auto* t = audit_table();
        shm::Hold h(t->lock);
        auto* s = audit_find_locked(t, proc::asid());
        uint64_t fl = s ? s->flags : 0;
        if (!copy_out(a[1], &fl, 8)) { *out = Sys::fail(d::EFAULT_); return true; }
        *out = Sys::ok(0);
        return true;
      }
      if (cmd == 40 /*A_SETSFLAGS*/) {
        if (!a[1] || len < 8) { *out = Sys::fail(d::EINVAL_); return true; }
        uint64_t fl = 0;
        if (!copy_in(&fl, a[1], 8)) { *out = Sys::fail(d::EFAULT_); return true; }
        auto* t = audit_table();
        shm::Hold h(t->lock);
        auto* s = audit_alloc_locked(t, proc::asid());
        if (s) s->flags = fl;
        *out = Sys::ok(0);
        return true;
      }
      if (cmd == 28 /*A_GETPINFO_ADDR*/) {
        if (!a[1] || len < 44) { *out = Sys::fail(d::EINVAL_); return true; }
        int32_t pid = 0;
        if (!copy_in(&pid, a[1], 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        int32_t id = proc::asid_of_pid(pid);
        auto* t = audit_table();
        shm::Hold h(t->lock);
        auto* s = audit_find_locked(t, id);
        if (!s) { *out = Sys::fail(d::EINVAL_); return true; }
        if (!audit_write_addr(*s, a[1] + 4, len - 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        *out = Sys::ok(0);
        return true;
      }
      *out = Sys::ok(0);
      return true;
    }
    case B_setaudit_addr: {
      if (!a[0] || a[1] < 48) { *out = Sys::fail(d::EINVAL_); return true; }
      uint8_t src[48];
      if (!copy_in(src, a[0], sizeof src)) { *out = Sys::fail(d::EFAULT_); return true; }
      int32_t auid = -1, req_asid = 0;
      uint32_t ms = 0, mf = 0;
      uint64_t flags = 0;
      memcpy(&auid, src + 0, 4);
      memcpy(&ms, src + 4, 4);
      memcpy(&mf, src + 8, 4);
      memcpy(&req_asid, src + 36, 4);
      memcpy(&flags, src + 40, 8);
      auto* t = audit_table();
      int32_t new_asid = 0;
      {
        shm::Hold h(t->lock);
        if (req_asid == -1 /*AU_ASSIGN_ASID*/) new_asid = t->next_asid++;
        else if (req_asid == 0) new_asid = proc::asid();
        else new_asid = req_asid;
        auto* s = audit_alloc_locked(t, new_asid);
        if (!s) { *out = Sys::fail(d::ENOMEM_); return true; }
        s->auid = auid;
        s->mask_s = ms;
        s->mask_f = mf;
        memcpy(s->termid, src + 12, 24);
        s->flags = flags;
      }
      proc::set_asid(new_asid);
      *out = Sys::ok(0);
      return true;
    }
    case B_identitysvc:
      // KAUTH_EXTLOOKUP_REGISTER (0) / RESULT (1): succeed; WORKER (2): block idle
      // waiting for kernel identity requests (none are generated here).
      if (a[0] == 2) {
        uint32_t never = 0;
        syscall(SYS_futex, &never, 128 /*FUTEX_WAIT_PRIVATE*/, 0, nullptr);
        *out = Sys::fail(d::EINTR_);
      } else {
        *out = Sys::ok(0);
      }
      return true;
    case B_audit_session_join: {
      uint64_t asid = 0;
      if (ipc::kobject_of(static_cast<uint32_t>(a[0]), &asid) == mig::Kobj::kAuditSession && asid) {
        proc::set_asid(static_cast<int32_t>(asid));
        *out = Sys::ok(asid);
      } else {
        *out = Sys::ok(static_cast<uint64_t>(proc::asid()));
      }
      return true;
    }
    case B_work_interval_ctl: {
      // (operation, id, arg, len). Work intervals tell the scheduler about deadlines;
      // nothing is scheduled by them here. They exist as objects: a joinable one is a
      // port (libdispatch's workgroups are made of it and refuse a null one) that
      // remembers the flags it was created with.
      const uint32_t op = static_cast<uint32_t>(a[0]);
      struct CreateParams { uint64_t id; uint32_t port, flags; };
      switch (op) {
        case 4: {  // CREATE2: struct work_interval_create_params, in/out
          if (!a[2] || a[3] < sizeof(CreateParams)) { *out = Sys::fail(d::EINVAL_); return true; }
          CreateParams p;
          if (!copy_in(&p, a[2], sizeof p)) { *out = Sys::fail(d::EFAULT_); return true; }
          static std::atomic<uint32_t> next{1};
          p.id = static_cast<uint64_t>(getpid()) << 32 | next.fetch_add(1);
          p.port = (p.flags & 0x1 /*JOINABLE*/) ? ipc::kobject_port(mig::Kobj::kWorkInterval, p.flags) : 0;
          *out = copy_out(a[2], &p, sizeof p) ? Sys::ok(0) : Sys::fail(d::EFAULT_);
          return true;
        }
        case 9: {  // GET_FLAGS: id is the port's name
          uint64_t flags = 0;
          if (!a[2] || a[3] < sizeof(CreateParams) ||
              ipc::kobject_of(static_cast<uint32_t>(a[1]), &flags) != mig::Kobj::kWorkInterval) {
            *out = Sys::fail(d::EINVAL_);
            return true;
          }
          CreateParams p{0, static_cast<uint32_t>(a[1]), static_cast<uint32_t>(flags)};
          *out = copy_out(a[2], &p, sizeof p) ? Sys::ok(0) : Sys::fail(d::EFAULT_);
          return true;
        }
        case 1: *out = Sys::fail(d::ENOTSUP_); return true;  // CREATE: removed from XNU
        default:  // DESTROY, NOTIFY, JOIN, SET_NAME, SET_WORKLOAD_ID (its parameters stay as given)
          *out = Sys::ok(0);
          return true;
      }
    }
    case B_iopolicysys: {
      // (cmd, struct _iopol_param_t* {iop_scope, iop_iotype, iop_policy}):
      // IOPOL_CMD_GET 1, IOPOL_CMD_SET 2.
      // Scope: IOPOL_SCOPE_PROCESS 0, IOPOL_SCOPE_THREAD 1, IOPOL_SCOPE_DARWIN_BG 2.
      static std::atomic<int32_t> g_iopol[3][32]{};
      thread_local int32_t t_iopol[32]{};
      if (!a[1]) { *out = Sys::fail(d::EFAULT_); return true; }
      int32_t p[3];
      if (!copy_in(p, a[1], sizeof p)) { *out = Sys::fail(d::EFAULT_); return true; }
      int32_t scope = p[0], type = p[1], policy = p[2];
      if (scope < 0 || scope > 2 || type < 0 || type >= 32) { *out = Sys::fail(d::EINVAL_); return true; }
      if (a[0] == 2) {
        if (scope == 1) t_iopol[type] = policy;
        else g_iopol[scope][type].store(policy, std::memory_order_relaxed);
      } else if (a[0] == 1) {
        int32_t v = scope == 1 ? t_iopol[type] : g_iopol[scope][type].load(std::memory_order_relaxed);
        if (!copy_out(a[1] + 8, &v, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
      } else {
        *out = Sys::fail(d::EINVAL_);
        return true;
      }
      *out = Sys::ok(0);
      return true;
    }
    case B_coalition: {
      // (operation, uint64_t* cid, flags): CREATE 1 returns a new id
      if (a[0] == 1 && a[1]) {
        uint64_t id = g_next_coalition.fetch_add(1);
        if (!copy_out(a[1], &id, 8)) { *out = Sys::fail(d::EFAULT_); return true; }
      }
      *out = Sys::ok(0);
      return true;
    }
    case B_coalition_info:
      *out = Sys::fail(d::ENOTSUP_);
      return true;
    case B_persona:
      *out = persona_call(a);
      return true;
    case B_fileport_makeport:
      *out = fileport_makeport(static_cast<int>(a[0]), a[1]);
      return true;
    case B_fileport_makefd:
      *out = fileport_makefd(static_cast<uint32_t>(a[0]));
      return true;
    case B_csrctl:
      // Real XNU with SIP enabled: GET_ACTIVE_CONFIG (1) reports config=0 (all protections
      // active); CHECK (0) and all other ops return EPERM.
      if (a[0] == 1 /*CSR_SYSCALL_GET_ACTIVE_CONFIG*/ && a[1] && a[2] >= 4) {
        uint32_t cfg = 0;
        *out = copy_out(a[1], &cfg, 4) ? Sys::ok(0) : Sys::fail(d::EFAULT_);
      } else {
        *out = Sys::fail(d::EPERM_);  // all protections on
      }
      return true;
    case B_audit_session_self:
      *out = Sys::ok(ipc::kobject_port(mig::Kobj::kAuditSession, static_cast<uint64_t>(proc::asid())));
      return true;
    case B_audit_session_port: {
      if (!a[1]) { *out = Sys::fail(d::EFAULT_); return true; }
      int32_t req = static_cast<int32_t>(a[0]);
      uint64_t asid = (req > 0) ? static_cast<uint64_t>(req) : static_cast<uint64_t>(proc::asid());
      uint32_t port = ipc::kobject_port(mig::Kobj::kAuditSession, asid);
      *out = copy_out(a[1], &port, 4) ? Sys::ok(0) : Sys::fail(d::EFAULT_);
      return true;
    }
    case B_getaudit_addr:
      if (a[0] && a[1]) {
        // Zeroed first, which also says whether the guest can be written there (EFAULT).
        if (!zero_out(a[0], a[1])) { *out = Sys::fail(d::EFAULT_); return true; }
        auto* t = audit_table();
        shm::Hold h(t->lock);
        auto* s = audit_find_locked(t, proc::asid());
        if (s) {
          if (!audit_write_addr(*s, a[0], a[1])) { *out = Sys::fail(d::EFAULT_); return true; }
        } else if (a[1] >= 40) {
          int32_t id = proc::asid();
          if (!copy_out(a[0] + 36, &id, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        }
      }
      *out = Sys::ok();
      return true;
    case B_kas_info:
      *out = Sys::fail(d::ENOTSUP_);
      return true;
    case B_stack_snapshot_with_config:
    case B_microstackshot:
    case B_grab_pgo_data:
      *out = Sys::fail(d::ENOTSUP_);
      return true;
    case B_thread_selfusage:
      *out = Sys::ok(0);
      return true;
    case B_thread_selfcounts:
      *out = a[1] && a[2] && !zero_out(a[1], a[2]) ? Sys::fail(d::EFAULT_) : Sys::ok();
      return true;
    case B_os_fault_with_payload:
      logf("ikernel: os_fault_with_payload ns %llu code %#llx: %s", (unsigned long long)a[0],
           (unsigned long long)a[1], a[4] ? reinterpret_cast<const char*>(a[4]) : "");
      *out = Sys::ok();
      return true;
    case B_gethostuuid: {
      // (uuid_t, timespec*): the platform UUID (IOPlatformUUID)
      static const uint8_t kUuid[16] = {0x6B, 0x0E, 0x3C, 0x9A, 0x1D, 0x27, 0x4F, 0x2A,
                                        0x9C, 0x11, 0xD2, 0x7A, 0x00, 0x00, 0x00, 0x01};
      *out = copy_out(a[0], kUuid, 16) ? Sys::ok() : Sys::fail(d::EFAULT_);
      return true;
    }
    case B_getrusage:
      *out = a[1] && !zero_out(a[1], 144) ? Sys::fail(d::EFAULT_) : Sys::ok();
      return true;
    case B_setrlimit:
      *out = Sys::ok();
      return true;
    case B_sigpending:
      *out = a[0] && !zero_out(a[0], 4) ? Sys::fail(d::EFAULT_) : Sys::ok();
      return true;
    case B_task_read_for_pid:
    case B_task_inspect_for_pid:
      *out = Sys::fail(d::EPERM_);
      return true;
    default:
      return false;
  }
}

}  // namespace idroid::trap
