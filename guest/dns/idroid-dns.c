// SPDX-License-Identifier: GPL-3.0-or-later

// DNS-SD getaddrinfo requests from Network.framework. The Android resolver uses
// the active network's DNS settings, including Private DNS.
//
// Also DNS-SD's local socket, /var/run/mDNSResponder (tiann/iDroid#210): libinfo's
// getaddrinfo, gethostbyname and the like, and DNSServiceGetAddrInfo/QueryRecord callers,
// ask there, not over com.apple.dnssd.service. Without it they answered EAI_NONAME for every
// host while NSURLSession worked. Served here: record queries and address lookups of unicast
// names, on their own connections or on ones shared by several requests. A records come from
// the Android resolver; every other type has none. The rest (Bonjour, names under local.)
// goes on to mDNSResponder, which launchd gives a socket of its own. The wire format is
// DNS-SD's documented IPC (dns_sd.h's client library).
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>
#include <xpc/xpc.h>

static void serve_local_socket(void);

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static void answer(xpc_connection_t peer, xpc_object_t request);

int main(void) {
  xpc_connection_t listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
      xpc_type_t type = xpc_get_type(request);
      if (type == XPC_TYPE_DICTIONARY) answer(peer, request);
      else if (type == XPC_TYPE_ERROR) xpc_connection_cancel(peer);
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(listener);
  serve_local_socket();
  dispatch_main();
}

static void add_record(xpc_object_t results, const char* name, int type, const void* addr) {
  xpc_object_t rr = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(rr, "flags", 2);
  xpc_dictionary_set_uint64(rr, "rclass", 1);
  xpc_dictionary_set_uint64(rr, "interface_index", 0);
  xpc_dictionary_set_int64(rr, "error", addr ? 0 : -65554);
  xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", addr ? 4 : 0);
  xpc_dictionary_set_uint64(rr, "rtype", type);
  xpc_dictionary_set_string(rr, "rname", name);
  xpc_dictionary_set_uint64(rr, "rprotocol", 1);
  xpc_array_append_value(results, rr);
  xpc_release(rr);
}

struct LookupQuery {
  char host[256];
  char name[256];
  size_t host_len;
  uint64_t req_id;
  int want_svcb;
};

static void answer(xpc_connection_t peer, xpc_object_t request) {
  const char* command = xpc_dictionary_get_string(request, "command");
  xpc_object_t params = xpc_dictionary_get_value(request, "params");
  const char* host = params && xpc_get_type(params) == XPC_TYPE_DICTIONARY ?
      xpc_dictionary_get_string(params, "hostname") : NULL;
  size_t host_len = host ? strlen(host) : 0;
  int lookup = command && !strcmp(command, "getaddrinfo") && host_len && host_len <= 254;
  xpc_object_t reply = xpc_dictionary_create_reply(request);
  if (reply) {
    xpc_dictionary_set_int64(reply, "error", lookup || (command && !strcmp(command, "stop")) ? 0 : -65544);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
  if (!lookup) return;
  // Run the blocking Android resolver query concurrently so one slow lookup does not
  // head-of-line block other DNS requests on the same XPC connection.
  struct LookupQuery q;
  memcpy(q.host, host, host_len + 1);
  snprintf(q.name, sizeof q.name, "%s%s", q.host, q.host[host_len - 1] == '.' ? "" : ".");
  q.host_len = host_len;
  q.req_id = xpc_dictionary_get_uint64(request, "id");
  q.want_svcb = xpc_dictionary_get_value(params, "service_scheme") != NULL;
  xpc_retain(peer);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    uint32_t addresses[16] = {0};
    size_t len = sizeof addresses;
    if (sysctlbyname("net.idroid.resolve4", addresses, &len, (void*)q.host, q.host_len) || len < 4)
      len = 0;
    xpc_object_t results = xpc_array_create(NULL, 0);
    if (q.want_svcb) add_record(results, q.name, 65, NULL);
    add_record(results, q.name, 28, NULL);
    if (!len) add_record(results, q.name, 1, NULL);
    for (size_t i = 0; i < len / 4; ++i) add_record(results, q.name, 1, &addresses[i]);
    xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(event, "id", q.req_id);
    xpc_dictionary_set_value(event, "results", results);
    xpc_connection_send_message(peer, event);
    xpc_release(results);
    xpc_release(event);
    xpc_release(peer);
  });
}

