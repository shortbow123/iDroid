// SPDX-License-Identifier: GPL-3.0-or-later

// Loopback needs no external network. Pass a port to also fetch a local HTTP test page.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/ucred.h>
#include <sys/un.h>
#include <unistd.h>

enum { ip_out_if = 0x25e0 };  // Darwin private IP_OUT_IF

static int datagram(struct sockaddr* addr);
static int sockopts_and_close_reuse(void);
static int listener(void);
static int local_stream(void);
static int local_datagram(void);
static int interfaces(void);
static int http(int port);

int main(int argc, char** argv) {
  struct sockaddr_in v4 = {.sin_len = sizeof v4, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  struct sockaddr_in6 v6 = {.sin6_len = sizeof v6, .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT};
  int bad = datagram((struct sockaddr*)&v4) | datagram((struct sockaddr*)&v6) | sockopts_and_close_reuse() |
            listener() | local_stream() | local_datagram() | interfaces();
  if (argc == 2) bad |= http(atoi(argv[1]));
  puts(bad ? "FAILED" : "done");
  return bad;
}

static int sockopts_and_close_reuse(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return 1;
  // Dirty padding in Darwin struct timeval must not fail setsockopt(SO_RCVTIMEO) on Linux.
  struct timeval tv;
  memset(&tv, 0xaa, sizeof tv);
  tv.tv_sec = 1;
  tv.tv_usec = 250000;
  if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0) return 1;
  struct timeval got = {0, 0};
  socklen_t len = sizeof got;
  // (Linux keeps the timeout in ticks, rounded up: 252 ms at 250 Hz.)
  if (getsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &got, &len) != 0 || len != sizeof got ||
      got.tv_sec != 1 || got.tv_usec < 250000 || got.tv_usec >= 260000) return 1;
  int nosig = 0;
  len = sizeof nosig;
  if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof nosig) != 0 ||
      getsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, &len) != 0 || nosig != 1) return 1;
  // Closing an fd with a registered knote must drop it so a reused fd never fires the old knote.
  int kq = kqueue();
  if (kq < 0) return 1;
  struct kevent64_s ev = {.ident = (uint64_t)fd, .filter = EVFILT_WRITE, .flags = EV_ADD, .udata = 0xdeadbeef};
  if (kevent64(kq, &ev, 1, NULL, 0, 0, NULL) != 0) return 1;
  close(fd);
  if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &nosig, &len) == 0 || errno != EBADF) return 1;
  int reused = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (reused < 0) return 1;
  struct timespec zero = {0, 50000000};
  int n = kevent64(kq, NULL, 0, &ev, 1, 0, &zero);
  close(reused);
  close(kq);
  if (n != 0) return 1;
  return 0;
}

// A listening socket takes a connection from this device: readable once one waits, and the
// connection has the listener's O_NONBLOCK and the peer's address in Darwin's layout.
static int listener(void) {
  int ls = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY)};
  socklen_t size = sizeof addr;
  if (ls < 0 || fcntl(ls, F_SETFL, O_NONBLOCK) || bind(ls, (struct sockaddr*)&addr, size) || listen(ls, 4) ||
      getsockname(ls, (struct sockaddr*)&addr, &size)) { perror("listen"); return 1; }
  struct sockaddr_storage from;
  socklen_t len = sizeof from;
  if (accept(ls, (struct sockaddr*)&from, &len) != -1 || errno != EWOULDBLOCK) { perror("accept, nothing waiting"); return 1; }
  int kq = kqueue();
  struct kevent64_s ev = {.ident = ls, .filter = EVFILT_READ, .flags = EV_ADD};
  struct timespec none = {0, 50000000}, wait = {3, 0};
  if (kevent64(kq, &ev, 1, &ev, 1, 0, &none) != 0) { printf("TCP listen: readable with nothing waiting\n"); return 1; }
  int c = socket(AF_INET, SOCK_STREAM, 0);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (c < 0 || connect(c, (struct sockaddr*)&addr, sizeof addr)) { perror("connect"); return 1; }
  if (kevent64(kq, NULL, 0, &ev, 1, 0, &wait) != 1 || ev.filter != EVFILT_READ || ev.data < 1) {
    printf("TCP listen: not readable with a connection waiting\n");
    return 1;
  }
  len = sizeof from;
  int s = accept(ls, (struct sockaddr*)&from, &len);
  struct sockaddr_in* peer = (struct sockaddr_in*)&from;
  if (s < 0 || len != sizeof *peer || peer->sin_len != sizeof *peer || peer->sin_family != AF_INET ||
      peer->sin_addr.s_addr != htonl(INADDR_LOOPBACK) || !(fcntl(s, F_GETFL) & O_NONBLOCK)) {
    printf("TCP listen: accept %d len %u family %u\n", s, len, peer->sin_family);
    return 1;
  }
  char buf[8];
  struct pollfd p = {s, POLLIN, 0};
  int bad = write(c, "ping", 4) != 4 || poll(&p, 1, 2000) != 1 || read(s, buf, sizeof buf) != 4 || memcmp(buf, "ping", 4);
  printf("TCP listen: %s\n", bad ? "failed" : "ok");
  close(s);
  close(c);
  close(ls);
  close(kq);
  return bad;
}

