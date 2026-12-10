// SPDX-License-Identifier: GPL-3.0-or-later

// The Perf app's measurements in plain C (workloads.h says what each is and returns).
#include "workloads.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif

static double now(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

// Numbers that look random and are the same in every run (xorshift64).
static uint64_t next(uint64_t* s) {
  uint64_t x = *s;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return *s = x;
}

static void fill(void* p, size_t n, uint64_t seed) {
  uint8_t* b = p;
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t v = next(&seed);
    memcpy(b + i, &v, 8);
  }
  for (; i < n; ++i) b[i] = (uint8_t)next(&seed);
}

// A result the compiler cannot prove unused, so the work that made it stays.
static volatile uint64_t g_sink;

// --- SHA-256 (FIPS 180-4), written from the standard ---

static const uint32_t kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t rotr(uint32_t x, int n) { return x >> n | x << (32 - n); }

static void sha256_blocks(uint32_t h[8], const uint8_t* p, size_t blocks) {
  for (; blocks; --blocks, p += 64) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
      uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ w[i - 15] >> 3;
      uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ w[i - 2] >> 10;
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], k = h[7];
    for (int i = 0; i < 64; ++i) {
      uint32_t t1 = k + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + kRound[i] + w[i];
      uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      k = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += k;
  }
}

static void sha256(const uint8_t* p, size_t n, uint32_t h[8]) {
  static const uint32_t start[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  memcpy(h, start, sizeof start);
  sha256_blocks(h, p, n / 64);
  uint8_t tail[128] = {0};
  size_t rest = n % 64, len = rest < 56 ? 64 : 128;
  memcpy(tail, p + n - rest, rest);
  tail[rest] = 0x80;
  for (int i = 0; i < 8; ++i) tail[len - 1 - i] = (uint8_t)((uint64_t)n * 8 >> (8 * i));
  sha256_blocks(h, tail, len / 64);
}

// --- The processor ---

enum { kHashBytes = 1 << 20, kMatrix = 64 };

// One thread's megabytes hashed a second.
static double hash_rate(double seconds) {
  uint8_t* buf = malloc(kHashBytes);
  if (!buf) return -1;
  fill(buf, kHashBytes, 0x9e3779b97f4a7c15ull);
  uint32_t h[8];
  double t0 = now(), t;
  long rounds = 0;
  do {
    sha256(buf, kHashBytes, h);
    buf[0] = (uint8_t)h[0];  // the next round's megabyte is not this one's
    ++rounds;
  } while ((t = now()) - t0 < seconds);
  g_sink += h[7];
  free(buf);
  return (double)rounds * kHashBytes / (1 << 20) / (t - t0);
}

// One thread's millions of floating-point operations a second.
static double matrix_rate(double seconds) {
  enum { n = kMatrix };
  double* m = malloc(3 * n * n * sizeof(double));
  if (!m) return -1;
  double* a = m, *b = m + n * n, *c = m + 2 * n * n;
  uint64_t seed = 0x243f6a8885a308d3ull;
  for (int i = 0; i < 2 * n * n; ++i) m[i] = (double)(next(&seed) >> 11) / (double)(1ull << 53) - 0.5;
  double t0 = now(), t, sum = 0;
  long rounds = 0;
  do {
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) c[i * n + j] = 0;
      for (int k = 0; k < n; ++k) {
        double x = a[i * n + k];
        for (int j = 0; j < n; ++j) c[i * n + j] += x * b[k * n + j];
      }
    }
    sum += c[(rounds % n) * n + rounds % n];
    a[rounds % (n * n)] = c[0] * 0.001;  // nor is the next round's product this one's
    ++rounds;
  } while ((t = now()) - t0 < seconds);
  g_sink += (uint64_t)(int64_t)(sum * 1e6);
  free(m);
  return (double)rounds * 2.0 * n * n * n / 1e6 / (t - t0);
}

struct job {
  double (*rate)(double);
  double seconds, result;
};

static void* job_main(void* arg) {
  struct job* j = arg;
  j->result = j->rate(j->seconds);
  return NULL;
}

// The sum of the rates of `threads` threads that run `rate` at once. (The threads time
// themselves; they start within a millisecond of each other, of seconds.)
static double together(double (*rate)(double), double seconds, int threads) {
  if (threads <= 1) return rate(seconds);
  if (threads > 256) threads = 256;
  struct job jobs[256];
  pthread_t th[256];
  int started = 0;
  for (; started < threads; ++started) {
    jobs[started] = (struct job){rate, seconds, -1};
    if (pthread_create(&th[started], NULL, job_main, &jobs[started]) != 0) break;
  }
  double sum = 0;
  int failed = started < threads;
  for (int i = 0; i < started; ++i) {
    pthread_join(th[i], NULL);
    if (jobs[i].result < 0) failed = 1;
    sum += jobs[i].result;
  }
  return failed ? -1 : sum;
}