// --- DNS-SD's local socket ---

enum {
  kIpcVersion = 1,
  kOpConnection = 1,
  kOpQuery = 8,
  kOpAddrInfo = 15,
  kOpConnectionDelegate = 19,  // a shared connection, on behalf of another process
  kOpCancel = 63,
  kReplyQuery = 68,
  kReplyAddrInfo = 72,
  kErrNoError = 0,
  kErrBadParam = -65540,
  kErrNoSuchRecord = -65554,
  kErrServiceNotRunning = -65563,
  kFlagAdd = 0x2,
  kFlagReturnIntermediates = 0x1000,
  kProtocolIPv4 = 1,
  kProtocolIPv6 = 2,
  kTtl = 60,
};

// mDNSResponder's own socket (fwprep's launchd.go): what is not answered here goes there.
static const char kFirmwarePath[] = "/var/run/mDNSResponder.firmware";

// The 28-byte header: version, length of what follows, IPC flags, operation and record index
// in network order; the client's context (echoed in replies) as it comes.
struct Header {
  uint32_t version, datalen, ipc_flags, op;
  uint8_t context[8];
  uint32_t reg_index;
};
_Static_assert(sizeof(struct Header) == 28, "DNS-SD IPC header");

struct Conn {
  int fd;
  int up;  // the connection to mDNSResponder, once a request went there; -1 before
  int framed;  // its replies are relayed a message at a time (a shared connection)
  pthread_t relay;
  pthread_mutex_t write_lock;
  atomic_int refs;
};

static void conn_release(struct Conn* c) {
  if (atomic_fetch_sub(&c->refs, 1) != 1) return;
  close(c->fd);
  pthread_mutex_destroy(&c->write_lock);
  free(c);
}

// A client that went away is a failed send, not SIGPIPE (as mDNSResponder's own sockets).
static void no_sigpipe(int fd) {
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
}

// Reads n bytes; a descriptor passed with them (a request's error socket) goes to *passed.
static int read_with_rights(int fd, void* buf, size_t n, int* passed) {
  size_t got = 0;
  while (got < n) {
    struct iovec v = {(char*)buf + got, n - got};
    union { struct cmsghdr h; char b[CMSG_SPACE(4 * sizeof(int))]; } cb;
    struct msghdr m = {0};
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = cb.b;
    m.msg_controllen = sizeof cb.b;
    ssize_t r = recvmsg(fd, &m, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return -1;
    got += (size_t)r;
    for (struct cmsghdr* c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
      if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
      int* fds = (int*)CMSG_DATA(c);
      size_t k = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (size_t i = 0; i < k; ++i) {
        if (*passed < 0) *passed = fds[i];
        else close(fds[i]);
      }
    }
  }
  return 0;
}

static int read_all(int fd, void* buf, size_t n) {
  int passed = -1;
  int r = read_with_rights(fd, buf, n, &passed);
  if (passed >= 0) close(passed);
  return r;
}

static int write_all(int fd, const void* buf, size_t n) {
  size_t put = 0;
  while (put < n) {
    ssize_t w = send(fd, (const char*)buf + put, n - put, 0);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return -1;
    put += (size_t)w;
  }
  return 0;
}

// The request's result code, on its error socket (or on the connection, under its lock).
static void send_status(struct Conn* c, int errsd, int32_t err) {
  uint32_t v = htonl((uint32_t)err);
  if (errsd != c->fd) {
    no_sigpipe(errsd);
    write_all(errsd, &v, sizeof v);
    return;
  }
  pthread_mutex_lock(&c->write_lock);
  write_all(c->fd, &v, sizeof v);
  pthread_mutex_unlock(&c->write_lock);
}

// A request as the client sent it, to mDNSResponder: its error socket goes with the last
// byte, which mDNSResponder reads with the descriptor (it reads the header without).
static int forward(int up, const struct Header* h, const uint8_t* data, uint32_t len, int passed) {
  if (write_all(up, h, sizeof *h)) return -1;
  if (passed < 0 || !len) return len ? write_all(up, data, len) : 0;
  if (len > 1 && write_all(up, data, len - 1)) return -1;
  struct iovec v = {(void*)(data + len - 1), 1};
  union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } cb;
  memset(&cb, 0, sizeof cb);
  struct msghdr m = {0};
  m.msg_iov = &v;
  m.msg_iovlen = 1;
  m.msg_control = cb.b;
  m.msg_controllen = CMSG_LEN(sizeof(int));
  struct cmsghdr* c = CMSG_FIRSTHDR(&m);
  c->cmsg_len = CMSG_LEN(sizeof(int));
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  memcpy(CMSG_DATA(c), &passed, sizeof passed);
  ssize_t r;
  do r = sendmsg(up, &m, 0);
  while (r < 0 && errno == EINTR);
  return r == 1 ? 0 : -1;
}

