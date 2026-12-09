/*
 * sensor - simulated flow and line-pressure sensor.
 *
 * Serves LL_MSG_SENSOR_READ over message passing. The "physics": delivered
 * flow follows the pump rate with a first-order lag plus noise; an
 * occlusion (fault injection) chokes the flow and makes pressure climb.
 */
#include "ll_common.h"
#include "ll_hb.h"
#include "ll_trace.h"
#include "lifeline.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static double noise(void)
{
    return ((double)rand() / RAND_MAX - 0.5) * 2.0;
}

int main(int argc, char **argv)
{
    ll_log_init("sensor");
    ll_trace_open(0);
    ll_state_t *st = ll_state_open(0);
    if (!st) {
        ll_log("no shared state (is the guardian running?)");
        return 1;
    }
    if (ll_pin_self_cpu(LL_PUMP_CPU) == -1)
        ll_log("warning: cannot pin to cpu %d", LL_PUMP_CPU);
    if (ll_set_self_prio((int)ll_opt_long(argc, argv, "prio", LL_PRIO_SENSOR)) == -1)
        ll_log("warning: cannot set priority: %s", strerror(errno));
    ll_hb_init(st, LL_COMP_SENSOR);

    ll_server_t *srv = ll_server_attach(LL_SVC_SENSOR, 0);
    if (!srv) {
        ll_log("attach %s failed: %s", LL_SVC_SENSOR, strerror(errno));
        return 1;
    }
    ll_log("serving %s at prio %d", LL_SVC_SENSOR, ll_get_self_prio());

    double flow = st->pump_rate_ml_h, pressure = 12.0;
    uint64_t last = ll_now_ns();

    for (;;) {
        ll_hb_tick();
        char buf[LL_MSG_MAX];
        ll_rcvinfo_t info;
        int rcvid = ll_receive(srv, buf, sizeof(buf), &info, 20);
        if (rcvid <= 0)
            continue;
        ll_msghdr_t *h = (ll_msghdr_t *)buf;
        if (h->type != LL_MSG_SENSOR_READ) {
            ll_reply(srv, rcvid, -1, NULL, 0);
            continue;
        }
        while (ll_hb_hung())
            ll_sleep_us(10000);

        /* integrate the simple plant model since the last read */
        uint64_t now = ll_now_ns();
        double dt = (double)(now - last) / 1e9;
        last = now;
        double target = st->pump_rate_ml_h;
        double base_p = 12.0 + target * 0.08;
        if (st->cfg_sensor_occlusion) {
            target *= 0.15;
            pressure += dt * 35.0; /* kPa/s, rises until the doser alarms */
        } else {
            pressure += (base_p - pressure) * fmin(1.0, dt * 4.0);
        }
        flow += (target - flow) * fmin(1.0, dt * 6.0);

        ll_sensor_reply_t r = {
            .flow_ml_h = fmax(0.0, flow + noise() * 0.4),
            .pressure_kpa = pressure + noise() * 0.2,
            .t_ns = now,
        };
        st->flow_ml_h = r.flow_ml_h;
        st->pressure_kpa = r.pressure_kpa;
        ll_spin_us(60); /* ADC conversion */
        ll_reply(srv, rcvid, 0, &r, sizeof(r));
    }
}
