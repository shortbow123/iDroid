// SPDX-License-Identifier: GPL-3.0-or-later

// Name lookups through the DNS-SD socket, /var/run/mDNSResponder, as on a booted system.
// Where nothing answers there (a test's ikernel has no launchd), the DNS bridge (guest/dns,
// built into build/guest by scripts/build-guest.sh) is started on it for the test; beside a
// running system (IDROID_TARGET=app) that system's own is asked. The path cannot be another:
// libsystem_dnssd reads DNSSD_UDS_PATH only in a process that issetugid() is true of. The
// bridge answers names under "localhost" itself, so no network is needed.
#include <arpa/inet.h>
#include <dns_sd.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

#define SOCKET_PATH "/var/run/mDNSResponder"
#define NAME "idroid-test.localhost"

static pid_t bridge = -1;

static int fail(const char* what) {
  int status = 0;
  printf("%s (errno %d)\n", what, errno);
  if (bridge > 0 && waitpid(bridge, &status, WNOHANG) == bridge) printf("the DNS bridge ended, status %#x\n", status);
  else if (bridge > 0) kill(bridge, SIGKILL);
  puts("FAILED");
  return 1;
}

// A lookup that never ends is a failure, not a test that never ends.
static void* watchdog(void* unused) {
  (void)unused;
  sleep(90);
  fail("timed out");
  _exit(1);
}

struct Answers {
  int v4, v6, none, other;
};

static void count(struct Answers* a, DNSServiceErrorType error, int family, const void* address) {
  static const uint8_t v4[4] = {127, 0, 0, 1};
  if (error == kDNSServiceErr_NoSuchRecord) a->none++;
  else if (!error && address && family == AF_INET && !memcmp(address, v4, 4)) a->v4++;
  else if (!error && address && family == AF_INET6 && IN6_IS_ADDR_LOOPBACK((const struct in6_addr*)address)) a->v6++;
  else a->other++;
}

static void on_address(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error,
                       const char* hostname, const struct sockaddr* address, uint32_t ttl, void* context) {
  (void)ref, (void)flags, (void)interface, (void)hostname, (void)ttl;
  const void* bytes = NULL;
  if (address && address->sa_family == AF_INET) bytes = &((const struct sockaddr_in*)address)->sin_addr;
  if (address && address->sa_family == AF_INET6) bytes = &((const struct sockaddr_in6*)address)->sin6_addr;
  count(context, error, address ? address->sa_family : 0, bytes);
}

static void on_record(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error,
                      const char* fullname, uint16_t type, uint16_t class, uint16_t length, const void* data,
                      uint32_t ttl, void* context) {
  (void)ref, (void)flags, (void)interface, (void)fullname, (void)class, (void)ttl;
  int family = type == kDNSServiceType_A && length == 4 ? AF_INET : type == kDNSServiceType_AAAA && length == 16 ? AF_INET6 : 0;
  count(context, error, family, data);
}

// Takes what the daemon sends until the operations have `wanted` answers between
// them, or two seconds pass without any.
static void pump(DNSServiceRef ref, struct Answers** all, int operations, int wanted) {
  for (;;) {
    int have = 0;
    for (int i = 0; i < operations; ++i) have += all[i]->v4 + all[i]->v6 + all[i]->none + all[i]->other;
    struct pollfd p = {DNSServiceRefSockFD(ref), POLLIN, 0};
    if (have >= wanted || poll(&p, 1, 2000) != 1 || DNSServiceProcessResult(ref) != kDNSServiceErr_NoError) return;
  }
}

// getaddrinfo, the way most programs look a name up: Libinfo asks on a shared connection.
static int resolve(const char* name, int family, char* text, size_t size) {
  struct addrinfo hints = {.ai_family = family, .ai_socktype = SOCK_STREAM};
  struct addrinfo* found = NULL;
  int error = getaddrinfo(name, "80", &hints, &found);
  if (error) return error;
  const void* bytes = found->ai_family == AF_INET ? (const void*)&((struct sockaddr_in*)found->ai_addr)->sin_addr
                                                  : (const void*)&((struct sockaddr_in6*)found->ai_addr)->sin6_addr;
  if (!inet_ntop(found->ai_family, bytes, text, (socklen_t)size)) text[0] = 0;
  freeaddrinfo(found);
  return 0;
}

// Whether a daemon takes connections on the socket (a file a system left is none).
static int served(void) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX, .sun_path = SOCKET_PATH};
  addr.sun_len = SUN_LEN(&addr);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  int ok = fd >= 0 && connect(fd, (struct sockaddr*)&addr, addr.sun_len) == 0;
  close(fd);
  return ok;
}