// mDNSResponder's replies, to the client: as a stream where the connection is all its
// (its result code comes first, then replies), a message at a time where answers from here
// go on the same connection. When mDNSResponder goes, so does the connection, as it would.
static void* relay_replies(void* arg) {
  struct Conn* c = arg;
  uint8_t* buf = malloc(65536 + sizeof(struct Header));
  while (buf) {
    size_t n;
    if (c->framed) {
      struct Header h;
      if (read_all(c->up, &h, sizeof h)) break;
      uint32_t len = ntohl(h.datalen);
      if (len > 65536 || (len && read_all(c->up, buf + sizeof h, len))) break;
      memcpy(buf, &h, sizeof h);
      n = sizeof h + len;
    } else {
      ssize_t r = recv(c->up, buf, 65536, 0);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) break;
      n = (size_t)r;
    }
    pthread_mutex_lock(&c->write_lock);
    int failed = write_all(c->fd, buf, n);
    pthread_mutex_unlock(&c->write_lock);
    if (failed) break;
  }
  free(buf);
  shutdown(c->fd, SHUT_RDWR);
  return NULL;
}

// Connects the client's connection to mDNSResponder. A shared connection gets one of its own
// there (the client's connection request was answered here), whose replies come a message at
// a time.
static int open_upstream(struct Conn* c, int shared) {
  if (c->up >= 0) return 0;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  no_sigpipe(fd);
  struct sockaddr_un a = {0};
  a.sun_len = sizeof a;
  a.sun_family = AF_UNIX;
  strlcpy(a.sun_path, kFirmwarePath, sizeof a.sun_path);
  int32_t status = 0;
  if (connect(fd, (struct sockaddr*)&a, sizeof a)) {
    close(fd);
    return -1;
  }
  if (shared) {
    struct Header h = {htonl(kIpcVersion), 0, 0, htonl(kOpConnection), {0}, 0};
    if (write_all(fd, &h, sizeof h) || read_all(fd, &status, sizeof status) || status) {
      close(fd);
      return -1;
    }
  }
  c->up = fd;
  c->framed = shared;
  if (pthread_create(&c->relay, NULL, relay_replies, c)) {
    close(fd);
    c->up = -1;
    return -1;
  }
  return 0;
}

struct Writer { uint8_t buf[8192]; size_t len; };  // 18 answers of at most 310 bytes
static void put32(struct Writer* w, uint32_t v) { v = htonl(v); memcpy(w->buf + w->len, &v, 4); w->len += 4; }
static void put16(struct Writer* w, uint16_t v) { v = htons(v); memcpy(w->buf + w->len, &v, 2); w->len += 2; }
static void putstr(struct Writer* w, const char* s) { size_t n = strlen(s) + 1; memcpy(w->buf + w->len, s, n); w->len += n; }
static void putbytes(struct Writer* w, const void* p, size_t n) { if (n) memcpy(w->buf + w->len, p, n); w->len += n; }

