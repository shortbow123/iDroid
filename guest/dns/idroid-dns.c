// SPDX-License-Identifier: GPL-3.0-or-later

// Name lookups, answered by Android's resolver (which uses the active network's DNS
// settings, including Private DNS) in mDNSResponder's place, on its two doors:
//  - DNS-SD getaddrinfo requests from Network.framework, on the Mach service
//    com.apple.dnssd.service;
//  - the DNS-SD socket /var/run/mDNSResponder, where libsystem_dnssd's clients ask: Libinfo's
//    getaddrinfo and gethostbyname among them (DNSServiceQueryRecord on a shared
//    connection), and whoever calls DNSServiceGetAddrInfo.
// launchd gives both to this job (tools/fwprep/launchd.go).
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");
// <launch.h>: the descriptors launchd made for this job's Sockets entry `name`.
extern int launch_activate_socket(const char* name, int** fds, size_t* count);

enum { type_a = 1, type_aaaa = 28, max_addresses = 16 };

static void answer(xpc_connection_t peer, xpc_object_t request);
static void serve_socket(int listener);
static int own_socket(const char* path);

// idroid-dns [--socket PATH]: with a path, only the DNS-SD socket, made there by itself (a
// test, outside launchd).
int main(int argc, char** argv) {
  if (argc == 3 && !strcmp(argv[1], "--socket")) {
    int fd = own_socket(argv[2]);
    if (fd < 0) return 1;
    serve_socket(fd);
    dispatch_main();
  }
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
  int* fds = NULL;
  size_t count = 0;
  if (launch_activate_socket("dev.idroid.dns.listeners", &fds, &count) == 0) {
    for (size_t i = 0; i < count; ++i) serve_socket(fds[i]);
    free(fds);
  }
  dispatch_main();
}

// The name without its last dot: "localhost" and what is under it (RFC 6761) is this
// device, and anything else is Android's to answer (IPv4). Returns how many addresses of
// `type` there are, four or sixteen bytes each in `out`.
static size_t lookup(const char* host, int type, uint8_t out[max_addresses][16]) {
  char name[256];
  size_t len = strlen(host);
  while (len && host[len - 1] == '.') --len;
  if (!len || len >= sizeof name) return 0;
  memcpy(name, host, len);
  name[len] = 0;
  if (!strcasecmp(name, "localhost") || (len > 10 && !strcasecmp(name + len - 10, ".localhost"))) {
    memset(out[0], 0, 16);
    if (type == type_a) out[0][0] = 127, out[0][3] = 1;
    else out[0][15] = 1;
    return 1;
  }
  if (type != type_a) return 0;
  uint32_t addresses[max_addresses] = {0};
  size_t size = sizeof addresses;
  if (sysctlbyname("net.idroid.resolve4", addresses, &size, name, len) || size < 4 || !addresses[0]) return 0;
  for (size_t i = 0; i < size / 4; ++i) memcpy(out[i], &addresses[i], 4);
  return size / 4;
}

// --- Network.framework's requests (XPC) ---

static void add_record(xpc_object_t results, const char* name, int type, const void* addr) {
  xpc_object_t rr = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(rr, "flags", 2);
  xpc_dictionary_set_uint64(rr, "rclass", 1);
  xpc_dictionary_set_uint64(rr, "interface_index", 0);
  xpc_dictionary_set_int64(rr, "error", addr ? 0 : -65554);
  xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", addr ? (type == type_aaaa ? 16 : 4) : 0);
  xpc_dictionary_set_uint64(rr, "rtype", type);
  xpc_dictionary_set_string(rr, "rname", name);
  xpc_dictionary_set_uint64(rr, "rprotocol", 1);
  xpc_array_append_value(results, rr);
  xpc_release(rr);
}

struct LookupQuery {
  char host[256];
  char name[256];
  uint64_t req_id;
  int want_svcb;
};