static int datagram(struct sockaddr* addr) {
  int fd = socket(addr->sa_family, SOCK_DGRAM, IPPROTO_UDP);
  socklen_t size = addr->sa_len;
  if (fd < 0 || bind(fd, addr, size) || getsockname(fd, addr, &size)) { perror("bind"); return 1; }
  if (addr->sa_family == AF_INET) {
    int index = -1, tos = 0x20, actual = 0;
    socklen_t n = sizeof index;
    if (getsockopt(fd, IPPROTO_IP, ip_out_if, &index, &n) || index ||
        setsockopt(fd, IPPROTO_IP, IP_TOS, &tos, sizeof tos) ||
        getsockopt(fd, IPPROTO_IP, IP_TOS, &actual, &n) || actual != tos) return 1;
  }
  char buf[16];
  struct sockaddr_storage from;
  socklen_t len = sizeof from;
  struct pollfd p = {fd, POLLIN, 0};
  int bad = sendto(fd, "ping", 4, 0, addr, size) != 4 || poll(&p, 1, 2000) != 1 ||
            recvfrom(fd, buf, sizeof buf, 0, (struct sockaddr*)&from, &len) != 4 ||
            memcmp(buf, "ping", 4) || len != size || memcmp(&from, addr, len);
  printf("UDP family %u: %s\n", addr->sa_family, bad ? "failed" : "ok");
  close(fd);
  return bad;
}

static int http(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_port = htons(port),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  sa_endpoints_t ep = {.sae_dstaddr = (struct sockaddr*)&addr, .sae_dstaddrlen = sizeof addr};
  if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK)) return 1;
  // Network.framework registers the private EVFILT_SOCK before connecting.
  enum { sock_filter = -13, connected = 0x800, disconnected = 0x1000 };
  int kq = kqueue();
  struct kevent64_s ev = {.ident = fd, .filter = sock_filter, .flags = EV_ADD | EV_ONESHOT,
                          .fflags = connected | disconnected};
  if (kevent64(kq, &ev, 1, NULL, 0, 0, NULL)) return 1;
  if (connectx(fd, &ep, 0, 0, NULL, 0, NULL, NULL) && errno != EINPROGRESS) { perror("connectx"); return 1; }
  struct timespec timeout = {3, 0};
  struct kevent64_s read_event = {.ident = fd, .filter = EVFILT_READ, .flags = EV_ADD};
  if (kevent64(kq, &read_event, 1, &ev, 1, 0, &timeout) != 1 ||
      ev.filter != sock_filter || ev.fflags != connected) return 1;
  int error = -1;
  socklen_t len = sizeof error;
  struct pollfd p = {fd, POLLOUT, 0};
  if (poll(&p, 1, 3000) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) return 1;
  int index = 0;
  if (getsockopt(fd, IPPROTO_IP, ip_out_if, &index, &len) || len != sizeof index || index != 4) return 1;
  const char request[] = "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n";
  struct iovec parts[] = {{(void*)request, 4}, {(void*)(request + 4), sizeof request - 5}};
  struct msghdr msg = {.msg_iov = parts, .msg_iovlen = 2};
  if (sendmsg(fd, &msg, 0) != sizeof request - 1) return 1;
  char response[256] = {0};
  p.events = POLLIN;
  if (kevent64(kq, NULL, 0, &ev, 1, 0, &timeout) != 1 || ev.filter != EVFILT_READ) return 1;
  close(kq);
  size_t used = 0;
  while (used < 12) {
    if (poll(&p, 1, 3000) != 1) return 1;
    struct iovec dst = {response + used, sizeof response - 1 - used};
    struct msghdr reply = {.msg_iov = &dst, .msg_iovlen = 1};
    ssize_t n = recvmsg(fd, &reply, 0);
    if (n <= 0) return 1;
    used += n;
  }
  printf("HTTP: %.12s\n", response);
  close(fd);
  return strncmp(response, "HTTP/", 5) || strncmp(response + 9, "200", 3);
}

// (Longer, under the root's own path, than what the host takes for a socket's name.)
#define LOCAL_NAME "/tmp/idroid-network-test-with-a-name-long-enough-for-any-root.sock"

static socklen_t local_address(struct sockaddr_un* addr, const char* path) {
  memset(addr, 0, sizeof *addr);
  addr->sun_family = AF_UNIX;
  strlcpy(addr->sun_path, path, sizeof addr->sun_path);
  addr->sun_len = SUN_LEN(addr);
  return addr->sun_len;
}