// One answer (a record, or err with none): flags, interface, error, name, type, class,
// data, TTL, after the header. A negative answer is an added record too, as mDNSResponder's.
// Several go in one write, so that the client sees that more are coming.
static void add_answer(struct Writer* w, uint32_t op, const uint8_t context[8], int32_t err,
                       const char* name, uint16_t type, const void* rdata, uint16_t rdlen) {
  size_t at = w->len;
  w->len += sizeof(struct Header);
  put32(w, kFlagAdd);
  put32(w, 0);
  put32(w, (uint32_t)err);
  putstr(w, name);
  put16(w, type);
  put16(w, 1);  // IN
  put16(w, rdlen);
  putbytes(w, rdata, rdlen);
  put32(w, kTtl);
  struct Header h = {htonl(kIpcVersion), htonl((uint32_t)(w->len - at - sizeof h)), 0, htonl(op), {0}, 0};
  memcpy(h.context, context, 8);
  memcpy(w->buf + at, &h, sizeof h);
}

struct Lookup {
  struct Conn* conn;
  uint32_t op;
  uint8_t context[8];
  char name[256];  // with its final dot
  size_t host_len;
  uint32_t flags;
  uint16_t type;  // a query's record type; 0 for an address lookup
  uint32_t protocols;  // an address lookup's: 1 IPv4, 2 IPv6, 3 or 0 both
};

// A records come from the Android resolver, IPv4 only. A name it has no address for is
// told only to a client that asked for such answers (kDNSServiceFlagsReturnIntermediates;
// libinfo does), as mDNSResponder does; one that did not waits as it would there. Every
// other type is answered at once with none, as mDNSResponder answers a question it
// suppresses (AAAA where the system has no IPv6). An address lookup for either family
// (protocols 0) asks for A alone, as on a system with IPv4 only: an AAAA error after the
// addresses would end some callers' lookups as failed.
static void* run_lookup(void* arg) {
  struct Lookup* q = arg;
  struct Writer* w = calloc(1, sizeof *w);
  if (!w) {
    conn_release(q->conn);
    free(q);
    return NULL;
  }
  uint32_t addresses[16] = {0};
  size_t len = 0;
  int want_a = q->op == kOpQuery ? q->type == 1 : (q->protocols & kProtocolIPv4) || !q->protocols;
  int want_aaaa = q->op == kOpQuery ? q->type == 28 : (q->protocols & kProtocolIPv6) != 0;
  if (want_a) {
    len = sizeof addresses;
    char host[256];
    memcpy(host, q->name, q->host_len);
    host[q->host_len] = 0;
    if (sysctlbyname("net.idroid.resolve4", addresses, &len, host, q->host_len) || len < 4) len = 0;
  }
  uint32_t reply = q->op == kOpQuery ? kReplyQuery : kReplyAddrInfo;
  size_t n = len / 4;
  for (size_t i = 0; i < n; ++i)
    add_answer(w, reply, q->context, kErrNoError, q->name, 1, &addresses[i], 4);
  if (want_a && !n && (q->flags & kFlagReturnIntermediates))
    add_answer(w, reply, q->context, kErrNoSuchRecord, q->name, 1, NULL, 0);
  if (want_aaaa) add_answer(w, reply, q->context, kErrNoSuchRecord, q->name, 28, NULL, 0);
  if (!want_a && !want_aaaa) add_answer(w, reply, q->context, kErrNoSuchRecord, q->name, q->type, NULL, 0);
  if (w->len) {
    pthread_mutex_lock(&q->conn->write_lock);
    write_all(q->conn->fd, w->buf, w->len);
    pthread_mutex_unlock(&q->conn->write_lock);
  }
  free(w);
  conn_release(q->conn);
  free(q);
  return NULL;
}