static void answer(xpc_connection_t peer, xpc_object_t request) {
  const char* command = xpc_dictionary_get_string(request, "command");
  xpc_object_t params = xpc_dictionary_get_value(request, "params");
  const char* host = params && xpc_get_type(params) == XPC_TYPE_DICTIONARY ?
      xpc_dictionary_get_string(params, "hostname") : NULL;
  size_t host_len = host ? strlen(host) : 0;
  int lookup_command = command && !strcmp(command, "getaddrinfo") && host_len && host_len <= 254;
  xpc_object_t reply = xpc_dictionary_create_reply(request);
  if (reply) {
    xpc_dictionary_set_int64(reply, "error", lookup_command || (command && !strcmp(command, "stop")) ? 0 : -65544);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
  if (!lookup_command) return;
  // Run the blocking Android resolver query concurrently so one slow lookup does not
  // head-of-line block other DNS requests on the same XPC connection.
  struct LookupQuery q;
  memcpy(q.host, host, host_len + 1);
  snprintf(q.name, sizeof q.name, "%s%s", q.host, q.host[host_len - 1] == '.' ? "" : ".");
  q.req_id = xpc_dictionary_get_uint64(request, "id");
  q.want_svcb = xpc_dictionary_get_value(params, "service_scheme") != NULL;
  xpc_retain(peer);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    uint8_t v4[max_addresses][16], v6[max_addresses][16];
    size_t n4 = lookup(q.host, type_a, v4), n6 = lookup(q.host, type_aaaa, v6);
    xpc_object_t results = xpc_array_create(NULL, 0);
    if (q.want_svcb) add_record(results, q.name, 65, NULL);
    if (!n6) add_record(results, q.name, type_aaaa, NULL);
    for (size_t i = 0; i < n6; ++i) add_record(results, q.name, type_aaaa, v6[i]);
    if (!n4) add_record(results, q.name, type_a, NULL);
    for (size_t i = 0; i < n4; ++i) add_record(results, q.name, type_a, v4[i]);
    xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(event, "id", q.req_id);
    xpc_dictionary_set_value(event, "results", results);
    xpc_connection_send_message(peer, event);
    xpc_release(results);
    xpc_release(event);
    xpc_release(peer);
  });
}

// --- The DNS-SD socket ---
//
// The protocol of mDNSResponder's dnssd_ipc.h (version 1), as libsystem_dnssd speaks it.
// Every message is a header of seven 32-bit words in network order (version, the length of
// the data after it, flags, operation, eight bytes of the client's own to tell its
// operations apart, a record index) and its data. The daemon answers a request with a
// 32-bit error code, and later with replies that carry the request's eight bytes.
//
// A connection has one operation, or is shared (its first request is connection_request):
// a request after a connection's first begins with an empty string and comes with a socket
// of its own for the error code, sent as SCM_RIGHTS along with the request's last byte
// (unless its flags say it wants no error code at all).
enum {
  ipc_version = 1,
  header_size = 28,
  max_data = 64 * 1024,
  // requests
  connection_request = 1,
  query_request = 8,
  getproperty_request = 13,
  addrinfo_request = 15,
  connection_delegate_request = 19,
  cancel_request = 63,
  // replies
  query_reply = 68,
  addrinfo_reply = 72,
  no_error_socket = 4,  // (header flags)
  // dns_sd.h
  flag_more_coming = 0x1,
  flag_add = 0x2,
  flag_return_intermediates = 0x1000,
  err_no_such_record = -65554,
  err_bad_param = -65540,
  err_unsupported = -65544,
  daemon_version = 31114045,  // the firmware's mDNSResponder-3111.40.45, as _DNS_SD_H has it
  answer_ttl = 60,
};

struct Operation {
  struct Operation* next;
  uint8_t context[8];
};

struct Client {
  int fd;
  int refs;      // the connection itself, and each lookup under way
  int closed;
  int requests;  // how many it has made
  dispatch_queue_t queue;
  dispatch_source_t source;
  struct Operation* operations;  // those not cancelled
  uint8_t header[header_size];
  size_t have_header;
  uint8_t* data;
  size_t data_len, have_data;
  int error_fd;  // received with the request under way, -1: none
};

static uint32_t get32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put32(uint8_t* p, uint32_t v) { p[0] = v >> 24, p[1] = v >> 16, p[2] = v >> 8, p[3] = v; }
static void put16(uint8_t* p, uint16_t v) { p[0] = v >> 8, p[1] = v; }