double perf_cpu_hash(double seconds, int threads) { return together(hash_rate, seconds, threads); }
double perf_cpu_matrix(double seconds, int threads) { return together(matrix_rate, seconds, threads); }

// --- The memory ---

double perf_mem_copy(double seconds) {
  const size_t size = 32u << 20;
  uint8_t* a = malloc(size), *b = malloc(size);
  if (!a || !b) return free(a), free(b), -1;
  fill(a, size, 1);  // both touched before the clock starts
  memset(b, 0, size);
  double t0 = now(), t;
  long rounds = 0;
  do {
    memcpy(rounds & 1 ? a : b, rounds & 1 ? b : a, size);
    ++rounds;
  } while ((t = now()) - t0 < seconds);
  g_sink += a[size / 2] + b[size / 3];
  free(a), free(b);
  return (double)rounds * (double)size / (1 << 20) / (t - t0);
}

double perf_mem_walk(double seconds) {
  const uint32_t count = 16u << 20;  // words of 4 bytes
  uint32_t* to = malloc((size_t)count * sizeof *to);
  if (!to) return -1;
  // One cycle through all of the words, in an order with no pattern (Sattolo's shuffle).
  for (uint32_t i = 0; i < count; ++i) to[i] = i;
  uint64_t seed = 0x13198a2e03707344ull;
  for (uint32_t i = count - 1; i > 0; --i) {
    uint32_t j = (uint32_t)(next(&seed) % i), was = to[i];
    to[i] = to[j], to[j] = was;
  }
  enum { kSteps = 1 << 18 };
  uint32_t at = 0;
  double t0 = now(), t;
  long rounds = 0;
  do {
    for (int i = 0; i < kSteps; ++i) at = to[at];
    ++rounds;
  } while ((t = now()) - t0 < seconds);
  g_sink += at;
  free(to);
  return (t - t0) * 1e9 / ((double)rounds * kSteps);
}

// --- The kernel ---

double perf_sys_call(double seconds) {
  enum { kCalls = 2000 };
  double t0 = now(), t;
  long rounds = 0;
  do {
    for (int i = 0; i < kCalls; ++i) g_sink += (uint64_t)getppid();
    ++rounds;
  } while ((t = now()) - t0 < seconds);
  return (t - t0) * 1e9 / ((double)rounds * kCalls);
}

static void* nothing(void* arg) { return arg; }

double perf_sys_thread(double seconds) {
  double t0 = now(), t;
  long rounds = 0;
  do {
    pthread_t th;
    if (pthread_create(&th, NULL, nothing, NULL) != 0 || pthread_join(th, NULL) != 0) return -1;
    ++rounds;
  } while ((t = now()) - t0 < seconds);
  return (t - t0) * 1e6 / (double)rounds;
}

double perf_sys_message(double seconds) {
#ifdef __APPLE__
  mach_port_t port = MACH_PORT_NULL;
  if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) return -1;
  if (mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
    mach_port_destruct(mach_task_self(), port, 0, 0);
    return -1;
  }
  struct {
    mach_msg_header_t header;
    uint64_t word;
  } out;
  struct {
    mach_msg_header_t header;
    uint64_t word;
    mach_msg_trailer_t trailer;
  } in;
  enum { kTrips = 200 };
  double t0 = now(), t = t0;
  long rounds = 0;
  int ok = 1;
  do {
    for (int i = 0; ok && i < kTrips; ++i) {
      memset(&out, 0, sizeof out);
      out.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
      out.header.msgh_size = sizeof out;
      out.header.msgh_remote_port = port;
      out.header.msgh_id = 0x70657266;  // "perf"
      out.word = (uint64_t)i;
      ok = mach_msg(&out.header, MACH_SEND_MSG, sizeof out, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE,
                    MACH_PORT_NULL) == MACH_MSG_SUCCESS &&
           mach_msg(&in.header, MACH_RCV_MSG, 0, sizeof in, port, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) ==
               MACH_MSG_SUCCESS &&
           in.word == (uint64_t)i;
    }
    ++rounds;
  } while (ok && (t = now()) - t0 < seconds);
  mach_port_destruct(mach_task_self(), port, -1, 0);  // the receive right, and the send right made above
  return ok ? (t - t0) * 1e6 / ((double)rounds * kTrips) : -1;
#else
  (void)seconds;
  return -1;
#endif
}

// --- The storage ---

static int path_in(char* out, size_t size, const char* dir, const char* name) {
  int n = snprintf(out, size, "%s/%s", dir, name);
  return n > 0 && (size_t)n < size;
}

