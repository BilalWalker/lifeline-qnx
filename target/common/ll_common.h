/*
 * Lifeline - common helpers shared by every target component:
 * time, scheduling (priority, CPU pinning), logging, run directory.
 */
#ifndef LL_COMMON_H
#define LL_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#if defined(__QNXNTO__)
#define LL_PLATFORM "qnx"
#else
#define LL_PLATFORM "linux-shim"
#endif

#define LL_VERSION "0.4.0"

/* Scheduling priorities. Same numbers on QNX (1..63 user range) and
 * Linux SCHED_FIFO (1..99). */
#define LL_PRIO_GUARDIAN  60
#define LL_PRIO_DOSER     40
#define LL_PRIO_SENSOR    30
#define LL_PRIO_TELEMETRY 20
#define LL_PRIO_PUMPDRV   10

/* All pump components share CPU 0 (the "pump island"). */
#define LL_PUMP_CPU 0

/* Monotonic time in nanoseconds. */
uint64_t ll_now_ns(void);
/* Busy-wait for the given number of microseconds (simulated work). */
void ll_spin_us(uint32_t us);
void ll_sleep_us(uint32_t us);

/* Make the calling thread SCHED_FIFO at prio. Returns 0 or -1 (errno). */
int ll_set_self_prio(int prio);
/* Effective priority of the calling thread. */
int ll_get_self_prio(void);
/* Pin the calling thread to one CPU. Returns 0 or -1. */
int ll_pin_self_cpu(int cpu);
/* Kernel thread id of the calling thread. */
int ll_gettid(void);

/* Run directory for logs, incidents, flight dumps.
 * $LIFELINE_DIR or /tmp/lifeline. Created on first use. */
const char *ll_rundir(void);

/* Component name used as a prefix for log lines. */
void ll_log_init(const char *component);
void ll_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Parse "--key=value" style integer option from argv; returns def if absent. */
long ll_opt_long(int argc, char **argv, const char *key, long def);
/* Parse "--key=value" string option; returns def if absent. */
const char *ll_opt_str(int argc, char **argv, const char *key, const char *def);

#endif
