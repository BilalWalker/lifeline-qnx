/*
 * pumpdrv - the infusion pump "hardware" driver.
 *
 * QNX: a resource manager that owns /dev/pump.
 *        echo "rate 12.5" > /dev/pump     set the motor rate (ml/h)
 *        cat /dev/pump                    rate, delivered volume, alarms
 *      Its channel is created with ChannelCreate() so the guardian can start
 *      it with --fixed=1, which sets _NTO_CHF_FIXED_PRIORITY: the driver then
 *      does NOT inherit the priority of the client it is serving.
 *
 * Linux shim: the same commands over Lifeline IPC (LL_SVC_PUMP).
 *
 * Each command costs a simulated SPI transaction (busy, ~800 us). A
 * high-priority integrator thread accumulates delivered volume and stops the
 * motor (fail-safe) if no command arrives for 250 ms.
 */
#include "ll_common.h"
#include "ll_hb.h"
#include "ll_trace.h"
#include "lifeline.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#if defined(__QNXNTO__)
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#endif

#define FAILSAFE_NS (250ull * 1000000ull)

static ll_state_t *st;
static int g_fixed;

static void apply_rate(double rate, uint64_t seq)
{
    ll_mark("hw_xfer_start", (int64_t)seq, 0);
    /* simulated SPI transaction to the motor controller */
    ll_spin_us((uint32_t)(st->cfg_pump_xfer_us > 0 ? st->cfg_pump_xfer_us : 800));
    if (rate < 0)
        rate = 0;
    st->pump_rate_ml_h = rate;
    st->pump_last_cmd_ns = ll_now_ns();
    if (st->alarm == 2)
        st->alarm = 0; /* controller is back */
    ll_mark("hw_xfer_end", (int64_t)seq, (int64_t)(rate * 1000));
}

static int status_text(char *buf, size_t len)
{
    return snprintf(buf, len,
                    "rate_ml_h=%.2f delivered_ml=%.3f alarm=%d fixed_priority=%d\n",
                    st->pump_rate_ml_h, st->delivered_ml, st->alarm, g_fixed);
}

/* Integrates delivered volume and enforces the fail-safe. */
static void *integrator(void *arg)
{
    ll_pin_self_cpu(LL_PUMP_CPU);
    ll_set_self_prio(LL_PRIO_GUARDIAN - 5);
    uint64_t last = ll_now_ns();
    for (;;) {
        ll_sleep_us(10000);
        uint64_t now = ll_now_ns();
        double dt_h = (double)(now - last) / 3.6e12;
        last = now;
        st->delivered_ml += st->pump_rate_ml_h * dt_h;
        if (st->pump_rate_ml_h > 0 && now - st->pump_last_cmd_ns > FAILSAFE_NS) {
            st->pump_rate_ml_h = 0;
            st->alarm = 2;
            ll_log("FAIL-SAFE: no command for 250 ms, motor stopped");
            ll_mark("failsafe_stop", 0, 0);
        }
        ll_hb_tick();
    }
    return NULL;
}

#if defined(__QNXNTO__)
/* ------------------------------------------------ QNX resource manager */

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t attr;

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_write_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    size_t nbytes = _IO_WRITE_GET_NBYTES(msg);
    char buf[128];
    size_t n = nbytes < sizeof(buf) - 1 ? nbytes : sizeof(buf) - 1;
    if (resmgr_msgget(ctp, buf, n, sizeof(msg->i)) == -1)
        return errno;
    buf[n] = '\0';

    /* we run at the client's priority here unless the channel is fixed */
    ll_trace(LL_EV_RECEIVE, "pump", ctp->info.pid, ctp->info.tid);

    double rate;
    unsigned long long seq = 0;
    if (sscanf(buf, "rate %lf seq %llu", &rate, &seq) >= 1)
        apply_rate(rate, seq);
    else
        return EINVAL;

    ll_trace(LL_EV_REPLY, "pump", ctp->info.pid, ctp->info.tid);
    _IO_SET_WRITE_NBYTES(ctp, nbytes);
    return _RESMGR_NPARTS(0);
}

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    /* RESMGR_OCB_T is void unless overridden; we use the default OCB */
    iofunc_ocb_t *o = (iofunc_ocb_t *)ocb;
    static char text[160];
    if (o->offset == 0)
        status_text(text, sizeof(text));
    size_t len = strlen(text);
    size_t off = (size_t)o->offset;
    size_t nbytes = off < len ? len - off : 0;
    if (nbytes > _IO_READ_GET_NBYTES(msg))
        nbytes = _IO_READ_GET_NBYTES(msg);
    if (nbytes) {
        SETIOV(ctp->iov, text + off, nbytes);
        _IO_SET_READ_NBYTES(ctp, nbytes);
        o->offset += nbytes;
        return _RESMGR_NPARTS(1);
    }
    _IO_SET_READ_NBYTES(ctp, 0);
    return _RESMGR_NPARTS(0);
}