// A Unix-domain socket bound to a path: a socket in the file system, which a second one
// connects to by that name. Each end learns the other's name and process, and a descriptor
// crosses with a message (how launchd's sockets, the DNS-SD socket and their clients work).
static int local_stream(void) {
  struct sockaddr_un addr, got;
  socklen_t size = local_address(&addr, LOCAL_NAME), len = sizeof got;
  struct stat st = {0};
  unlink(LOCAL_NAME);
  int ls = socket(AF_UNIX, SOCK_STREAM, 0);
  if (ls < 0 || bind(ls, (struct sockaddr*)&addr, size) || listen(ls, 4)) { perror("local listen"); return 1; }
  memset(&got, 0xaa, sizeof got);
  if (lstat(LOCAL_NAME, &st) || !S_ISSOCK(st.st_mode) || getsockname(ls, (struct sockaddr*)&got, &len) ||
      got.sun_family != AF_UNIX || len < size || strncmp(got.sun_path, LOCAL_NAME, sizeof LOCAL_NAME - 1)) {
    printf("local: bound name, mode %o len %u family %u\n", st.st_mode, len, got.sun_family);
    return 1;
  }
  if (bind(socket(AF_UNIX, SOCK_STREAM, 0), (struct sockaddr*)&addr, size) != -1 || errno != EADDRINUSE) {
    perror("local: a second bind to the name");
    return 1;
  }
  int c = socket(AF_UNIX, SOCK_STREAM, 0);
  struct sockaddr_un nowhere;
  socklen_t nowhere_size = local_address(&nowhere, "/tmp/idroid-network-test-nothing-here.sock");
  if (c < 0 || connect(c, (struct sockaddr*)&nowhere, nowhere_size) != -1 || errno != ENOENT) {
    perror("local: connect to no socket");
    return 1;
  }
  if (connect(c, (struct sockaddr*)&addr, size)) { perror("local connect"); return 1; }
  len = sizeof got;
  int s = accept(ls, (struct sockaddr*)&got, &len);
  if (s < 0 || got.sun_family != AF_UNIX) { printf("local: accept %d family %u\n", s, got.sun_family); return 1; }
  len = sizeof got;
  memset(&got, 0xaa, sizeof got);
  if (getpeername(c, (struct sockaddr*)&got, &len) || got.sun_family != AF_UNIX ||
      strncmp(got.sun_path, LOCAL_NAME, sizeof LOCAL_NAME - 1)) {
    printf("local: peer name, len %u family %u\n", len, got.sun_family);
    return 1;
  }
  pid_t pid = -1;
  len = sizeof pid;
  if (getsockopt(s, SOL_LOCAL, LOCAL_PEERPID, &pid, &len) || pid != getpid()) {
    printf("local: peer pid %d, errno %d\n", pid, errno);
    return 1;
  }
  struct xucred cred;
  len = sizeof cred;
  if (getsockopt(s, SOL_LOCAL, LOCAL_PEERCRED, &cred, &len) || cred.cr_version != XUCRED_VERSION ||
      cred.cr_uid != geteuid()) {
    printf("local: peer credentials, errno %d\n", errno);
    return 1;
  }
  // A pipe's reading end, sent along with a byte: what is written to the pipe is read from
  // the descriptor that arrives.
  int fds[2];
  if (pipe(fds)) return 1;
  union { struct cmsghdr header; char bytes[CMSG_SPACE(sizeof(int))]; } control;
  memset(&control, 0, sizeof control);
  control.header.cmsg_len = CMSG_LEN(sizeof(int));
  control.header.cmsg_level = SOL_SOCKET;
  control.header.cmsg_type = SCM_RIGHTS;
  memcpy(CMSG_DATA(&control.header), &fds[0], sizeof(int));
  char byte = 'x', text[8] = {0};
  struct iovec part = {&byte, 1};
  struct msghdr msg = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control.bytes,
                       .msg_controllen = sizeof control.bytes};
  if (sendmsg(c, &msg, 0) != 1) { perror("local: send a descriptor"); return 1; }
  memset(&control, 0, sizeof control);
  byte = 0;
  msg.msg_controllen = sizeof control.bytes;
  struct pollfd p = {s, POLLIN, 0};
  if (poll(&p, 1, 2000) != 1 || recvmsg(s, &msg, 0) != 1 || byte != 'x') { perror("local: receive"); return 1; }
  struct cmsghdr* cm = CMSG_FIRSTHDR(&msg);
  int arrived = -1;
  if (!cm || cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS || cm->cmsg_len != CMSG_LEN(sizeof(int)) ||
      (msg.msg_flags & MSG_CTRUNC)) {
    printf("local: no descriptor arrived (control %u, flags %#x)\n", (unsigned)msg.msg_controllen, msg.msg_flags);
    return 1;
  }
  memcpy(&arrived, CMSG_DATA(cm), sizeof(int));
  int bad = arrived < 0 || arrived == fds[0] || write(fds[1], "pipe", 4) != 4 || read(arrived, text, sizeof text) != 4 ||
            memcmp(text, "pipe", 4);
  // The reply the other way, and the end of the connection.
  bad = bad || write(s, "pong", 4) != 4 || read(c, text, sizeof text) != 4 || memcmp(text, "pong", 4);
  close(s);
  p.fd = c;
  bad = bad || poll(&p, 1, 2000) != 1 || read(c, text, sizeof text) != 0;
  printf("local stream: %s\n", bad ? "failed" : "ok");
  close(arrived);
  close(fds[0]);
  close(fds[1]);
  close(c);
  close(ls);
  unlink(LOCAL_NAME);
  return bad;
}

