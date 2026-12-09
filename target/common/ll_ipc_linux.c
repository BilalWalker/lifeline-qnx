/*
 * Linux emulation of QNX message passing for development, CI and the Docker
 * demo. See ll_ipc.h. Not used in the QNX build.
 */
#define _GNU_SOURCE
#include "ll_ipc.h"
#include "ll_common.h"
#include "ll_trace.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum { FR_MSG = 1, FR_PULSE = 2, FR_REPLY = 3, FR_HELLO = 4 };

typedef struct {
    uint32_t kind;
    int32_t pid, tid, prio;
    int32_t code, value; /* pulse code/value or reply status */
    uint32_t len;
} frame_t;

#define MAX_CLIENTS 32
#define MAX_COIDS 64

struct ll_server {
    int lfd;
    int clients[MAX_CLIENTS];
    int nclients;
    unsigned flags;
    int base_prio;
    int tid;
    char name[64];
    int boosted;
    /* who we are serving right now (for trace) */
    int cur_pid, cur_tid;
};

/* client side: per-coid info about the server */
typedef struct {
    int fd;
    int server_tid;
    int server_fixed;
    char name[LL_TRACE_NAME_LEN];
} coid_t;

static coid_t g_coids[MAX_COIDS];

static void addr_for(const char *name, struct sockaddr_un *a, socklen_t *alen)
{
    memset(a, 0, sizeof(*a));
    a->sun_family = AF_UNIX;
    /* abstract namespace: leading NUL, no file on disk */
    int n = snprintf(a->sun_path + 1, sizeof(a->sun_path) - 1, "lifeline/%s", name);
    *alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
}

static int send_frame(int fd, const frame_t *f, const void *payload)
{
    char buf[sizeof(frame_t) + LL_MSG_MAX];
    if (f->len > LL_MSG_MAX) {
        errno = EMSGSIZE;
        return -1;
    }
    memcpy(buf, f, sizeof(*f));
    if (f->len)
        memcpy(buf + sizeof(*f), payload, f->len);
    ssize_t n;
    do {
        n = send(fd, buf, sizeof(*f) + f->len, MSG_NOSIGNAL);
    } while (n == -1 && errno == EINTR);
    return n == -1 ? -1 : 0;
}

/* Returns payload length, 0 on orderly close (with f->kind == 0), -1 on error */
static int recv_frame(int fd, frame_t *f, void *payload, size_t cap)
{
    char buf[sizeof(frame_t) + LL_MSG_MAX];
    ssize_t n;
    do {
        n = recv(fd, buf, sizeof(buf), 0);
    } while (n == -1 && errno == EINTR);
    if (n <= 0) {
        memset(f, 0, sizeof(*f));
        return n == 0 ? 0 : -1;
    }
    if ((size_t)n < sizeof(*f)) {
        errno = EPROTO;
        return -1;
    }
    memcpy(f, buf, sizeof(*f));
    size_t plen = (size_t)n - sizeof(*f);
    if (plen > cap)
        plen = cap;
    if (plen)
        memcpy(payload, buf + sizeof(*f), plen);
    return (int)plen;
}

ll_server_t *ll_server_attach(const char *name, unsigned flags)
{
    ll_server_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    s->lfd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (s->lfd == -1)
        goto fail;
    struct sockaddr_un a;
    socklen_t alen;
    addr_for(name, &a, &alen);
    if (bind(s->lfd, (struct sockaddr *)&a, alen) == -1)
        goto fail;
    if (listen(s->lfd, 16) == -1)
        goto fail;
    s->flags = flags;
    s->base_prio = ll_get_self_prio();
    s->tid = ll_gettid();
    snprintf(s->name, sizeof(s->name), "%s", name);
    return s;
fail:
    if (s->lfd >= 0)
        close(s->lfd);
    free(s);
    return NULL;
}

void ll_server_detach(ll_server_t *s)
{
    if (!s)
        return;
    for (int i = 0; i < s->nclients; i++)
        close(s->clients[i]);
    close(s->lfd);
    free(s);
}

static void drop_client(ll_server_t *s, int idx)
{
    close(s->clients[idx]);
    s->clients[idx] = s->clients[--s->nclients];
}

static int set_tid_prio(int tid, int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    return sched_setscheduler(tid, SCHED_FIFO, &sp);
}