static uint32_t get32(const uint8_t** p, const uint8_t* end, int* bad) {
  if (end - *p < 4) { *bad = 1; return 0; }
  uint32_t v;
  memcpy(&v, *p, 4);
  *p += 4;
  return ntohl(v);
}
static uint16_t get16(const uint8_t** p, const uint8_t* end, int* bad) {
  if (end - *p < 2) { *bad = 1; return 0; }
  uint16_t v;
  memcpy(&v, *p, 2);
  *p += 2;
  return ntohs(v);
}
static const char* getstr(const uint8_t** p, const uint8_t* end, int* bad) {
  const uint8_t* z = memchr(*p, 0, (size_t)(end - *p));
  if (!z) { *bad = 1; return ""; }
  const char* s = (const char*)*p;
  *p = z + 1;
  return s;
}

// Multicast DNS's domain, which is mDNSResponder's to answer.
static int multicast_name(const char* name, size_t len) {
  while (len && name[len - 1] == '.') len--;
  return (len == 5 || (len > 5 && name[len - 6] == '.')) && !strncasecmp(name + len - 5, "local", 5);
}

// One client connection: requests in turn, answers from threads of their own. Record
// queries and address lookups of unicast names are answered here; everything else (Bonjour's
// browsing, registering and resolving, names under local.) goes to mDNSResponder: the whole
// connection where that is its first request, the request alone on a shared connection.
static void* serve_conn(void* arg) {
  struct Conn* c = arg;
  int shared = 0;  // a connection request came: later requests carry their own error sockets
  int tunnel = 0;  // the connection is mDNSResponder's
  uint8_t* data = malloc(65536);
  for (; data;) {
    struct Header h;
    int passed = -1;
    if (read_with_rights(c->fd, &h, sizeof h, &passed)) break;
    uint32_t version = ntohl(h.version), datalen = ntohl(h.datalen), op = ntohl(h.op);
    if (version != kIpcVersion || datalen > 65536 ||
        (datalen && read_with_rights(c->fd, data, datalen, &passed))) {
      if (passed >= 0) close(passed);
      break;
    }
    int errsd = passed >= 0 ? passed : c->fd;
    if (tunnel) {
      int failed = forward(c->up, &h, data, datalen, passed);
      if (passed >= 0) close(passed);
      if (failed) break;
      continue;
    }
    if (op == kOpCancel) {  // answers from here are sent at once: nothing is left to stop
      if (c->up >= 0) forward(c->up, &h, data, datalen, -1);
      if (passed >= 0) close(passed);
      continue;
    }
    if ((op == kOpConnection || op == kOpConnectionDelegate) && !shared && c->up < 0) {
      shared = 1;
      send_status(c, errsd, kErrNoError);
      if (passed >= 0) close(passed);
      continue;
    }
    const uint8_t* p = data, *end = data + datalen;
    int bad = 0;
    if (shared) getstr(&p, end, &bad);  // the error socket's old path: empty
    struct Lookup q = {0};
    q.op = op;
    memcpy(q.context, h.context, 8);
    const char* name = "";
    if (op == kOpQuery) {
      q.flags = get32(&p, end, &bad);
      get32(&p, end, &bad);  // interface
      name = getstr(&p, end, &bad);
      q.type = get16(&p, end, &bad);
      get16(&p, end, &bad);  // class
    } else if (op == kOpAddrInfo) {
      q.flags = get32(&p, end, &bad);
      get32(&p, end, &bad);  // interface
      q.protocols = get32(&p, end, &bad) & 3;
      name = getstr(&p, end, &bad);
    }
    if ((op != kOpQuery && op != kOpAddrInfo) || (!bad && multicast_name(name, strlen(name)))) {
      if (open_upstream(c, shared) || forward(c->up, &h, data, datalen, passed)) {
        send_status(c, errsd, kErrServiceNotRunning);
        if (passed >= 0) close(passed);
        if (!shared) break;
        continue;
      }
      if (passed >= 0) close(passed);
      tunnel = !shared;
      continue;
    }
    q.host_len = strlen(name);
    while (q.host_len && name[q.host_len - 1] == '.') q.host_len--;
    int32_t status = bad || !q.host_len || q.host_len > 253 ? kErrBadParam : kErrNoError;
    send_status(c, errsd, status);
    if (passed >= 0) close(passed);
    if (status) continue;
    snprintf(q.name, sizeof q.name, "%.*s.", (int)q.host_len, name);
    struct Lookup* job = malloc(sizeof *job);
    if (!job) continue;
    *job = q;
    job->conn = c;
    atomic_fetch_add(&c->refs, 1);
    pthread_t t;
    if (pthread_create(&t, NULL, run_lookup, job) == 0) {
      pthread_detach(t);
    } else {
      conn_release(c);
      free(job);
    }
  }
  free(data);
  shutdown(c->fd, SHUT_RD);
  if (c->up >= 0) {
    shutdown(c->up, SHUT_RDWR);
    pthread_join(c->relay, NULL);
    close(c->up);
  }
  conn_release(c);
  return NULL;
}

