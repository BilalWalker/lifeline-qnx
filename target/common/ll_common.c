#define _GNU_SOURCE
#include "ll_common.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__QNXNTO__)
#include <sys/neutrino.h>
#else
#include <sys/syscall.h>
#endif

uint64_t ll_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void ll_spin_us(uint32_t us)
{
    uint64_t end = ll_now_ns() + (uint64_t)us * 1000ull;
    volatile uint64_t sink = 0;
    while (ll_now_ns() < end)
        sink++;
}

void ll_sleep_us(uint32_t us)
{
    struct timespec ts = { us / 1000000u, (long)(us % 1000000u) * 1000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
    }
}

int ll_set_self_prio(int prio)
{
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return 0;
}

int ll_get_self_prio(void)
{
    struct sched_param sp;
#if defined(__QNXNTO__)
    int policy;
    if (pthread_getschedparam(pthread_self(), &policy, &sp) != 0)
        return -1;
#else
    /* glibc's pthread_getschedparam returns a cached value; another
     * process may have changed our priority (inheritance emulation), so
     * ask the kernel. On Linux pid 0 means the calling thread. */
    if (sched_getparam(0, &sp) != 0)
        return -1;
#endif
    return sp.sched_priority;
}

int ll_pin_self_cpu(int cpu)
{
#if defined(__QNXNTO__)
    /* QNX runmask: bit n = may run on CPU n. */
    unsigned mask = 1u << cpu;
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)mask) == -1)
        return -1;
    return 0;
#else
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set);
#endif
}

int ll_gettid(void)
{
#if defined(__QNXNTO__)
    return (int)gettid();
#else
    return (int)syscall(SYS_gettid);
#endif
}

const char *ll_rundir(void)
{
    static char dir[256];
    if (dir[0] == '\0') {
        const char *env = getenv("LIFELINE_DIR");
        snprintf(dir, sizeof(dir), "%s", env && *env ? env : "/tmp/lifeline");
        mkdir(dir, 0777);
        char sub[300];
        snprintf(sub, sizeof(sub), "%s/incidents", dir);
        mkdir(sub, 0777);
    }
    return dir;
}

static char g_component[32] = "lifeline";

void ll_log_init(const char *component)
{
    snprintf(g_component, sizeof(g_component), "%s", component);
    setvbuf(stderr, NULL, _IOLBF, 0);
}

void ll_log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    uint64_t t = ll_now_ns();
    fprintf(stderr, "%llu.%03llu [%s] %s\n",
            (unsigned long long)(t / 1000000000ull),
            (unsigned long long)((t / 1000000ull) % 1000ull),
            g_component, line);
}

static const char *find_opt(int argc, char **argv, const char *key)
{
    size_t klen = strlen(key);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == '-' && strncmp(a + 2, key, klen) == 0 && a[2 + klen] == '=')
            return a + 3 + klen;
    }
    return NULL;
}

long ll_opt_long(int argc, char **argv, const char *key, long def)
{
    const char *v = find_opt(argc, argv, key);
    return v ? strtol(v, NULL, 0) : def;
}

const char *ll_opt_str(int argc, char **argv, const char *key, const char *def)
{
    const char *v = find_opt(argc, argv, key);
    return v ? v : def;
}