static int serve(void)
{
    unsigned chflags = _NTO_CHF_DISCONNECT;
    if (g_fixed)
        chflags |= _NTO_CHF_FIXED_PRIORITY;
    int chid = ChannelCreate(chflags);
    if (chid == -1) {
        ll_log("ChannelCreate: %s", strerror(errno));
        return 1;
    }
    dispatch_t *dpp = dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK);
    if (!dpp) {
        ll_log("dispatch_create_channel: %s", strerror(errno));
        return 1;
    }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.write = io_write;
    io_funcs.read = io_read;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof(rattr));
    rattr.nparts_max = 1;
    rattr.msg_max_size = 2048;
    if (resmgr_attach(dpp, &rattr, LL_DEV_PUMP, _FTYPE_ANY, 0, &connect_funcs, &io_funcs,
                      &attr) == -1) {
        ll_log("resmgr_attach %s: %s", LL_DEV_PUMP, strerror(errno));
        return 1;
    }
    ll_log("resource manager %s up, prio %d, priority inheritance %s", LL_DEV_PUMP,
           ll_get_self_prio(), g_fixed ? "OFF (_NTO_CHF_FIXED_PRIORITY)" : "on");

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        ctp = dispatch_block(ctp);
        if (!ctp)
            continue;
        while (ll_hb_hung())
            ll_sleep_us(10000);
        dispatch_handler(ctp);
    }
}

#else
/* ------------------------------------------------ Linux shim server */

static int serve(void)
{
    ll_server_t *srv = ll_server_attach(LL_SVC_PUMP, g_fixed ? LL_IPC_FIXED_PRIORITY : 0);
    if (!srv) {
        ll_log("attach %s: %s", LL_SVC_PUMP, strerror(errno));
        return 1;
    }
    ll_log("pump driver %s up, prio %d, priority inheritance %s", LL_SVC_PUMP,
           ll_get_self_prio(), g_fixed ? "OFF (fixed priority)" : "on");
    for (;;) {
        char buf[LL_MSG_MAX];
        ll_rcvinfo_t info;
        int rcvid = ll_receive(srv, buf, sizeof(buf), &info, -1);
        if (rcvid <= 0)
            continue;
        while (ll_hb_hung())
            ll_sleep_us(10000);
        ll_msghdr_t *h = (ll_msghdr_t *)buf;
        if (h->type == LL_MSG_PUMP_CMD) {
            ll_pump_cmd_t *c = (ll_pump_cmd_t *)buf;
            apply_rate(c->rate_ml_h, c->cycle_seq);
            ll_reply(srv, rcvid, 0, NULL, 0);
        } else {
            char text[160];
            int n = status_text(text, sizeof(text));
            ll_reply(srv, rcvid, 0, text, (size_t)n + 1);
        }
    }
}
#endif

int main(int argc, char **argv)
{
    ll_log_init("pumpdrv");
    ll_trace_open(0);
    st = ll_state_open(0);
    if (!st) {
        ll_log("no shared state (is the guardian running?)");
        return 1;
    }
    g_fixed = (int)ll_opt_long(argc, argv, "fixed", 0);
    ll_pin_self_cpu(LL_PUMP_CPU);
    if (ll_set_self_prio((int)ll_opt_long(argc, argv, "prio", LL_PRIO_PUMPDRV)) == -1)
        ll_log("warning: cannot set priority: %s", strerror(errno));
    ll_hb_init(st, LL_COMP_PUMPDRV);
    st->pump_last_cmd_ns = ll_now_ns();

    pthread_t th;
    pthread_create(&th, NULL, integrator, NULL);
    return serve();
}
