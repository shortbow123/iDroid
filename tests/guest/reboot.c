// SPDX-License-Identifier: GPL-3.0-or-later

// reboot(2) is root's (XNU's suser check): a caller that is not gets EPERM and the system
// goes on. Root's call is not tried here: it would end the system the test runs in.
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/kauth.h>
#include <sys/wait.h>
#include <unistd.h>

#define HALT 0x8  // RB_HALT (<sys/reboot.h>)

int main(void) {
  assert(geteuid() == 0);

  // A thread that has taken another identity acts as that one.
  assert(pthread_setugid_np(33, 33) == 0);
  errno = 0;
  assert(reboot(HALT) == -1 && errno == EPERM);
  assert(pthread_setugid_np(KAUTH_UID_NONE, KAUTH_GID_NONE) == 0);

  // So does a process that is no longer root.
  pid_t pid = fork();
  if (pid == 0) {
    if (setuid(501) != 0) _exit(2);
    errno = 0;
    _exit(reboot(0) == -1 && errno == EPERM ? 0 : 1);
  }
  int st = 0;
  assert(pid > 0 && waitpid(pid, &st, 0) == pid);
  assert(WIFEXITED(st) && WEXITSTATUS(st) == 0);
  puts("done");
}
