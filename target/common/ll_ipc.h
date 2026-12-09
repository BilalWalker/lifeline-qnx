/*
 * Lifeline IPC: synchronous message passing with QNX semantics.
 *
 *   QNX  (ll_ipc_qnx.c):   name_attach / name_open / MsgSend / MsgReceive /
 *                          MsgReply / MsgSendPulse, channel created with
 *                          ChannelCreate so _NTO_CHF_FIXED_PRIORITY can be set.
 *   Linux (ll_ipc_linux.c): emulation over AF_UNIX SOCK_SEQPACKET sockets.
 *                          Emulates priority inheritance: before a send, the
 *                          client raises the server thread to its own priority
 *                          (what the QNX kernel does), unless the server channel
 *                          is fixed-priority. The server drops back on reply.
 *
 * Every send/receive/reply is also recorded in the flight recorder.
 */
#ifndef LL_IPC_H
#define LL_IPC_H

#include <stddef.h>
#include <stdint.h>

#define LL_IPC_FIXED_PRIORITY 0x1 /* disable priority inheritance */

#define LL_MSG_MAX 1024

/* Every Lifeline message starts with this header. Types start above QNX's
 * _IO_MAX so they can never be confused with resource-manager messages. */
typedef struct {
    uint16_t type;
    uint16_t subtype;
} ll_msghdr_t;

typedef struct {
    int is_pulse;
    int pulse_code;
    int pulse_value;
    int pid;   /* sender */
    int tid;
    int prio;  /* sender priority at send time */
} ll_rcvinfo_t;

typedef struct ll_server ll_server_t;

ll_server_t *ll_server_attach(const char *name, unsigned flags);
void ll_server_detach(ll_server_t *srv);

/* Receive one message or pulse. timeout_ms < 0 waits forever.
 * Returns rcvid > 0 for a message, 0 for a pulse, -1 on error/timeout
 * (errno == ETIMEDOUT for timeout). */
int ll_receive(ll_server_t *srv, void *buf, size_t len, ll_rcvinfo_t *info, int timeout_ms);
int ll_reply(ll_server_t *srv, int rcvid, int status, const void *buf, size_t len);

/* Client side. */
int ll_connect(const char *name); /* returns coid or -1 */
void ll_disconnect(int coid);
/* Returns the server's reply status (>= 0) or -1 on IPC failure. */
int ll_send(int coid, const void *smsg, size_t slen, void *rmsg, size_t rlen);
/* Non-blocking notification. code 0..127. */
int ll_pulse(int coid, int code, int value);

#endif