static void no_sigpipe(int fd) {
  int on = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
}

static int own_socket(const char* path) {
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  if (strlen(path) >= sizeof addr.sun_path) return -1;
  strcpy(addr.sun_path, path);
  addr.sun_len = SUN_LEN(&addr);
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  unlink(path);
  if (fd < 0 || bind(fd, (struct sockaddr*)&addr, addr.sun_len) || listen(fd, 16)) {
    perror(path);
    return -1;
  }
  return fd;
}

static void client_release(struct Client* c) {
  if (--c->refs) return;
  while (c->operations) {
    struct Operation* op = c->operations;
    c->operations = op->next;
    free(op);
  }
  free(c->data);
  dispatch_release(c->queue);
  free(c);
}

// (On the client's queue, as everything of a client's is.)
static void client_close(struct Client* c) {
  if (c->closed) return;
  c->closed = 1;
  dispatch_source_cancel(c->source);
}

static int send_all(int fd, const void* data, size_t size) {
  const uint8_t* p = data;
  while (size) {
    ssize_t n = send(fd, p, size, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return -1;
    p += n;
    size -= (size_t)n;
  }
  return 0;
}

static void send_error(int fd, int32_t error) {
  uint8_t word[4];
  if (fd < 0) return;  // (none wanted)
  put32(word, (uint32_t)error);
  send_all(fd, word, sizeof word);
}

static struct Operation** find_operation(struct Client* c, const uint8_t* context) {
  for (struct Operation** p = &c->operations; *p; p = &(*p)->next)
    if (!memcmp((*p)->context, context, 8)) return p;
  return NULL;
}

// A reply: the header, then flags, interface index, error; the name, type, class, the
// data's length and the data, and the time to live. Query and address replies are alike.
static void send_record(struct Client* c, const uint8_t* context, uint32_t reply, uint32_t flags, int32_t error,
                        const char* name, uint16_t type, const uint8_t* rdata, uint16_t rdlen) {
  uint8_t m[header_size + 12 + 258 + 6 + 16 + 4];
  size_t name_len = strlen(name) + 1;
  size_t data_len = 12 + name_len + 6 + rdlen + 4;
  if (c->closed || name_len > 258 || rdlen > 16) return;
  put32(m, ipc_version);
  put32(m + 4, (uint32_t)data_len);
  put32(m + 8, 0);
  put32(m + 12, reply);
  memcpy(m + 16, context, 8);
  put32(m + 24, 0);
  uint8_t* p = m + header_size;
  put32(p, flags);
  put32(p + 4, 0);
  put32(p + 8, (uint32_t)error);
  memcpy(p + 12, name, name_len);
  p += 12 + name_len;
  put16(p, type);
  put16(p + 2, 1);
  put16(p + 4, rdlen);
  memcpy(p + 6, rdata, rdlen);
  put32(p + 6 + rdlen, answer_ttl);
  if (send_all(c->fd, m, header_size + data_len)) client_close(c);
}

// The answers to one operation: the addresses of each type asked for, or that there are
// none (which a client hears only if it asked for intermediate results). `more`: others
// follow at once.
static void send_answers(struct Client* c, const uint8_t* context, uint32_t reply, uint32_t flags, const char* name,
                         uint16_t type, uint8_t addresses[max_addresses][16], size_t count, int more) {
  uint16_t rdlen = type == type_aaaa ? 16 : 4;
  if (!count && (flags & flag_return_intermediates))
    send_record(c, context, reply, flag_add | (more ? flag_more_coming : 0), err_no_such_record, name, type, NULL, 0);
  for (size_t i = 0; i < count; ++i)
    send_record(c, context, reply, flag_add | (more || i + 1 < count ? flag_more_coming : 0), 0, name, type,
                addresses[i], rdlen);
}

// A lookup: off the client's queue while Android's resolver is asked, back on it to answer.
static void start_lookup(struct Client* c, const uint8_t* context, uint32_t reply, uint32_t flags, const char* host,
                         int want4, int want6) {
  struct Operation* op = calloc(1, sizeof *op);
  char name[258];
  size_t len = strlen(host);
  if (!op || len > 255) {
    free(op);
    return;
  }
  memcpy(op->context, context, 8);
  op->next = c->operations;
  c->operations = op;
  snprintf(name, sizeof name, "%s%s", host, len && host[len - 1] == '.' ? "" : ".");
  uint64_t key;  // (a block takes no array)
  memcpy(&key, context, 8);
  char* owned = strdup(name);
  ++c->refs;
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    uint8_t (*v4)[16] = calloc(2 * max_addresses, 16);
    uint8_t (*v6)[16] = v4 ? v4 + max_addresses : NULL;
    size_t n4 = v4 && owned && want4 ? lookup(owned, type_a, v4) : 0;
    size_t n6 = v4 && owned && want6 ? lookup(owned, type_aaaa, v6) : 0;
    dispatch_async(c->queue, ^{
      const uint8_t* ctx = (const uint8_t*)&key;
      if (v4 && owned && !c->closed && find_operation(c, ctx)) {
        if (want4) send_answers(c, ctx, reply, flags, owned, type_a, v4, n4, want6 && (n6 || (flags & flag_return_intermediates)));
        if (want6) send_answers(c, ctx, reply, flags, owned, type_aaaa, v6, n6, 0);
      }
      free(v4);
      free(owned);
      client_release(c);
    });
  });
}

