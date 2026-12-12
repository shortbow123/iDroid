// SPDX-License-Identifier: GPL-3.0-or-later

// What the installer checks of an app's main executable before it installs the app: that it
// has 64-bit ARM code (a thin arm64 Mach-O, or an arm64 slice of a fat file, 32- or 64-bit
// fat header) and that the App Store did not encrypt it (LC_ENCRYPTION_INFO_64 with a
// cryptid). Only the headers and load commands are read, with pread: an app's executable can
// be hundreds of megabytes, and reading it whole only to look at its first pages is what can
// fail on a phone short of memory.
//
// Interface references (constants and file record layouts only): Apple's mach-o/loader.h and
// mach-o/fat.h.
#ifndef IDROID_EXE_CHECK_H
#define IDROID_EXE_CHECK_H

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ExeCheckResult {
  EXE_CHECK_OK = 0,
  EXE_CHECK_TOO_SHORT,  // fewer bytes than a Mach-O header: not a program at all
  EXE_CHECK_NO_ARM64,   // a file, but no 64-bit ARM code in it
  EXE_CHECK_CUT_SHORT,  // its headers or load commands run past the end of the file
  EXE_CHECK_ENCRYPTED,  // the App Store's encryption (FairPlay)
  EXE_CHECK_READ_ERROR, // reading failed: errno says why
};

#define EXE_CHECK_MH_MAGIC_64 0xFEEDFACFu
#define EXE_CHECK_FAT_MAGIC 0xCAFEBABEu     // big-endian on disk
#define EXE_CHECK_FAT_MAGIC_64 0xCAFEBABFu  // big-endian on disk
#define EXE_CHECK_CPU_TYPE_ARM64 0x0100000Cu
#define EXE_CHECK_LC_ENCRYPTION_INFO_64 0x2Cu
#define EXE_CHECK_MH_HEADER_SIZE 32u
#define EXE_CHECK_MAX_SLICES 64u
#define EXE_CHECK_MAX_CMDS (16u << 20)  // load commands larger than this are not a real app's

static inline uint32_t exe_check_le32(const uint8_t* p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint32_t exe_check_be32(const uint8_t* p) {
  return (uint32_t)p[3] | (uint32_t)p[2] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 24;
}
static inline uint64_t exe_check_be64(const uint8_t* p) {
  return (uint64_t)exe_check_be32(p) << 32 | exe_check_be32(p + 4);
}

// Reads len bytes at off. 1: read; 0: the file ends first; -1: error (errno).
static inline int exe_check_pread(int fd, void* buf, size_t len, uint64_t off) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = pread(fd, (uint8_t*)buf + done, len - done, (off_t)(off + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (n == 0) return 0;
    done += (size_t)n;
  }
  return 1;
}

// One thin arm64 Mach-O at `at`, its load commands within `limit` (the slice's end).
static inline enum ExeCheckResult exe_check_slice(int fd, uint64_t at, uint64_t limit) {
  uint8_t mh[EXE_CHECK_MH_HEADER_SIZE];
  if (at > limit || limit - at < sizeof mh) return EXE_CHECK_CUT_SHORT;
  int r = exe_check_pread(fd, mh, sizeof mh, at);
  if (r < 0) return EXE_CHECK_READ_ERROR;
  if (r == 0) return EXE_CHECK_CUT_SHORT;
  if (exe_check_le32(mh) != EXE_CHECK_MH_MAGIC_64 || exe_check_le32(mh + 4) != EXE_CHECK_CPU_TYPE_ARM64)
    return EXE_CHECK_NO_ARM64;
  uint32_t ncmds = exe_check_le32(mh + 16), sizeofcmds = exe_check_le32(mh + 20);
  if (sizeofcmds > EXE_CHECK_MAX_CMDS || sizeofcmds > limit - at - sizeof mh) return EXE_CHECK_CUT_SHORT;
  if (sizeofcmds == 0) return EXE_CHECK_OK;
  uint8_t* cmds = (uint8_t*)malloc(sizeofcmds);
  if (!cmds) {
    errno = ENOMEM;
    return EXE_CHECK_READ_ERROR;
  }
  r = exe_check_pread(fd, cmds, sizeofcmds, at + sizeof mh);
  enum ExeCheckResult result = r < 0 ? EXE_CHECK_READ_ERROR : r == 0 ? EXE_CHECK_CUT_SHORT : EXE_CHECK_OK;
  // Each command is read only inside the command table (as #470 does in the kernel).
  uint32_t off = 0;
  for (uint32_t i = 0; result == EXE_CHECK_OK && i < ncmds && sizeofcmds - off >= 8; ++i) {
    uint32_t cmd = exe_check_le32(cmds + off), size = exe_check_le32(cmds + off + 4);
    if (size < 8 || size > sizeofcmds - off) break;
    // encryption_info_command_64: cmd, cmdsize, cryptoff, cryptsize, cryptid, pad
    if (cmd == EXE_CHECK_LC_ENCRYPTION_INFO_64 && size >= 20 && exe_check_le32(cmds + off + 16) != 0)
      result = EXE_CHECK_ENCRYPTED;
    off += size;
  }
  free(cmds);
  return result;
}

// Checks the executable open at fd, `size` bytes long.
static inline enum ExeCheckResult exe_check_fd(int fd, uint64_t size) {
  if (size < EXE_CHECK_MH_HEADER_SIZE) return EXE_CHECK_TOO_SHORT;
  uint8_t head[8];
  int r = exe_check_pread(fd, head, sizeof head, 0);
  if (r < 0) return EXE_CHECK_READ_ERROR;
  if (r == 0) return EXE_CHECK_TOO_SHORT;  // shrank under us
  uint32_t fat = exe_check_be32(head);
  if (fat != EXE_CHECK_FAT_MAGIC && fat != EXE_CHECK_FAT_MAGIC_64) return exe_check_slice(fd, 0, size);
  // fat_arch: cputype, cpusubtype, offset, size, align (5 x 4 bytes); fat_arch_64: cputype,
  // cpusubtype, offset (8), size (8), align, reserved (32 bytes). Both big-endian.
  uint32_t n = exe_check_be32(head + 4);
  size_t each = fat == EXE_CHECK_FAT_MAGIC_64 ? 32 : 20;
  if (n > EXE_CHECK_MAX_SLICES) n = EXE_CHECK_MAX_SLICES;
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint8_t a[32];
    r = exe_check_pread(fd, a, each, 8 + (uint64_t)i * each);
    if (r < 0) return EXE_CHECK_READ_ERROR;
    if (r == 0) return EXE_CHECK_CUT_SHORT;
    if (exe_check_be32(a) != EXE_CHECK_CPU_TYPE_ARM64) continue;
    uint64_t off = each == 32 ? exe_check_be64(a + 8) : exe_check_be32(a + 8);
    uint64_t len = each == 32 ? exe_check_be64(a + 16) : exe_check_be32(a + 12);
    if (off > size || len > size - off) return EXE_CHECK_CUT_SHORT;
    enum ExeCheckResult s = exe_check_slice(fd, off, off + len);
    if (s != EXE_CHECK_OK) return s;
    any = true;
  }
  return any ? EXE_CHECK_OK : EXE_CHECK_NO_ARM64;
}

#ifdef __cplusplus
}
#endif

#endif  // IDROID_EXE_CHECK_H
