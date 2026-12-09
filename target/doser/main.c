/*
 * doser - the 100 Hz dose control loop.
 *
 * Every 10 ms: read the flow sensor (MsgSend), run a PI controller toward the
 * prescribed rate, command the pump (write() to /dev/pump on QNX). Each cycle
 * is timestamped into shared memory and the flight recorder, which is what
 * the guardian's timing contracts are checked against.
 *
 * Bumpless restart: controller state and cycle counter live in the shared
 * checkpoint, so a restarted doser continues where the old one died while the
 * pump driver keeps the last rate running.
 *
 * QNX: the period comes from a timer that delivers a pulse to a private
 * channel (timer_create + SIGEV_PULSE), the idiomatic QNX periodic task.
 */
#include "ll_common.h"
#include "ll_hb.h"
#include "ll_trace.h"
#include "lifeline.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__QNXNTO__)
#include <sys/neutrino.h>
#include <sys/siginfo.h>
#endif

#define PERIOD_NS 10000000ull
#define KP 0.35
#define KI 0.8
#define OCCLUSION_KPA 60.0

static ll_state_t *st;

/* ------------------------------------------------------------ periodic */
#if defined(__QNXNTO__)
static int g_chid;

static int periodic_init(void)
{
    g_chid = ChannelCreate(_NTO_CHF_PRIVATE);
    if (g_chid == -1)
        return -1;
    int coid = ConnectAttach(0, 0, g_chid, _NTO_SIDE_CHANNEL, 0);
    if (coid == -1)
        return -1;
    struct sigevent ev;
    /* Explicit priority: receiving a pulse floats the thread to the pulse's
     * priority, and an inherited one was observed at 55-60 on QNX 8.0, which
     * would make the dose loop outrank the integrator and the guardian. */
    SIGEV_PULSE_INIT(&ev, coid, LL_PRIO_DOSER, _PULSE_CODE_MINAVAIL, 0);
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1)
        return -1;
    struct itimerspec its = {
        .it_value = { 0, (long)PERIOD_NS },
        .it_interval = { 0, (long)PERIOD_NS },
    };
    return timer_settime(tid, 0, &its, NULL);
}

static void periodic_wait(void)
{
    struct _pulse p;
    while (MsgReceivePulse(g_chid, &p, sizeof(p), NULL) == -1 && errno == EINTR) {
    }
}
#else
static struct timespec g_next;

static int periodic_init(void)
{
    clock_gettime(CLOCK_MONOTONIC, &g_next);
    return 0;
}

static void periodic_wait(void)
{
    g_next.tv_nsec += (long)PERIOD_NS;
    while (g_next.tv_nsec >= 1000000000L) {
        g_next.tv_nsec -= 1000000000L;
        g_next.tv_sec++;
    }
    /* if we fell far behind (e.g. after a stall), re-anchor instead of
     * firing a burst of catch-up cycles */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > g_next.tv_sec + 1)
        g_next = now;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &g_next, NULL) == EINTR) {
    }
}
#endif

/* --------------------------------------------------------------- pump */
#if defined(__QNXNTO__)
static int g_pumpfd = -1;

static int pump_open(void)
{
    if (g_pumpfd >= 0)
        close(g_pumpfd); /* driver restarted: drop the stale connection */
    g_pumpfd = open(LL_DEV_PUMP, O_WRONLY);
    return g_pumpfd;
}

static int pump_command(double rate, uint64_t seq)
{
    char cmd[64];
    int n = snprintf(cmd, sizeof(cmd), "rate %.3f seq %llu\n", rate, (unsigned long long)seq);
    /* write() to a resource manager is a MsgSend underneath: the same
     * priority-inheritance rules apply */
    uint64_t t0 = ll_now_ns();
    ll_trace(LL_EV_SEND, "pump", 0, 0);
    int rc = (int)write(g_pumpfd, cmd, (size_t)n);
    ll_trace(LL_EV_SEND_DONE, "pump", (int64_t)(ll_now_ns() - t0), rc);
    return rc == n ? 0 : -1;
}
#else
static int g_pumpcoid = -1;

static int pump_open(void)
{
    if (g_pumpcoid > 0)
        ll_disconnect(g_pumpcoid); /* driver restarted: drop the stale connection */
    g_pumpcoid = ll_connect(LL_SVC_PUMP);
    return g_pumpcoid;
}