static int local_datagram(void) {
  const char* name = "/tmp/idroid-network-test-datagrams.sock";
  struct sockaddr_un addr;
  socklen_t size = local_address(&addr, name);
  unlink(name);
  int to = socket(AF_UNIX, SOCK_DGRAM, 0), from = socket(AF_UNIX, SOCK_DGRAM, 0);
  if (to < 0 || from < 0 || bind(to, (struct sockaddr*)&addr, size)) { perror("local datagram"); return 1; }
  char buf[8];
  struct pollfd p = {to, POLLIN, 0};
  int bad = sendto(from, "ping", 4, 0, (struct sockaddr*)&addr, size) != 4 || poll(&p, 1, 2000) != 1 ||
            recv(to, buf, sizeof buf, 0) != 4 || memcmp(buf, "ping", 4);
  // Datagrams nothing reads: the sender is told there is no room, and never made to wait.
  char block[1024] = {0};
  int sent = 0;
  errno = 0;
  while (!bad && sent < 100000 && sendto(from, block, sizeof block, 0, (struct sockaddr*)&addr, size) == sizeof block) ++sent;
  if (!bad && (sent == 100000 || errno != ENOBUFS)) {
    printf("local datagram: %d sent to a socket nothing reads, then errno %d\n", sent, errno);
    bad = 1;
  }
  printf("local datagram: %s\n", bad ? "failed" : "ok");
  close(to);
  close(from);
  unlink(name);
  return bad;
}

// The interfaces a device on Wi-Fi shows: the loopback, and en0 (index 4, the one the
// paths of Network.framework are on) with a link address, up. Its IPv4 address is there
// when the host has a route out.
static int interfaces(void) {
  struct ifaddrs* all = NULL;
  if (getifaddrs(&all)) { perror("getifaddrs"); return 1; }
  int lo_link = 0, lo_v4 = 0, en_link = 0, en_v4 = 0;
  for (struct ifaddrs* a = all; a; a = a->ifa_next) {
    if (!a->ifa_addr) continue;
    int lo = !strcmp(a->ifa_name, "lo0"), en = !strcmp(a->ifa_name, "en0"), family = a->ifa_addr->sa_family;
    if (family == AF_LINK) {
      struct sockaddr_dl* dl = (struct sockaddr_dl*)a->ifa_addr;
      if (lo && dl->sdl_index == 1 && (a->ifa_flags & IFF_LOOPBACK)) lo_link = 1;
      if (en && dl->sdl_index == 4 && dl->sdl_alen == 6 && (a->ifa_flags & IFF_UP) && !(a->ifa_flags & IFF_LOOPBACK)) en_link = 1;
    } else if (family == AF_INET) {
      struct sockaddr_in* in = (struct sockaddr_in*)a->ifa_addr;
      if (lo && in->sin_addr.s_addr == htonl(INADDR_LOOPBACK) && a->ifa_netmask) lo_v4 = 1;
      if (en && in->sin_addr.s_addr && a->ifa_netmask) en_v4 = 1;
    }
  }
  freeifaddrs(all);
  char name[IF_NAMESIZE] = "";
  struct ifreq request;
  memset(&request, 0, sizeof request);
  strlcpy(request.ifr_name, "en0", sizeof request.ifr_name);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  int bad = !lo_link || !lo_v4 || !en_link || if_nametoindex("lo0") != 1 || if_nametoindex("en0") != 4 ||
            !if_indextoname(4, name) || strcmp(name, "en0") || if_nametoindex("idroid9") != 0 ||
            ioctl(fd, SIOCGIFFLAGS, &request) || !(request.ifr_flags & IFF_UP);
  close(fd);
  if (bad) printf("interfaces: failed (lo0 link %d IPv4 %d, en0 link %d, name \"%s\")\n", lo_link, lo_v4, en_link, name);
  else printf("interfaces: ok (en0 %s an IPv4 address)\n", en_v4 ? "has" : "has not");
  return bad;
}
