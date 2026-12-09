/*
 * QNX 8.0 native message passing. See ll_ipc.h.
 *
 * The channel is created explicitly with ChannelCreate() and wrapped in a
 * dispatch handle so name_attach() publishes it under /dev/name/local/<name>.
 * That is what lets LL_IPC_FIXED_PRIORITY map onto _NTO_CHF_FIXED_PRIORITY,
 * which turns off the kernel's priority inheritance for this server.
 */
#if defined(__QNXNTO__)

#include "ll_ipc.h"
#include "ll_common.h"
#include "ll_trace.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/dispatch.h>
#include <sys/iomsg.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>

struct ll_server {
    name_attach_t *att;
    dispatch_t *dpp;
    int chid;
    char name[64];
    int cur_pid, cur_tid;
};

ll_server_t *ll_server_attach(const char *name, unsigned flags)
{
    ll_server_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    unsigned chflags = _NTO_CHF_DISCONNECT;
    if (flags & LL_IPC_FIXED_PRIORITY)
        chflags |= _NTO_CHF_FIXED_PRIORITY;
    s->chid = ChannelCreate(chflags);
    if (s->chid == -1)
        goto fail;
    s->dpp = dispatch_create_channel(s->chid, DISPATCH_FLAG_NOLOCK);
    if (!s->dpp)
        goto fail;
    s->att = name_attach(s->dpp, name, 0);
    if (!s->att)
        goto fail;
    snprintf(s->name, sizeof(s->name), "%s", name);
    return s;
fail:
    if (s->dpp)
        dispatch_destroy(s->dpp);
    else if (s->chid > 0)
        ChannelDestroy(s->chid);
    free(s);
    return NULL;
}

void ll_server_detach(ll_server_t *s)
{
    if (!s)
        return;
    name_detach(s->att, 0);
    dispatch_destroy(s->dpp);
    free(s);
}

typedef union {
    uint16_t type;
    struct _pulse pulse;
    ll_msghdr_t ll;
    char raw[LL_MSG_MAX];
} rxbuf_t;

int ll_receive(ll_server_t *s, void *buf, size_t len, ll_rcvinfo_t *info, int timeout_ms)
{
    for (;;) {
        rxbuf_t rx;
        struct _msg_info mi;
        if (timeout_ms >= 0) {
            uint64_t ns = (uint64_t)timeout_ms * 1000000ull;
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL);
        }
        int rcvid = MsgReceive(s->chid, &rx, sizeof(rx), &mi);
        if (rcvid == -1)
            return -1; /* errno ETIMEDOUT on timeout */

        if (rcvid == 0) {
            if (rx.pulse.code == _PULSE_CODE_DISCONNECT) {
                ConnectDetach(rx.pulse.scoid);
                continue;
            }
            if (rx.pulse.code < 0)
                continue; /* other kernel pulses */
            memset(info, 0, sizeof(*info));
            info->is_pulse = 1;
            info->pulse_code = rx.pulse.code;
            info->pulse_value = rx.pulse.value.sival_int;
            /* QNX 8's struct _pulse carries no priority; the receive info
             * does (the pulse was queued at the sender's priority) */
            info->prio = mi.priority;
            return 0;
        }

        /* name_open() sends an _IO_CONNECT; accept it. Refuse other
         * resource-manager traffic. */
        if (rx.type == _IO_CONNECT) {
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (rx.type > _IO_BASE && rx.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);
            continue;
        }

        memset(info, 0, sizeof(*info));
        info->pid = mi.pid;
        info->tid = mi.tid;
        info->prio = mi.priority;
        size_t n = (size_t)mi.msglen < len ? (size_t)mi.msglen : len;
        memcpy(buf, &rx, n < sizeof(rx) ? n : sizeof(rx));
        s->cur_pid = mi.pid;
        s->cur_tid = mi.tid;
        /* ll_trace records our *current* priority: with inheritance this is
         * the client's, with _NTO_CHF_FIXED_PRIORITY it is our own. */
        ll_trace(LL_EV_RECEIVE, s->name, mi.pid, mi.tid);
        return rcvid;
    }
}

int ll_reply(ll_server_t *s, int rcvid, int status, const void *buf, size_t len)
{
    ll_trace(LL_EV_REPLY, s->name, s->cur_pid, s->cur_tid);
    return MsgReply(rcvid, status, buf, len);
}

#define MAX_COIDS 64
static char g_names[MAX_COIDS][LL_TRACE_NAME_LEN];
static int g_coid_map[MAX_COIDS];

int ll_connect(const char *name)
{
    int coid = name_open(name, 0);
    if (coid == -1)
        return -1;
    for (int i = 0; i < MAX_COIDS; i++) {
        if (g_coid_map[i] == 0) {
            g_coid_map[i] = coid;
            snprintf(g_names[i], sizeof(g_names[i]), "%s", name);
            break;
        }
    }
    return coid;
}

static const char *coid_name(int coid)
{
    for (int i = 0; i < MAX_COIDS; i++)
        if (g_coid_map[i] == coid)
            return g_names[i];
    return "?";
}

void ll_disconnect(int coid)
{
    for (int i = 0; i < MAX_COIDS; i++)
        if (g_coid_map[i] == coid)
            g_coid_map[i] = 0;
    name_close(coid);
}

int ll_send(int coid, const void *smsg, size_t slen, void *rmsg, size_t rlen)
{
    const char *peer = coid_name(coid);
    uint64_t t0 = ll_now_ns();
    ll_trace(LL_EV_SEND, peer, 0, 0);
    int rc = (int)MsgSend(coid, smsg, slen, rmsg, rlen);
    ll_trace(LL_EV_SEND_DONE, peer, (int64_t)(ll_now_ns() - t0), rc);
    return rc;
}

int ll_pulse(int coid, int code, int value)
{
    /* -1: deliver at the sending thread's priority */
    return MsgSendPulse(coid, -1, code, value);
}

#endif /* __QNXNTO__ */