static int pump_command(double rate, uint64_t seq)
{
    ll_pump_cmd_t c = { { LL_MSG_PUMP_CMD, 0 }, rate, seq };
    return ll_send(g_pumpcoid, &c, sizeof(c), NULL, 0);
}
#endif

static int connect_retry(const char *what, int (*fn)(void))
{
    for (int i = 0; i < 400; i++) {
        if (fn() > 0)
            return 0;
        ll_sleep_us(5000);
    }
    ll_log("cannot reach %s", what);
    return -1;
}

static int g_sensor = -1;
static int sensor_open(void)
{
    g_sensor = ll_connect(LL_SVC_SENSOR);
    return g_sensor;
}

int main(int argc, char **argv)
{
    ll_log_init("doser");
    ll_trace_open(0);
    st = ll_state_open(0);
    if (!st) {
        ll_log("no shared state (is the guardian running?)");
        return 1;
    }
    ll_pin_self_cpu(LL_PUMP_CPU);
    if (ll_set_self_prio((int)ll_opt_long(argc, argv, "prio", LL_PRIO_DOSER)) == -1)
        ll_log("warning: cannot set priority: %s", strerror(errno));
    ll_hb_init(st, LL_COMP_DOSER);

    if (connect_retry("sensor", sensor_open) || connect_retry("pump", pump_open))
        return 1;
    if (periodic_init() == -1) {
        ll_log("periodic timer: %s", strerror(errno));
        return 1;
    }

    uint64_t seq = st->cycle_seq;
    double integ = st->ctrl_integral;
    ll_log("dose loop up at prio %d, resuming at cycle %llu (%.3f ml delivered)",
           ll_get_self_prio(), (unsigned long long)seq, st->delivered_ml);
    ll_mark("doser_start", (int64_t)seq, 0);

    uint64_t prev_start = 0;
    for (;;) {
        periodic_wait();
        while (ll_hb_hung())
            ll_sleep_us(10000); /* fault injection: stuck, no cycles, no heartbeat */

        uint64_t t0 = ll_now_ns();
        seq++;
        ll_mark("cycle_start", (int64_t)seq, 0);

        ll_sensor_req_t rq = { { LL_MSG_SENSOR_READ, 0 } };
        ll_sensor_reply_t sr;
        if (ll_send(g_sensor, &rq, sizeof(rq), &sr, sizeof(sr)) != 0) {
            ll_log("sensor read failed: %s; reconnecting", strerror(errno));
            ll_disconnect(g_sensor);
            connect_retry("sensor", sensor_open);
            continue;
        }

        double presc = st->prescribed_ml_h;
        double rate;
        if (sr.pressure_kpa > OCCLUSION_KPA) {
            if (st->alarm != 1) {
                ll_log("OCCLUSION ALARM: line pressure %.1f kPa, stopping pump", sr.pressure_kpa);
                ll_mark("occlusion_alarm", (int64_t)(sr.pressure_kpa * 10), 0);
            }
            st->alarm = 1;
            rate = 0;
            integ = 0;
        } else {
            if (st->alarm == 1 && !st->cfg_sensor_occlusion && sr.pressure_kpa < OCCLUSION_KPA * 0.6)
                st->alarm = 0;
            double err = presc - sr.flow_ml_h;
            integ += err * (PERIOD_NS / 1e9);
            integ = fmax(-50.0, fmin(50.0, integ));
            rate = st->alarm == 1 ? 0 : presc + KP * err + KI * integ;
            rate = fmax(0.0, fmin(presc * 2.0 + 1.0, rate));
        }

        if (pump_command(rate, seq) != 0) {
            ll_log("pump command failed: %s; reconnecting", strerror(errno));
            connect_retry("pump", pump_open);
        }

        uint64_t t1 = ll_now_ns();
        ll_mark("cycle_end", (int64_t)seq, (int64_t)(t1 - t0));

        ll_cycle_t c = {
            .seq = seq,
            .t_start_ns = t0,
            .latency_ns = (uint32_t)(t1 - t0),
            .period_ns = prev_start ? (uint32_t)(t0 - prev_start) : (uint32_t)PERIOD_NS,
            .rate_ml_h = (float)rate,
            .flow_ml_h = (float)sr.flow_ml_h,
        };
        prev_start = t0;
        ll_state_push_cycle(st, &c);

        /* checkpoint */
        st->cycle_seq = seq;
        st->ctrl_integral = integ;
        ll_hb_tick();
    }
}