// A string of the request's data at *p. NULL: it does not end.
static const char* take_string(const uint8_t** p, const uint8_t* end) {
  const uint8_t* s = *p;
  const uint8_t* nul = memchr(s, 0, (size_t)(end - s));
  if (!nul) return NULL;
  *p = nul + 1;
  return (const char*)s;
}

// One whole request. Returns -1 where the connection cannot go on.
static int handle_request(struct Client* c) {
  uint32_t op = get32(c->header + 12);
  const uint8_t* context = c->header + 16;
  const uint8_t* p = c->data;
  const uint8_t* end = c->data + c->data_len;
  int first = !c->requests++;
  if (op == cancel_request) {
    struct Operation** found = find_operation(c, context);
    if (found) {
      struct Operation* gone = *found;
      *found = gone->next;
      free(gone);
    }
    return 0;
  }
  if (first && (op == connection_request || op == connection_delegate_request)) {
    send_error(c->fd, 0);
    return 0;
  }
  // A connection's first request has its error code on the connection. A later one (on a
  // shared connection, or about the first one's records) begins with an empty string and
  // has it on the socket that came with it.
  int error_fd = c->fd;
  if (!first && (get32(c->header + 8) & no_error_socket)) {
    error_fd = -1;
  } else if (!first) {
    if (!take_string(&p, end)) return -1;
    if (c->error_fd >= 0) error_fd = c->error_fd;
  }
  int32_t error = 0;
  int answered = 0;
  if (op == query_request || op == addrinfo_request) {
    // flags, interface index, then the name, type and class (a query) or the protocols and
    // the name (addresses). What follows (attributes) is not needed.
    uint32_t flags = end - p >= 8 ? get32(p) : 0;
    uint32_t protocols = 0;
    const char* name = NULL;
    uint16_t type = 0, class = 0;
    if (end - p >= 8) p += 8;
    else p = end;
    if (op == addrinfo_request) {
      if (end - p >= 4) {
        protocols = get32(p);
        p += 4;
        name = take_string(&p, end);
      }
    } else if ((name = take_string(&p, end)) && end - p >= 4) {
      type = (uint16_t)(p[0] << 8 | p[1]);
      class = (uint16_t)(p[2] << 8 | p[3]);
    } else {
      name = NULL;
    }
    if (!name) {
      error = err_bad_param;
    } else if (op == addrinfo_request) {
      send_error(error_fd, 0);
      start_lookup(c, context, addrinfo_reply, flags, name, !protocols || (protocols & 1), !protocols || (protocols & 2));
    } else {
      send_error(error_fd, 0);
      int known = class == 1 && (type == type_a || type == type_aaaa);
      if (known) {
        start_lookup(c, context, query_reply, flags, name, type == type_a, type == type_aaaa);
      } else if (flags & flag_return_intermediates) {
        // Records of other kinds are not Android's resolver's to give: there are none.
        char full[258];
        size_t len = strlen(name);
        if (len <= 255) {
          snprintf(full, sizeof full, "%s%s", name, len && name[len - 1] == '.' ? "" : ".");
          send_record(c, context, query_reply, flag_add, err_no_such_record, full, type, NULL, 0);
        }
      }
    }
    answered = name != NULL;
  } else if (op == getproperty_request) {
    // Not an error code but the value itself: error, size, and the daemon's version.
    const char* property = take_string(&p, end);
    if (property && !strcmp(property, "DaemonVersion")) {
      uint8_t value[12];
      put32(value, 0);
      put32(value + 4, 4);
      put32(value + 8, daemon_version);
      if (error_fd >= 0) send_all(error_fd, value, sizeof value);
      answered = 1;
    } else {
      error = err_bad_param;
    }
  } else if (op >= cancel_request) {
    error = err_unsupported;
  }
  // Browsing, resolving and registering services, and the rest: as on a device with no
  // network to find or announce anything on, the request stands and nothing comes of it.
  if (!answered) send_error(error_fd, error);
  if (c->error_fd >= 0) close(c->error_fd);
  c->error_fd = -1;
  return 0;
}

