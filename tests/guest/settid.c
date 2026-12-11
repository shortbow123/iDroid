// SPDX-License-Identifier: GPL-3.0-or-later

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <sys/kauth.h>
#include <unistd.h>

int main(void) {
  // gettid (pthread_getugid_np): a thread with no identity of its own has none to give,
  // and writes neither pointer, whatever they are (#465: an app passed 0xa4).
  uid_t uid = 7;
  gid_t gid = 7;
  assert(pthread_getugid_np(&uid, &gid) == -1 && errno == ESRCH && uid == 7 && gid == 7);
  assert(pthread_getugid_np((uid_t*)0xa4, (gid_t*)0x138) == -1 && errno == ESRCH);

  assert(geteuid() == 0);
  assert(pthread_setugid_np(33, 33) == 0);
  assert(geteuid() == 33 && getegid() == 33);
  assert(pthread_getugid_np(&uid, &gid) == 0 && uid == 33 && gid == 33);
  // A bad address is EFAULT here (XNU's suword failure would restart the call for good).
  assert(pthread_getugid_np((uid_t*)0xa4, &gid) == -1 && errno == EFAULT);

  assert(pthread_setugid_np(34, 34) == -1 && errno == EPERM);
  assert(geteuid() == 33 && getegid() == 33);
  assert(pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE) == 0);
  assert(geteuid() == 0 && getegid() == 0);

  assert(pthread_setugid_np(33, 33) == 0);
  assert(pthread_setugid_np(KAUTH_UID_NONE, 33) == 0);
  assert(geteuid() == 0 && getegid() == 0);
  assert(pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE) == -1 && errno == EPERM);

  assert(setuid(33) == 0 && geteuid() == 33);
  assert(pthread_setugid_np(34, 34) == -1 && errno == EPERM);
  puts("done");
}
