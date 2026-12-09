/*
 * Component heartbeats: a pulse to the guardian every 50 ms. A component
 * that is told to "hang" (fault injection) simply stops sending them.
 */
#include "ll_hb.h"
#include "ll_common.h"

static int g_idx = -1;
static int g_coid = -1;
static uint64_t g_last;
static ll_state_t *g_st;

void ll_hb_init(ll_state_t *st, int comp_idx)
{
    g_st = st;
    g_idx = comp_idx;
}

void ll_hb_tick(void)
{
    uint64_t now = ll_now_ns();
    if (now - g_last < 50ull * 1000000ull)
        return;
    g_last = now;
    if (g_st && g_idx >= 0 && g_st->comp[g_idx].hang_requested)
        return;
    if (g_coid <= 0)
        g_coid = ll_connect(LL_SVC_GUARDIAN);
    if (g_coid > 0 && ll_pulse(g_coid, LL_PULSE_HEARTBEAT, g_idx) == -1) {
        ll_disconnect(g_coid);
        g_coid = -1;
    }
}

int ll_hb_hung(void)
{
    return g_st && g_idx >= 0 && g_st->comp[g_idx].hang_requested;
}
