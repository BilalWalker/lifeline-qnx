/*
 * telemetry - compresses and "uploads" pump logs to the hospital cloud.
 *
 * It is the antagonist of the demo: an innocent, medium-priority job that
 * burns the CPU in bursts (default 6 ms every 20 ms). With priority
 * inheritance working it never disturbs the dose loop. Without it, it
 * preempts the low-priority pump driver while the high-priority doser waits
 * on that driver.
 */
#include "ll_common.h"
#include "ll_hb.h"
#include "ll_trace.h"
#include "lifeline.h"

#include <errno.h>
#include <string.h>

int main(int argc, char **argv)
{
    ll_log_init("telemetry");
    ll_trace_open(0);
    ll_state_t *st = ll_state_open(0);
    if (!st) {
        ll_log("no shared state (is the guardian running?)");
        return 1;
    }
    ll_pin_self_cpu(LL_PUMP_CPU);
    if (ll_set_self_prio((int)ll_opt_long(argc, argv, "prio", LL_PRIO_TELEMETRY)) == -1)
        ll_log("warning: cannot set priority: %s", strerror(errno));
    ll_hb_init(st, LL_COMP_TELEMETRY);
    ll_log("uploader up at prio %d", ll_get_self_prio());

    uint64_t batch = 0;
    for (;;) {
        int period = st->cfg_telemetry_period_us > 0 ? st->cfg_telemetry_period_us : 20000;
        int burst = st->cfg_telemetry_burst_us >= 0 ? st->cfg_telemetry_burst_us : 6000;
        if (burst > period - 1000)
            burst = period - 1000;
        ll_sleep_us((uint32_t)(period - burst));
        ll_hb_tick();
        while (ll_hb_hung())
            ll_sleep_us(10000);
        if (burst <= 0)
            continue;
        batch++;
        ll_mark("burst_start", (int64_t)batch, burst);
        ll_spin_us((uint32_t)burst); /* "zstd compress + TLS encrypt" */
        ll_mark("burst_end", (int64_t)batch, burst);
    }
}
