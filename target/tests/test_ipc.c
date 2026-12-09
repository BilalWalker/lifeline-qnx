/*
 * IPC self-test: message round trip, pulses, and priority inheritance.
 * Runs on both the Linux shim and QNX. Needs permission to use SCHED_FIFO
 * (root, or Docker --cap-add SYS_NICE) for the inheritance checks.
 */
#include "ll_common.h"
#include "ll_ipc.h"
#include "ll_trace.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond, ...)                                                   \
    do {                                                                   \
        if (cond) {                                                        \
            printf("  ok   ");                                             \
        } else {                                                           \
            printf("  FAIL ");                                             \
            failures++;                                                    \
        }                                                                  \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                      \
    } while (0)

typedef struct {
    ll_msghdr_t hdr;
    int value;
} req_t;

typedef struct {
    int value;
    int server_prio; /* priority the server ran at while handling */
} rep_t;

/* Server: echoes value+1, reports the priority it handled the message at. */
static void server(const char *name, unsigned flags)
{
    ll_set_self_prio(10);
    ll_server_t *s = ll_server_attach(name, flags);
    if (!s) {
        perror("attach");
        exit(2);
    }
    for (;;) {
        char buf[LL_MSG_MAX];
        ll_rcvinfo_t info;
        int rcvid = ll_receive(s, buf, sizeof(buf), &info, 5000);
        if (rcvid < 0)
            exit(0);
        if (rcvid == 0) {
            if (info.pulse_code == 99)
                exit(0);
            continue;
        }
        req_t *rq = (req_t *)buf;
        rep_t rp = { rq->value + 1, ll_get_self_prio() };
        ll_reply(s, rcvid, 0, &rp, sizeof(rp));
    }
}

static pid_t spawn_server(const char *name, unsigned flags)
{
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) {
        server(name, flags);
        exit(0);
    }
    /* wait for it to attach */
    for (int i = 0; i < 200; i++) {
        int coid = ll_connect(name);
        if (coid > 0) {
            ll_disconnect(coid);
            return p;
        }
        ll_sleep_us(5000);
    }
    return p;
}

static void run_case(const char *name, unsigned flags, int expect_inherit)
{
    pid_t p = spawn_server(name, flags);
    int coid = ll_connect(name);
    CHECK(coid > 0, "%s: connect", name);
    if (coid <= 0)
        return;

    req_t rq = { { 0x4100, 0 }, 41 };
    rep_t rp = { 0, 0 };
    int rc = ll_send(coid, &rq, sizeof(rq), &rp, sizeof(rp));
    CHECK(rc == 0 && rp.value == 42, "%s: round trip (rc=%d value=%d)", name, rc, rp.value);

    if (expect_inherit)
        CHECK(rp.server_prio == 40, "%s: server inherited client prio 40 (ran at %d)", name,
              rp.server_prio);
    else
        CHECK(rp.server_prio == 10, "%s: fixed-priority server stayed at 10 (ran at %d)", name,
              rp.server_prio);

    /* QNX inheritance also floats a server *down* to a lower-priority
     * client; a fixed-priority server always runs at its own priority. */
    ll_set_self_prio(5);
    rc = ll_send(coid, &rq, sizeof(rq), &rp, sizeof(rp));
    CHECK(rc == 0 && rp.server_prio == (expect_inherit ? 5 : 10),
          "%s: low-prio client served at %d (expected %d)", name, rp.server_prio,
          expect_inherit ? 5 : 10);
    ll_set_self_prio(40);

    CHECK(ll_pulse(coid, 99, 0) == 0, "%s: pulse delivered", name);
    int status;
    waitpid(p, &status, 0);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "%s: server exited on pulse", name);
    ll_disconnect(coid);
}

int main(void)
{
    ll_log_init("test_ipc");
    ll_trace_open(1);
    printf("Lifeline IPC self-test (%s)\n", LL_PLATFORM);

    if (ll_set_self_prio(40) == -1) {
        printf("  SKIP need SCHED_FIFO permission (run as root / --cap-add SYS_NICE): %s\n",
               strerror(errno));
        return 77;
    }
    CHECK(ll_get_self_prio() == 40, "client runs SCHED_FIFO 40");

    char n1[64], n2[64];
    snprintf(n1, sizeof(n1), "test_inherit_%d", (int)getpid());
    snprintf(n2, sizeof(n2), "test_fixed_%d", (int)getpid());
    run_case(n1, 0, 1);
    run_case(n2, LL_IPC_FIXED_PRIORITY, 0);

    int n = ll_trace_dump_jsonl(stdout, 0);
    CHECK(n > 0, "flight recorder captured %d events", n);

    printf("%s (%d failure%s)\n", failures ? "FAILED" : "PASSED", failures,
           failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