int ll_receive(ll_server_t *s, void *buf, size_t len, ll_rcvinfo_t *info, int timeout_ms)
{
    uint64_t deadline = timeout_ms >= 0 ? ll_now_ns() + (uint64_t)timeout_ms * 1000000ull : 0;
    for (;;) {
        struct pollfd pfd[MAX_CLIENTS + 1];
        pfd[0].fd = s->lfd;
        pfd[0].events = POLLIN;
        for (int i = 0; i < s->nclients; i++) {
            pfd[i + 1].fd = s->clients[i];
            pfd[i + 1].events = POLLIN;
        }
        int wait = -1;
        if (timeout_ms >= 0) {
            uint64_t now = ll_now_ns();
            if (now >= deadline) {
                errno = ETIMEDOUT;
                return -1;
            }
            wait = (int)((deadline - now + 999999ull) / 1000000ull);
        }
        int n = poll(pfd, (nfds_t)(s->nclients + 1), wait);
        if (n == -1) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0) {
            errno = ETIMEDOUT;
            return -1;
        }
        if (pfd[0].revents & POLLIN) {
            int c = accept4(s->lfd, NULL, NULL, SOCK_CLOEXEC);
            if (c >= 0) {
                if (s->nclients >= MAX_CLIENTS) {
                    close(c);
                } else {
                    frame_t hello = { .kind = FR_HELLO, .pid = getpid(), .tid = s->tid,
                                      .prio = s->base_prio,
                                      .code = (s->flags & LL_IPC_FIXED_PRIORITY) ? 1 : 0 };
                    send_frame(c, &hello, NULL);
                    s->clients[s->nclients++] = c;
                }
            }
        }
        for (int i = 0; i < s->nclients; i++) {
            if (!(pfd[i + 1].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            frame_t f;
            int plen = recv_frame(s->clients[i], &f, buf, len);
            if (plen < 0 || f.kind == 0) {
                drop_client(s, i);
                /* pfd indices no longer line up; re-poll */
                break;
            }
            memset(info, 0, sizeof(*info));
            info->pid = f.pid;
            info->tid = f.tid;
            info->prio = f.prio;
            if (f.kind == FR_PULSE) {
                info->is_pulse = 1;
                info->pulse_code = f.code;
                info->pulse_value = f.value;
                return 0;
            }
            if (f.kind == FR_MSG) {
                /* If the client boosted us (inheritance), we are already
                 * running at its priority. Record what we run at. */
                int cur = ll_get_self_prio();
                s->boosted = cur != s->base_prio;
                if (s->boosted)
                    ll_trace(LL_EV_PRIO, "boost", s->base_prio, cur);
                s->cur_pid = f.pid;
                s->cur_tid = f.tid;
                ll_trace(LL_EV_RECEIVE, s->name, f.pid, f.tid);
                return s->clients[i];
            }
        }
    }
}

int ll_reply(ll_server_t *s, int rcvid, int status, const void *buf, size_t len)
{
    frame_t f = { .kind = FR_REPLY, .pid = getpid(), .tid = ll_gettid(),
                  .prio = ll_get_self_prio(), .code = status, .len = (uint32_t)len };
    ll_trace(LL_EV_REPLY, s->name, s->cur_pid, s->cur_tid);
    int rc = send_frame(rcvid, &f, buf);
    if (s->boosted) {
        /* drop back to our own priority, like the QNX kernel does on reply */
        int old = ll_get_self_prio();
        /* record first: dropping priority can get us preempted at once */
        ll_trace(LL_EV_PRIO, "unboost", old, s->base_prio);
        ll_set_self_prio(s->base_prio);
        s->boosted = 0;
    }
    return rc;
}

int ll_connect(const char *name)
{
    int slot = -1;
    for (int i = 0; i < MAX_COIDS; i++)
        if (g_coids[i].fd <= 0) {
            slot = i;
            break;
        }
    if (slot < 0) {
        errno = EMFILE;
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd == -1)
        return -1;
    struct sockaddr_un a;
    socklen_t alen;
    addr_for(name, &a, &alen);
    if (connect(fd, (struct sockaddr *)&a, alen) == -1) {
        close(fd);
        return -1;
    }
    frame_t hello;
    char dummy[4];
    if (recv_frame(fd, &hello, dummy, sizeof(dummy)) < 0 || hello.kind != FR_HELLO) {
        close(fd);
        errno = EPROTO;
        return -1;
    }
    g_coids[slot].fd = fd;
    g_coids[slot].server_tid = hello.tid;
    g_coids[slot].server_fixed = hello.code;
    snprintf(g_coids[slot].name, sizeof(g_coids[slot].name), "%s", name);
    return slot + 1; /* coids start at 1 */
}

void ll_disconnect(int coid)
{
    if (coid < 1 || coid > MAX_COIDS)
        return;
    coid_t *c = &g_coids[coid - 1];
    if (c->fd > 0)
        close(c->fd);
    memset(c, 0, sizeof(*c));
}

int ll_send(int coid, const void *smsg, size_t slen, void *rmsg, size_t rlen)
{
    if (coid < 1 || coid > MAX_COIDS || g_coids[coid - 1].fd <= 0) {
        errno = EBADF;
        return -1;
    }
    coid_t *c = &g_coids[coid - 1];
    int myprio = ll_get_self_prio();
    uint64_t t0 = ll_now_ns();
    ll_trace(LL_EV_SEND, c->name, 0, 0);

    /* Priority inheritance emulation: the QNX kernel runs the receiving
     * thread at the sender's priority (higher or lower than its own) until
     * it replies. We do the same before sending. */
    if (!c->server_fixed && myprio > 0)
        set_tid_prio(c->server_tid, myprio);

    frame_t f = { .kind = FR_MSG, .pid = getpid(), .tid = ll_gettid(), .prio = myprio,
                  .len = (uint32_t)slen };
    if (send_frame(c->fd, &f, smsg) == -1)
        return -1;
    frame_t r;
    int plen = recv_frame(c->fd, &r, rmsg, rlen);
    if (plen < 0 || r.kind != FR_REPLY) {
        if (plen >= 0)
            errno = ECONNRESET;
        return -1;
    }
    ll_trace(LL_EV_SEND_DONE, c->name, (int64_t)(ll_now_ns() - t0), r.code);
    return r.code;
}

int ll_pulse(int coid, int code, int value)
{
    if (coid < 1 || coid > MAX_COIDS || g_coids[coid - 1].fd <= 0) {
        errno = EBADF;
        return -1;
    }
    coid_t *c = &g_coids[coid - 1];
    frame_t f = { .kind = FR_PULSE, .pid = getpid(), .tid = ll_gettid(),
                  .prio = ll_get_self_prio(), .code = code, .value = value };
    return send_frame(c->fd, &f, NULL);
}