static int write_all(int fd, const uint8_t* p, size_t n) {
  while (n) {
    ssize_t w = write(fd, p, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return 0;
    p += w, n -= (size_t)w;
  }
  return 1;
}

static const char kBigFile[] = "perf-big.tmp";
enum { kChunk = 1 << 20 };

double perf_disk_write(const char* dir, int megabytes) {
  char path[1024];
  if (!path_in(path, sizeof path, dir, kBigFile)) return -1;
  uint8_t* chunk = malloc(kChunk);
  if (!chunk) return -1;
  fill(chunk, kChunk, 0xa4093822299f31d0ull);  // nothing a storage that compresses could shrink
  int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return free(chunk), -1;
  double t0 = now();
  int ok = 1;
  for (int i = 0; ok && i < megabytes; ++i) {
    memcpy(chunk, &i, sizeof i);  // nor one that keeps equal blocks once
    ok = write_all(fd, chunk, kChunk);
  }
  if (ok && fsync(fd) != 0) ok = 0;
  if (close(fd) != 0) ok = 0;
  double t = now();
  free(chunk);
  if (!ok) return unlink(path), -1;
  return megabytes / (t - t0);
}

double perf_disk_read(const char* dir) {
  char path[1024];
  if (!path_in(path, sizeof path, dir, kBigFile)) return -1;
  uint8_t* chunk = malloc(kChunk);
  if (!chunk) return unlink(path), -1;
  int fd = open(path, O_RDONLY);
  if (fd < 0) return free(chunk), unlink(path), -1;
#ifdef F_NOCACHE
  fcntl(fd, F_NOCACHE, 1);  // where it is taken, the file comes from the storage
#endif
  double t0 = now();
  uint64_t total = 0, sum = 0;
  ssize_t r;
  while ((r = read(fd, chunk, kChunk)) != 0) {
    if (r < 0 && errno == EINTR) continue;
    if (r < 0) break;
    total += (uint64_t)r;
    sum += chunk[0] + chunk[r - 1];
  }
  double t = now();
  g_sink += sum;
  close(fd);
  free(chunk);
  unlink(path);
  if (r < 0 || total < kChunk) return -1;
  return (double)total / (1 << 20) / (t - t0);
}

double perf_disk_files(const char* dir, double seconds) {
  enum { kFiles = 50, kSize = 4096 };
  uint8_t block[kSize];
  fill(block, sizeof block, 0x082efa98ec4e6c89ull);
  double t0 = now(), t = t0;
  long rounds = 0;
  int ok = 1;
  do {
    char path[1024];
    for (int i = 0; ok && i < kFiles; ++i) {
      char name[32];
      snprintf(name, sizeof name, "perf-%d.tmp", i);
      ok = path_in(path, sizeof path, dir, name);
      int fd = ok ? open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600) : -1;
      if (fd < 0) ok = 0;
      if (ok) ok = write_all(fd, block, sizeof block);
      if (fd >= 0 && close(fd) != 0) ok = 0;
    }
    for (int i = 0; i < kFiles; ++i) {  // all of them, also after a failure
      char name[32];
      snprintf(name, sizeof name, "perf-%d.tmp", i);
      if (path_in(path, sizeof path, dir, name) && unlink(path) != 0 && ok) ok = 0;
    }
    ++rounds;
  } while (ok && (t = now()) - t0 < seconds);
  return ok ? (double)rounds * kFiles / (t - t0) : -1;
}

#ifdef PERF_MAIN
// perf [DIR]: every measurement once, as the app makes them (DIR for the files, else /tmp).
int main(int argc, char** argv) {
  const char* dir = argc > 1 ? argv[1] : "/tmp";
  int cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
  // "abc", the standard's own example, before any megabyte a second is believed.
  uint32_t h[8];
  sha256((const uint8_t*)"abc", 3, h);
  if (h[0] != 0xba7816bf || h[7] != 0xf20015ad) return printf("FAILED sha256\n"), 1;
  printf("%-28s %10.1f MB/s\n", "hash, 1 thread", perf_cpu_hash(1, 1));
  printf("%-28s %10.1f MB/s (%d threads)\n", "hash, all cores", perf_cpu_hash(1, cores), cores);
  printf("%-28s %10.1f MFLOP/s\n", "matrix, 1 thread", perf_cpu_matrix(1, 1));
  printf("%-28s %10.1f MFLOP/s\n", "matrix, all cores", perf_cpu_matrix(1, cores));
  printf("%-28s %10.1f MB/s\n", "memory copy", perf_mem_copy(1));
  printf("%-28s %10.1f ns\n", "memory walk", perf_mem_walk(1));
  printf("%-28s %10.1f ns\n", "kernel call", perf_sys_call(1));
  printf("%-28s %10.1f us\n", "thread", perf_sys_thread(1));
  printf("%-28s %10.2f us\n", "Mach message", perf_sys_message(1));
  printf("%-28s %10.1f MB/s\n", "file write", perf_disk_write(dir, 64));
  printf("%-28s %10.1f MB/s\n", "file read", perf_disk_read(dir));
  printf("%-28s %10.1f files/s\n", "small files", perf_disk_files(dir, 1));
  printf("done\n");
  return 0;
}
#endif
