#define _GNU_SOURCE
#include "ll_trace.h"
#include "ll_common.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#if defined(__QNXNTO__)
#include <sys/neutrino.h>
#include <sys/trace.h>
#endif

#define LL_TRACE_MAGIC 0x4c4c5452u /* "LLTR" */
#define LL_TRACE_SHM "/lifeline_trace"

static ll_trace_ring_t *g_ring;

int ll_trace_open(int create)
{
    if (g_ring)
        return 0;
    int fd = shm_open(LL_TRACE_SHM, create ? (O_RDWR | O_CREAT) : O_RDWR, 0666);
    if (fd == -1)
        return -1;
    if (create && ftruncate(fd, sizeof(ll_trace_ring_t)) == -1) {
        close(fd);
        return -1;
    }
    void *p = mmap(NULL, sizeof(ll_trace_ring_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return -1;
    g_ring = p;
    if (create && g_ring->magic != LL_TRACE_MAGIC) {
        g_ring->cap = LL_TRACE_CAP;
        g_ring->head = 0;
        __atomic_store_n(&g_ring->magic, LL_TRACE_MAGIC, __ATOMIC_RELEASE);
    }
    return 0;
}

void ll_trace(uint16_t kind, const char *name, int64_t a, int64_t b)
{
    ll_trace_ring_t *r = g_ring;
    if (!r || r->magic != LL_TRACE_MAGIC)
        return;
    uint64_t idx = __atomic_fetch_add(&r->head, 1, __ATOMIC_ACQ_REL);
    ll_event_t *e = &r->ev[idx % LL_TRACE_CAP];
    __atomic_store_n(&e->seq, 0, __ATOMIC_RELEASE);
    e->t_ns = ll_now_ns();
    e->pid = (int32_t)getpid();
    e->tid = ll_gettid();
    e->prio = (int16_t)ll_get_self_prio();
    e->kind = kind;
    e->a = a;
    e->b = b;
    if (name) {
        strncpy(e->name, name, LL_TRACE_NAME_LEN - 1);
        e->name[LL_TRACE_NAME_LEN - 1] = '\0';
    } else {
        e->name[0] = '\0';
    }
    __atomic_store_n(&e->seq, idx + 1, __ATOMIC_RELEASE);

#if defined(__QNXNTO__)
    /* Mirror into the kernel trace so tracelogger captures line up. */
    char s[96];
    /* "ll <kind> <name> <a> <b> <prio>": the host parser (traceprinter.py)
     * relies on this exact shape */
    snprintf(s, sizeof(s), "ll %s %s %lld %lld %d", ll_ev_kind_name(kind),
             name && *name ? name : "-", (long long)a, (long long)b, (int)e->prio);
    TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, 100 + kind, s);
#endif
}

const char *ll_ev_kind_name(uint16_t kind)
{
    switch (kind) {
    case LL_EV_USER: return "user";
    case LL_EV_SEND: return "send";
    case LL_EV_RECEIVE: return "receive";
    case LL_EV_REPLY: return "reply";
    case LL_EV_SEND_DONE: return "send_done";
    case LL_EV_PULSE: return "pulse";
    case LL_EV_PRIO: return "prio";
    case LL_EV_SPAWN: return "spawn";
    case LL_EV_EXIT: return "exit";
    case LL_EV_INCIDENT: return "incident";
    default: return "unknown";
    }
}

int ll_trace_dump_jsonl(FILE *out, uint64_t since_ns)
{
    ll_trace_ring_t *r = g_ring;
    if (!r)
        return 0;
    uint64_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    uint64_t start = head > LL_TRACE_CAP ? head - LL_TRACE_CAP : 0;
    int n = 0;
    for (uint64_t i = start; i < head; i++) {
        ll_event_t e = r->ev[i % LL_TRACE_CAP];
        if (e.seq != i + 1)
            continue; /* overwritten or being written */
        if (e.t_ns < since_ns)
            continue;
        /* name is a fixed identifier from our own code: no escaping needed
         * beyond refusing quotes/backslashes. */
        for (char *c = e.name; *c; c++)
            if (*c == '"' || *c == '\\' || (unsigned char)*c < 0x20)
                *c = '_';
        fprintf(out,
                "{\"t\":%llu,\"kind\":\"%s\",\"pid\":%d,\"tid\":%d,\"prio\":%d,"
                "\"name\":\"%s\",\"a\":%lld,\"b\":%lld}\n",
                (unsigned long long)e.t_ns, ll_ev_kind_name(e.kind), e.pid, e.tid,
                e.prio, e.name, (long long)e.a, (long long)e.b);
        n++;
    }
    return n;
}
