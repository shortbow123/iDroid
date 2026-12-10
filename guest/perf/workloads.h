// SPDX-License-Identifier: GPL-3.0-or-later

// The measurements of the Perf app that need nothing of iOS's but its C library (and Mach,
// for the message round trip): what the processor, the memory, the storage and the kernel
// under the app do in a given time. Plain C, so the same file also builds and runs on a
// computer (cc -DPERF_MAIN workloads.c -lpthread), where its numbers can be compared.
//
// Each measurement repeats a fixed piece of work until `seconds` have passed and returns how
// much of it was done per unit of time, or how long one took, in the unit its comment names.
// A negative value says that it could not be made (no memory, a call that failed).
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// SHA-256 of a megabyte that stays in the cache, on `threads` threads at once: megabytes a
// second, of all threads together. Whole-number work: shifts, adds, no memory to wait for.
double perf_cpu_hash(double seconds, int threads);

// Products of two matrices of 64 by 64 doubles, on `threads` threads at once: millions of
// floating-point operations a second, of all threads together.
double perf_cpu_matrix(double seconds, int threads);

// memcpy between two buffers of 32 megabytes, larger than the caches: megabytes a second.
double perf_mem_copy(double seconds);

// A walk through 64 megabytes in which each word says where the next one is, so no read can
// start before the one before it has ended: nanoseconds a read (the cost of a cache and TLB
// miss).
double perf_mem_walk(double seconds);

// getppid(), the shortest way into the kernel and back: nanoseconds a call.
double perf_sys_call(double seconds);

// A thread made and joined: microseconds each.
double perf_sys_thread(double seconds);

// A Mach message sent to a port of the task's own and received from it: microseconds a round
// trip. Negative where there is no Mach.
double perf_sys_message(double seconds);

// A file of `megabytes` written in `dir` and synced to the storage: megabytes a second. It is
// left there for perf_disk_read, which reads it back (megabytes a second; from the storage
// where the kernel takes F_NOCACHE, else from what the write left in memory) and removes it.
double perf_disk_write(const char* dir, int megabytes);
double perf_disk_read(const char* dir);

// Files of 4 kilobytes made, written, closed and removed again in `dir`: files a second.
double perf_disk_files(const char* dir, double seconds);

#ifdef __cplusplus
}
#endif
