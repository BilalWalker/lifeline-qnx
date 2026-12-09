/*
 * Lifeline flight recorder: a lock-free event ring in shared memory that
 * every component writes into. The guardian snapshots it the moment a timing
 * contract breaks, so an incident always comes with the last few hundred
 * milliseconds of evidence.
 *
 * On QNX every event is also inserted into the kernel trace stream with
 * TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT), so app events line up with the
 * kernel's own scheduling events in a tracelogger capture.
 */
#ifndef LL_TRACE_H
#define LL_TRACE_H

#include <stdint.h>
#include <stdio.h>

enum ll_ev_kind {
    LL_EV_USER = 1,    /* named marker: cycle_start, burst_start, ... */
    LL_EV_SEND,        /* client starts MsgSend to peer (name) */
    LL_EV_RECEIVE,     /* server received msg from (a=pid, b=tid) */
    LL_EV_REPLY,       /* server replied to (a=pid, b=tid) */
    LL_EV_SEND_DONE,   /* client got reply; a = round trip ns */
    LL_EV_PULSE,       /* pulse sent: name=peer, a=code */
    LL_EV_PRIO,        /* thread priority changed: a=old, b=new */
    LL_EV_SPAWN,       /* guardian started component name: a=pid */
    LL_EV_EXIT,        /* guardian saw component exit: a=pid, b=status */
    LL_EV_INCIDENT,    /* contract violation: name=contract, a=measured us, b=limit us */
};

#define LL_TRACE_NAME_LEN 24

typedef struct {
    volatile uint64_t seq;   /* index+1 once fully written; 0 = empty */
    uint64_t t_ns;
    int32_t pid;
    int32_t tid;
    int16_t prio;
    uint16_t kind;
    uint32_t _pad;
    int64_t a;
    int64_t b;
    char name[LL_TRACE_NAME_LEN];
} ll_event_t;

#define LL_TRACE_CAP 16384 /* ~1 s of full-rate events */

typedef struct {
    uint32_t magic;
    uint32_t cap;
    volatile uint64_t head; /* next index to write (monotonic) */
    ll_event_t ev[LL_TRACE_CAP];
} ll_trace_ring_t;

/* Map (create if needed) the ring. Safe to call many times. */
int ll_trace_open(int create);
/* Record an event from the calling thread. No-op if ring not mapped. */
void ll_trace(uint16_t kind, const char *name, int64_t a, int64_t b);
/* Shorthand for user markers. */
#define ll_mark(name, a, b) ll_trace(LL_EV_USER, (name), (a), (b))

/* Write events with t_ns >= since_ns as JSON lines. Returns count. */
int ll_trace_dump_jsonl(FILE *out, uint64_t since_ns);

const char *ll_ev_kind_name(uint16_t kind);

#endif
