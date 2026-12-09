/*
 * inversion.c: priority inversion through QNX message passing, in one file.
 *
 * Three threads share CPU 0:
 *
 *   client  prio 40  every 10 ms: MsgSend() a request, measure the reply time
 *   hog     prio 20  every 20 ms: burn the CPU for 6 ms (think: telemetry)
 *   server  prio 10  MsgReceive(), work 800 us, MsgReply()
 *
 * By default QNX runs the server at the priority of the client it serves
 * (40), so the hog cannot get in the way. With -f the channel is created
 * with _NTO_CHF_FIXED_PRIORITY: the server keeps its own priority (10), the
 * hog (20) preempts it, and the high-priority client waits for the hog.
 *
 * Build:  qcc -Vgcc_ntox86_64 -o inversion inversion.c
 * Run:    ./inversion          (priority inheritance, the QNX default)
 *         ./inversion -f       (_NTO_CHF_FIXED_PRIORITY)
 *         ./inversion -f -n 1000   (run 10 s, e.g. while you watch pidin)
 *         ./inversion -f -H 5      (fix: hog below the server's priority)
 *         ./inversion -f -C 1      (fix: hog moved to CPU 1 with a runmask)
 */
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/neutrino.h>
#include <sys/trace.h>
#include <time.h>
#include <unistd.h>

#define PRIO_CLIENT 40
#define PRIO_SERVER 10
#define BUDGET_US   2000      /* the client's deadline for one request */

static int g_chid;
static int g_cycles = 300;
static int g_hog_prio = 20;
static int g_hog_cpu = 0;
static volatile int g_done;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void spin_us(unsigned us)            /* busy CPU work */
{
    uint64_t end = now_ns() + us * 1000ull;
    while (now_ns() < end) {
    }
}

static void sleep_us(unsigned us)
{
    struct timespec ts = { us / 1000000u, (long)(us % 1000000u) * 1000L };
    nanosleep(&ts, NULL);
}

static int my_prio(void)                    /* the priority we run at *now* */
{
    struct sched_param sp;
    int policy;
    pthread_getschedparam(pthread_self(), &policy, &sp);
    return sp.sched_priority;
}

static void pin_to_cpu(int cpu)
{
    /* runmask: bit n set = this thread may run on CPU n */
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)(uintptr_t)(1u << cpu)) == -1) {
        perror("ThreadCtl(_NTO_TCTL_RUNMASK)");
        exit(1);
    }
}

/* A marker in the kernel trace, visible in traceprinter as USREVENT. */
#define MARK(...) do { char m_[64]; snprintf(m_, sizeof m_, __VA_ARGS__); \
                       TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, 100, m_); } while (0)

/* ------------------------------------------------------------------ server */

static void *server(void *arg)
{
    (void)arg;
    pin_to_cpu(0);
    printf("server  tid %d  prio %d\n", gettid(), my_prio());
    for (;;) {
        char msg[16];
        int rcvid = MsgReceive(g_chid, msg, sizeof msg, NULL);
        if (rcvid <= 0)
            continue;                       /* pulse or error: ignore */
        int prio = my_prio();               /* 40 if inherited, 10 if fixed */
        MARK("server got request at prio %d", prio);
        spin_us(800);                       /* "talk to the hardware" */
        MsgReply(rcvid, EOK, &prio, sizeof prio);
    }
    return NULL;
}

/* --------------------------------------------------------------------- hog */

static void *hog(void *arg)
{
    (void)arg;
    pin_to_cpu(g_hog_cpu);
    printf("hog     tid %d  prio %d  cpu %d\n", gettid(), my_prio(), g_hog_cpu);
    while (!g_done) {
        MARK("hog burst start");
        spin_us(6000);
        MARK("hog burst end");
        sleep_us(14000);
    }
    return NULL;
}

/* ------------------------------------------------------------------ client */

static int cmp_u32(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return (x > y) - (x < y);
}

static void *client(void *arg)
{
    (void)arg;
    pin_to_cpu(0);
    printf("client  tid %d  prio %d\n", gettid(), my_prio());

    /* connect to our own process's channel: pid 0 = this process */
    int coid = ConnectAttach(0, 0, g_chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1) {
        perror("ConnectAttach");
        exit(1);
    }

    unsigned *lat = calloc(g_cycles, sizeof *lat);
    int prio_min = 255, prio_max = 0, late = 0;
    for (int i = 0; i < g_cycles; i++) {
        int server_prio = -1;
        MARK("client send %d", i);
        uint64_t t0 = now_ns();
        if (MsgSend(coid, "req", 4, &server_prio, sizeof server_prio) == -1) {
            perror("MsgSend");
            exit(1);
        }
        lat[i] = (unsigned)((now_ns() - t0) / 1000);
        MARK("client reply %d after %u us", i, lat[i]);
        if (lat[i] > BUDGET_US)
            late++;
        if (server_prio < prio_min) prio_min = server_prio;
        if (server_prio > prio_max) prio_max = server_prio;
        sleep_us(10000);
    }

    qsort(lat, g_cycles, sizeof *lat, cmp_u32);
    printf("\n%d requests: server ran at prio %d..%d\n", g_cycles, prio_min, prio_max);
    printf("reply time  p50 %u us   p99 %u us   max %u us\n",
           lat[g_cycles / 2], lat[g_cycles * 99 / 100], lat[g_cycles - 1]);
    printf("late (> %d us): %d of %d  -> %s\n", BUDGET_US, late, g_cycles,
           late ? "DEADLINE MISSED" : "all on time");
    g_done = 1;
    return NULL;
}

/* -------------------------------------------------------------------- main */

static pthread_t start(void *(*fn)(void *), int prio)
{
    pthread_attr_t a;
    struct sched_param sp = { .sched_priority = prio };
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    pthread_attr_setschedparam(&a, &sp);
    pthread_t t;
    int rc = pthread_create(&t, &a, fn, NULL);
    if (rc != 0) {
        fprintf(stderr, "pthread_create: %s\n", strerror(rc));
        exit(1);
    }
    return t;
}

int main(int argc, char **argv)
{
    unsigned flags = 0;
    int opt;
    while ((opt = getopt(argc, argv, "fn:H:C:")) != -1) {
        if (opt == 'f')
            flags |= _NTO_CHF_FIXED_PRIORITY;
        else if (opt == 'n')
            g_cycles = atoi(optarg) > 0 ? atoi(optarg) : g_cycles;
        else if (opt == 'H')
            g_hog_prio = atoi(optarg);
        else if (opt == 'C')
            g_hog_cpu = atoi(optarg);
        else {
            fprintf(stderr, "usage: %s [-f] [-n cycles] [-H hog_prio] [-C hog_cpu]\n", argv[0]);
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);

    g_chid = ChannelCreate(flags);
    if (g_chid == -1) {
        perror("ChannelCreate");
        return 1;
    }
    printf("pid %d, channel %s\n", getpid(),
           flags ? "_NTO_CHF_FIXED_PRIORITY (no inheritance)" : "default (priority inheritance)");

    start(server, PRIO_SERVER);
    start(hog, g_hog_prio);
    usleep(1000);                           /* let server and hog print first */
    pthread_join(start(client, PRIO_CLIENT), NULL);
    return 0;
}