static void client_readable(struct Client* c) {
  while (!c->closed) {
    ssize_t n;
    if (c->have_header < header_size) {
      n = recv(c->fd, c->header + c->have_header, header_size - c->have_header, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && errno == EAGAIN) return;
      if (n <= 0) break;
      c->have_header += (size_t)n;
      if (c->have_header < header_size) continue;
      c->data_len = get32(c->header + 4);
      c->have_data = 0;
      if (get32(c->header) != ipc_version || c->data_len > max_data) break;
      free(c->data);
      c->data = malloc(c->data_len + 1);
      if (!c->data) break;
    }
    if (c->have_data < c->data_len) {
      struct iovec part = {c->data + c->have_data, c->data_len - c->have_data};
      union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control;
      struct msghdr msg = {.msg_iov = &part, .msg_iovlen = 1, .msg_control = control.bytes,
                           .msg_controllen = sizeof control.bytes};
      n = recvmsg(c->fd, &msg, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n < 0 && errno == EAGAIN) return;
      if (n <= 0) break;
      for (struct cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS || cm->cmsg_len < CMSG_LEN(sizeof(int))) continue;
        if (c->error_fd >= 0) close(c->error_fd);
        memcpy(&c->error_fd, CMSG_DATA(cm), sizeof(int));
        no_sigpipe(c->error_fd);
      }
      c->have_data += (size_t)n;
      if (c->have_data < c->data_len) continue;
    }
    c->have_header = 0;
    if (handle_request(c)) break;
  }
  client_close(c);
}

static void serve_socket(int listener) {
  fcntl(listener, F_SETFL, fcntl(listener, F_GETFL) | O_NONBLOCK);
  dispatch_queue_t queue = dispatch_queue_create("dev.idroid.dns.listener", NULL);
  dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)listener, 0, queue);
  dispatch_source_set_event_handler(source, ^{
    for (;;) {
      int fd = accept(listener, NULL, NULL);
      if (fd < 0) return;
      struct Client* c = calloc(1, sizeof *c);
      if (!c) {
        close(fd);
        return;
      }
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      no_sigpipe(fd);
      c->fd = fd;
      c->refs = 1;
      c->error_fd = -1;
      c->queue = dispatch_queue_create("dev.idroid.dns.client", NULL);
      c->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, c->queue);
      dispatch_source_set_event_handler(c->source, ^{ client_readable(c); });
      dispatch_source_set_cancel_handler(c->source, ^{
        if (c->error_fd >= 0) close(c->error_fd);
        close(c->fd);
        dispatch_release(c->source);
        client_release(c);
      });
      dispatch_resume(c->source);
    }
  });
  dispatch_resume(source);
}