int main(void) {
  pthread_t thread;
  pthread_create(&thread, NULL, watchdog, NULL);
  if (!served()) {
    mkdir("/var/run", 0755);
    char* args[] = {"/usr/local/bin/idroid-dns", "--socket", SOCKET_PATH, NULL};
    if (posix_spawn(&bridge, args[0], NULL, NULL, args, environ)) return fail("cannot start the DNS bridge");
    for (int i = 0; i < 100 && !served(); ++i) usleep(50000);
    if (!served()) return fail("the DNS bridge takes no connections");
  }
  printf("the socket's daemon: %s\n", bridge > 0 ? "started here" : "the system's");

  // A connection of one request: which daemon this is.
  uint32_t version = 0, size = sizeof version;
  DNSServiceErrorType e = DNSServiceGetProperty(kDNSServiceProperty_DaemonVersion, &version, &size);
  printf("daemon version %u (error %d)\n", version, e);
  if (e != kDNSServiceErr_NoError || !version) return fail("no daemon version");

  // A connection of one operation: both families' addresses of a name.
  struct Answers both = {0};
  DNSServiceRef ref = NULL;
  if (DNSServiceGetAddrInfo(&ref, kDNSServiceFlagsReturnIntermediates, 0, 0, NAME, on_address, &both) != kDNSServiceErr_NoError)
    return fail("DNSServiceGetAddrInfo");
  pump(ref, (struct Answers*[]){&both}, 1, 2);
  DNSServiceRefDeallocate(ref);
  printf("addresses: %d IPv4, %d IPv6, %d none, %d other\n", both.v4, both.v6, both.none, both.other);
  if (both.v4 != 1 || both.v6 != 1 || both.none || both.other) return fail("DNSServiceGetAddrInfo's answers");

  // A shared connection: operations side by side, each with a socket of its own for its
  // error code, sent along with the request. One is ended before its answer is taken.
  DNSServiceRef shared = NULL;
  if (DNSServiceCreateConnection(&shared) != kDNSServiceErr_NoError) return fail("DNSServiceCreateConnection");
  struct Answers a = {0}, aaaa = {0}, text = {0}, ended = {0};
  DNSServiceRef ra = shared, r6 = shared, rt = shared, re = shared;
  const DNSServiceFlags flags = kDNSServiceFlagsShareConnection | kDNSServiceFlagsReturnIntermediates;
  if (DNSServiceQueryRecord(&re, flags, 0, NAME, kDNSServiceType_A, kDNSServiceClass_IN, on_record, &ended) ||
      DNSServiceQueryRecord(&ra, flags, 0, NAME, kDNSServiceType_A, kDNSServiceClass_IN, on_record, &a) ||
      DNSServiceQueryRecord(&r6, flags, 0, NAME ".", kDNSServiceType_AAAA, kDNSServiceClass_IN, on_record, &aaaa) ||
      DNSServiceQueryRecord(&rt, flags, 0, NAME, kDNSServiceType_TXT, kDNSServiceClass_IN, on_record, &text))
    return fail("DNSServiceQueryRecord");
  DNSServiceRefDeallocate(re);
  pump(shared, (struct Answers*[]){&a, &aaaa, &text}, 3, 3);
  printf("records: A %d, AAAA %d, TXT none %d\n", a.v4, aaaa.v6, text.none);
  if (a.v4 != 1 || a.v6 || a.other || aaaa.v6 != 1 || aaaa.other || text.none != 1 || text.other || ended.v4 || ended.other)
    return fail("DNSServiceQueryRecord's answers");
  DNSServiceRefDeallocate(shared);

  char found[64] = "";
  int error = resolve(NAME, AF_INET, found, sizeof found);
  printf("getaddrinfo IPv4: %s\n", error ? gai_strerror(error) : found);
  if (error || strcmp(found, "127.0.0.1")) return fail("getaddrinfo, IPv4");
  error = resolve(NAME, AF_INET6, found, sizeof found);
  printf("getaddrinfo IPv6: %s\n", error ? gai_strerror(error) : found);
  if (error || strcmp(found, "::1")) return fail("getaddrinfo, IPv6");
  // A name nothing has (RFC 6761): the lookup ends, with no address.
  error = resolve("idroid-test.invalid", AF_INET, found, sizeof found);
  printf("getaddrinfo, no such name: %s\n", error ? gai_strerror(error) : found);
  if (!error) return fail("getaddrinfo found a name that cannot be");

  if (bridge > 0) {
    int status = 0;
    kill(bridge, SIGTERM);
    waitpid(bridge, &status, 0);
    unlink(SOCKET_PATH);
  }
  puts("done");
  return 0;
}