static void* accept_loop(void* arg) {
  int listener = (int)(intptr_t)arg;
  for (;;) {
    int fd = accept(listener, NULL, NULL);
    if (fd < 0) {
      if (errno == EINTR || errno == ECONNABORTED) continue;
      fprintf(stderr, "idroid-dns: accept: %s\n", strerror(errno));
      sleep(1);
      continue;
    }
    no_sigpipe(fd);
    struct Conn* c = calloc(1, sizeof *c);
    if (!c) { close(fd); continue; }
    c->fd = fd;
    c->up = -1;
    pthread_mutex_init(&c->write_lock, NULL);
    atomic_init(&c->refs, 1);
    pthread_t t;
    if (pthread_create(&t, NULL, serve_conn, c) == 0) pthread_detach(t);
    else conn_release(c);
  }
  return NULL;
}

// The socket where launchd has none to hand over: bound here, over a file a former run left
// (one that nothing answers on), never over a live one.
static int bind_own(void) {
  struct sockaddr_un a = {0};
  a.sun_len = sizeof a;
  a.sun_family = AF_UNIX;
  strlcpy(a.sun_path, "/var/run/mDNSResponder", sizeof a.sun_path);
  for (int attempt = 0; attempt < 2; ++attempt) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) break;
    if (!bind(fd, (struct sockaddr*)&a, sizeof a) && !listen(fd, 64)) return fd;
    int e = errno;
    close(fd);
    if (e != EADDRINUSE || attempt) break;
    int probe = socket(AF_UNIX, SOCK_STREAM, 0);
    int live = probe >= 0 && !connect(probe, (struct sockaddr*)&a, sizeof a);
    if (probe >= 0) close(probe);
    if (live) {
      errno = EADDRINUSE;
      break;
    }
    unlink(a.sun_path);
  }
  fprintf(stderr, "idroid-dns: no local socket: %s\n", strerror(errno));
  return -1;
}

// launchd makes the socket for this job (its "Listeners", fwprep's launchd.go) and hands it
// over here, as it does to mDNSResponder.
static void serve_local_socket(void) {
  signal(SIGPIPE, SIG_IGN);
  int (*activate)(const char*, int**, size_t*) =
      (int (*)(const char*, int**, size_t*))dlsym(RTLD_DEFAULT, "launch_activate_socket");
  int* fds = NULL;
  size_t count = 0;
  if (!activate || activate("Listeners", &fds, &count) || !count) {
    free(fds);
    fds = malloc(sizeof *fds);
    count = 0;
    if (fds && (fds[0] = bind_own()) >= 0) count = 1;
  }
  for (size_t i = 0; i < count; ++i) {
    pthread_t t;
    if (pthread_create(&t, NULL, accept_loop, (void*)(intptr_t)fds[i]) == 0) pthread_detach(t);
  }
  free(fds);
}
