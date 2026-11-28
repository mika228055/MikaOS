#pragma once
#include "common.h"

/* Old 32-bit time_t syscalls: nanosleep, clock_gettime (265), clock_nanosleep (267), ... */
struct timespec { int32_t sec, nsec; };                          // 8 bytes
struct timeval  { int32_t sec, usec; };                          // 8 bytes (gettimeofday)

/* time64 syscalls (403, 406, 407, ...): the kernel's __kernel_timespec = { int64 tv_sec; int64 tv_nsec; }.
 * i386 is little endian, so each 64-bit field is a low word followed by a high word. */
struct ts64 { uint32_t sec_lo, sec_hi, nsec, nsec_hi; };         // 16 bytes

/* Broken-down time as read from the CMOS real-time clock */
struct rtc_time { uint8_t sec, min, hour, day, month; uint16_t year; };

_Static_assert(sizeof(struct timespec) == 8,  "timespec layout");
_Static_assert(sizeof(struct timeval)  == 8,  "timeval layout");
_Static_assert(sizeof(struct ts64)     == 16, "ts64 layout");

extern uint32_t wall_epoch;                                      // Unix time at boot
void     rtc_init(void);
void     rtc_read(struct rtc_time *t);
uint32_t rtc_to_unix(const struct rtc_time *t);