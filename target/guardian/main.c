/*
 * guardian - Lifeline's supervisor.
 *
 *  * spawns the pump components and restarts any that die (crash isolation:
 *    on QNX a driver or controller is just another process);
 *  * declares a component hung when its heartbeat pulses stop, kills it and
 *    restarts it;
 *  * watches the timing contracts from contracts.toml against the doser's
 *    cycle records, every 100 ms;
 *  * on a violation opens an incident and, 200 ms later, snapshots the flight
 *    recorder (the event ring) around it - plus, on QNX, a kernel trace;
 *  * executes control requests from agentd (restart, kill, hang, set).
 *
 * Usage: guardian [--contracts=PATH] [--bindir=DIR] [--log=0|1]
 */
#include "ll_common.h"
#include "ll_contracts.h"
#include "ll_trace.h"
#include "lifeline.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static ll_state_t *st;
static char g_bindir[256];
static int g_ktrace; /* capture a kernel trace with each incident (QNX) */
/* Planned restarts (control requests) open a short maintenance window in
 * which dose-cycle contracts are not judged: the reconnect is expected. */
static uint64_t g_maint_until_ns;
#define MAINT_NS 800000000ull

typedef struct {
    int requested_restart; /* death was asked for: do not count as a crash */
    uint64_t respawn_after_ns;
    int awaiting_first_hb;
} comp_ctl_t;

static comp_ctl_t g_ctl[LL_NCOMP];

/* ------------------------------------------------------------ spawning */

static int spawn_comp(int idx)
{
    ll_comp_t *c = &st->comp[idx];
    char path[320], fixed[32];
    snprintf(path, sizeof(path), "%s/%s", g_bindir, ll_comp_name(idx));
    snprintf(fixed, sizeof(fixed), "--fixed=%d", st->cfg_fixed_priority);
    char *argv[] = { path, idx == LL_COMP_PUMPDRV ? fixed : NULL, NULL };

    c->hang_requested = 0;
    pid_t pid;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) {
        ll_log("spawn %s failed: %s", path, strerror(rc));
        c->state = LL_CS_FAILED;
        return -1;
    }
    c->pid = pid;
    c->state = LL_CS_RUNNING;
    c->started_ns = ll_now_ns();
    c->last_hb_ns = c->started_ns;
    g_ctl[idx].awaiting_first_hb = 1;
    ll_trace(LL_EV_SPAWN, c->name, pid, 0);
    ll_log("started %s pid %d%s", c->name, (int)pid,
           idx == LL_COMP_PUMPDRV && st->cfg_fixed_priority ? " (fixed priority channel)" : "");
    return 0;
}

static int comp_by_pid(pid_t pid)
{
    for (int i = 0; i < LL_NCOMP; i++)
        if (st->comp[i].pid == pid)
            return i;
    return -1;
}

static int comp_by_name(const char *name)
{
    for (int i = 0; i < LL_NCOMP; i++)
        if (!strcmp(ll_comp_name(i), name))
            return i;
    return -1;
}

static void reap(void)
{
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        int idx = comp_by_pid(pid);
        if (idx < 0)
            continue;
        ll_comp_t *c = &st->comp[idx];
        c->died_ns = ll_now_ns();
        c->pid = 0;
        ll_trace(LL_EV_EXIT, c->name, pid, status);
        if (g_ctl[idx].requested_restart) {
            ll_log("%s (pid %d) stopped for restart", c->name, (int)pid);
        } else {
            c->restarts++;
            if (WIFSIGNALED(status))
                ll_log("%s (pid %d) CRASHED: signal %d - restarting", c->name, (int)pid,
                       WTERMSIG(status));
            else
                ll_log("%s (pid %d) exited with %d - restarting", c->name, (int)pid,
                       WEXITSTATUS(status));
        }
        g_ctl[idx].requested_restart = 0;
        c->state = LL_CS_RESTARTING;
        spawn_comp(idx);
    }
}

static void kill_comp(int idx, int requested)
{
    ll_comp_t *c = &st->comp[idx];
    if (c->pid > 0) {
        g_ctl[idx].requested_restart = requested;
        if (requested)
            g_maint_until_ns = ll_now_ns() + MAINT_NS;
        kill(c->pid, SIGKILL);
    }
}

/* ------------------------------------------------------------ incidents */

typedef struct {
    int active;
    uint64_t trigger_ns;
    uint64_t dump_at_ns;
    int contract;
    uint32_t measured_us;
    uint64_t cycle_seq;
    char id[16];
    pid_t ktrace_pid;
    /* configuration when the contract broke, not when the files are
     * written: a fix applied in between must not relabel the incident */
    int fixed_priority, telemetry_burst_us, telemetry_period_us, pump_xfer_us, sensor_occlusion;
} pending_t;

static pending_t g_pend;

static void json_comps(FILE *f)
{
    fprintf(f, "\"components\":[");
    for (int i = 0; i < LL_NCOMP; i++) {
        ll_comp_t *c = &st->comp[i];
        fprintf(f, "%s{\"name\":\"%s\",\"pid\":%d,\"prio\":%d,\"restarts\":%u,\"hangs\":%u}",
                i ? "," : "", c->name, c->pid, c->prio, c->restarts, c->hangs);
    }
    fprintf(f, "]");
}

static void open_incident(int k, uint32_t measured_us, uint64_t seq, uint64_t t_ns)
{
    ll_contract_t *c = &st->contract[k];
    uint64_t now = ll_now_ns();
    if (g_pend.active)
        return;
    if (c->last_violation_ns && now - c->last_violation_ns < 3000000000ull)
        return; /* one incident per contract per 3 s */
    c->last_violation_ns = now;
    st->incidents_total++;
    g_pend.active = 1;
    g_pend.trigger_ns = t_ns ? t_ns : now;
    g_pend.dump_at_ns = now + 200000000ull;
    g_pend.contract = k;
    g_pend.measured_us = measured_us;
    g_pend.cycle_seq = seq;
    g_pend.fixed_priority = st->cfg_fixed_priority;
    g_pend.telemetry_burst_us = st->cfg_telemetry_burst_us;
    g_pend.telemetry_period_us = st->cfg_telemetry_period_us;
    g_pend.pump_xfer_us = st->cfg_pump_xfer_us;
    g_pend.sensor_occlusion = st->cfg_sensor_occlusion;
    snprintf(g_pend.id, sizeof(g_pend.id), "INC-%04llu", (unsigned long long)st->incidents_total);
    snprintf(st->last_incident, sizeof(st->last_incident), "%s", g_pend.id);
    ll_trace(LL_EV_INCIDENT, c->name, measured_us, c->limit_us);
    ll_log("INCIDENT %s: contract '%s' broken: %u us > %u us (cycle %llu) - recording",
           g_pend.id, c->name, measured_us, c->limit_us, (unsigned long long)seq);

#if defined(__QNXNTO__)
    if (g_ktrace) {
        /* Kernel trace of the next 500 ms: the bug recurs every telemetry
         * burst, so the capture catches it in the act. */
        char out[320];
        snprintf(out, sizeof(out), "%s/incidents/%s.kev", ll_rundir(), g_pend.id);
        char *argv[] = { "tracelogger", "-n", "0", "-s", "0.5", "-f", out, NULL };
        if (posix_spawnp(&g_pend.ktrace_pid, "tracelogger", NULL, NULL, argv, environ) != 0)
            g_pend.ktrace_pid = 0;
    }
#endif
}

/* Incident retention. Every incident keeps a JSON summary and the flight
 * recorder; the kernel trace (~2 MB each) only for the newest few. Without a
 * bound, a fault that recurs for an hour fills the target's storage. */
#define KEEP_INCIDENTS 50
#define KEEP_KTRACES   10

static void prune_incidents(unsigned long long newest)
{
    char dir[320];
    snprintf(dir, sizeof(dir), "%s/incidents", ll_rundir());
    DIR *d = opendir(dir);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d))) {
        unsigned long long n;
        int len = 0;
        if (sscanf(de->d_name, "INC-%llu%n", &n, &len) != 1 || n > newest)
            continue;
        const char *ext = de->d_name + len;
        int is_kev = strcmp(ext, ".kev") == 0;
        if (newest - n < (is_kev ? KEEP_KTRACES : KEEP_INCIDENTS))
            continue;
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
        unlink(path);
    }
    closedir(d);
}

/* Write to <path>.tmp and rename, so readers never see a partial file. */
static FILE *open_atomic(const char *path, char *tmp, size_t tmplen)
{
    snprintf(tmp, tmplen, "%s.tmp", path);
    return fopen(tmp, "w");
}

static void close_atomic(FILE *f, const char *tmp, const char *path)
{
    int bad = ferror(f);
    if (fclose(f) != 0 || bad) {
        unlink(tmp);
        ll_log("cannot write %s (storage full?)", path);
        return;
    }
    rename(tmp, path);
}

static void finish_incident(void)
{
    char tmp[340];
    ll_contract_t *c = &st->contract[g_pend.contract];
    char path[320];
    snprintf(path, sizeof(path), "%s/incidents/%s.events.jsonl", ll_rundir(), g_pend.id);
    prune_incidents(st->incidents_total);
    FILE *f = open_atomic(path, tmp, sizeof(tmp));
    int n = 0;
    if (f) {
        n = ll_trace_dump_jsonl(f, g_pend.trigger_ns - 400000000ull);
        close_atomic(f, tmp, path);
    }
    snprintf(path, sizeof(path), "%s/incidents/%s.json", ll_rundir(), g_pend.id);
    f = open_atomic(path, tmp, sizeof(tmp));
    if (f) {
        fprintf(f, "{\"id\":\"%s\",\"contract\":\"%s\",\"measured_us\":%u,\"limit_us\":%u,",
                g_pend.id, c->name, g_pend.measured_us, c->limit_us);
        fprintf(f, "\"t_ns\":%llu,\"cycle_seq\":%llu,\"platform\":\"%s\",",
                (unsigned long long)g_pend.trigger_ns, (unsigned long long)g_pend.cycle_seq,
                LL_PLATFORM);
        fprintf(f,
                "\"config\":{\"fixed_priority\":%d,\"telemetry_burst_us\":%d,"
                "\"telemetry_period_us\":%d,\"pump_xfer_us\":%d,\"sensor_occlusion\":%d},",
                g_pend.fixed_priority, g_pend.telemetry_burst_us, g_pend.telemetry_period_us,
                g_pend.pump_xfer_us, g_pend.sensor_occlusion);
        json_comps(f);
        fprintf(f, ",\"flight_events\":%d,\"events_file\":\"%s.events.jsonl\",", n, g_pend.id);
        fprintf(f, "\"kernel_trace\":%s%s%s}\n", g_pend.ktrace_pid ? "\"" : "",
                g_pend.ktrace_pid ? g_pend.id : "null", g_pend.ktrace_pid ? ".kev\"" : "");
        close_atomic(f, tmp, path);
    }
    ll_log("incident %s recorded: %d flight-recorder events", g_pend.id, n);
    g_pend.active = 0;
}

/* ------------------------------------------------------------ contracts */

static uint64_t g_seen_cycle;

static void check_contracts(void)
{
    uint64_t head = __atomic_load_n(&st->cycle_head, __ATOMIC_ACQUIRE);
    if (g_seen_cycle == 0 || head - g_seen_cycle > LL_CYCLES)
        g_seen_cycle = head > 10 ? head - 10 : 0;

    ll_contract_t *kc = &st->contract[LL_K_DOSE_CYCLE];
    ll_contract_t *kp = &st->contract[LL_K_DOSE_PERIOD];
    uint32_t worst_lat = 0, worst_jit = 0, late_lat = 0, late_jit = 0;
    uint64_t lat_seq = 0, jit_seq = 0, lat_t = 0, jit_t = 0;
    /* ignore the first second after a doser (re)start: connections, page
     * faults and the restart gap itself are not steady-state timing */
    uint64_t settle_ns = st->comp[LL_COMP_DOSER].started_ns + 1000000000ull;
    for (uint64_t i = g_seen_cycle; i < head; i++) {
        ll_cycle_t *cy = &st->cycles[i % LL_CYCLES];
        if (cy->t_start_ns < settle_ns || cy->t_start_ns < g_maint_until_ns)
            continue;
        uint32_t lat = cy->latency_ns / 1000;
        int64_t dev = (int64_t)cy->period_ns / 1000 - (int64_t)kp->nominal_us;
        uint32_t jit = (uint32_t)(dev < 0 ? -dev : dev);
        late_lat += lat > kc->limit_us;
        late_jit += jit > kp->limit_us;
        if (lat > worst_lat) {
            worst_lat = lat;
            lat_seq = cy->seq;
            lat_t = cy->t_start_ns;
        }
        if (jit > worst_jit) {
            worst_jit = jit;
            jit_seq = cy->seq;
            jit_t = cy->t_start_ns;
        }
    }
    g_seen_cycle = head;

    /* ok/worst describe the last second (10 checks), so a dashboard or the
     * AI sees a steady verdict instead of one that flickers every 100 ms */
    static uint32_t win_lat[10], win_jit[10], win_late_lat[10], win_late_jit[10];
    static unsigned win_i;
    win_lat[win_i % 10] = worst_lat;
    win_jit[win_i % 10] = worst_jit;
    win_late_lat[win_i % 10] = late_lat;
    win_late_jit[win_i % 10] = late_jit;
    win_i++;
    uint32_t w1_lat = 0, w1_jit = 0, n1_lat = 0, n1_jit = 0;
    for (int i = 0; i < 10; i++) {
        if (win_lat[i] > w1_lat)
            w1_lat = win_lat[i];
        if (win_jit[i] > w1_jit)
            w1_jit = win_jit[i];
        n1_lat += win_late_lat[i];
        n1_jit += win_late_jit[i];
    }
    kc->worst_us = w1_lat;
    kp->worst_us = w1_jit;
    kc->ok = w1_lat <= kc->limit_us;
    kp->ok = w1_jit <= kp->limit_us;
    /* Every late cycle counts as a violation. An incident (kernel trace,
     * flight-recorder snapshot) opens only once the contract has been
     * missed incident_after times within the last second: a lone miss is
     * recorded and shown, a pattern is investigated. */
    if (worst_lat > kc->limit_us) {
        kc->violations++;
        if (n1_lat >= kc->incident_after)
            open_incident(LL_K_DOSE_CYCLE, worst_lat, lat_seq, lat_t);
    }
    if (worst_jit > kp->limit_us) {
        kp->violations++;
        if (n1_jit >= kp->incident_after)
            open_incident(LL_K_DOSE_PERIOD, worst_jit, jit_seq, jit_t);
    }
}

static void check_heartbeats(void)
{
    uint64_t now = ll_now_ns();
    ll_contract_t *k = &st->contract[LL_K_HEARTBEAT];
    uint32_t worst = 0;
    for (int i = 0; i < LL_NCOMP; i++) {
        ll_comp_t *c = &st->comp[i];
        if (c->state != LL_CS_RUNNING || c->pid <= 0)
            continue;
        uint64_t gap_us = (now - c->last_hb_ns) / 1000;
        if (gap_us > worst)
            worst = (uint32_t)gap_us;
        if (gap_us > k->limit_us && now - c->started_ns > 500000000ull) {
            c->hangs++;
            c->state = LL_CS_HUNG;
            k->violations++;
            ll_log("%s (pid %d) HUNG: no heartbeat for %llu ms - killing", c->name, c->pid,
                   (unsigned long long)(gap_us / 1000));
            ll_mark("hung", i, (int64_t)gap_us);
            kill(c->pid, SIGKILL); /* reap() restarts it */
        }
    }
    k->worst_us = worst;
    k->ok = worst <= k->limit_us;
}

static void on_heartbeat(int idx)
{
    if (idx < 0 || idx >= LL_NCOMP)
        return;
    ll_comp_t *c = &st->comp[idx];
    uint64_t now = ll_now_ns();
    c->last_hb_ns = now;
    if (c->state == LL_CS_HUNG)
        c->state = LL_CS_RUNNING;
    if (g_ctl[idx].awaiting_first_hb) {
        g_ctl[idx].awaiting_first_hb = 0;
        if (c->died_ns) {
            ll_contract_t *k = &st->contract[LL_K_RESTART];
            c->last_restart_us = (now - c->died_ns) / 1000;
            k->worst_us = (uint32_t)c->last_restart_us;
            if (c->last_restart_us > k->limit_us) {
                k->ok = 0;
                k->violations++;
                open_incident(LL_K_RESTART, (uint32_t)c->last_restart_us, st->cycle_seq, c->died_ns);
            } else {
                k->ok = 1;
            }
            ll_log("%s back in %llu us", c->name, (unsigned long long)c->last_restart_us);
        }
    }
}

/* ------------------------------------------------------------- control */

static void reply_text(ll_server_t *srv, int rcvid, int ok, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void reply_text(ll_server_t *srv, int rcvid, int ok, const char *fmt, ...)
{
    ll_ctrl_reply_t r = { .ok = ok };
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r.text, sizeof(r.text), fmt, ap);
    va_end(ap);
    ll_log("ctrl: %s", r.text);
    ll_reply(srv, rcvid, 0, &r, sizeof(r));
}

static void handle_ctrl(ll_server_t *srv, int rcvid, ll_ctrl_t *m)
{
    m->comp[sizeof(m->comp) - 1] = '\0';
    m->key[sizeof(m->key) - 1] = '\0';
    int idx = comp_by_name(m->comp);

    switch (m->cmd) {
    case LL_CTRL_RESTART:
        if (idx < 0)
            return reply_text(srv, rcvid, 0, "unknown component '%s'", m->comp);
        kill_comp(idx, 1);
        return reply_text(srv, rcvid, 1, "restarting %s", m->comp);
    case LL_CTRL_KILL:
        if (idx < 0)
            return reply_text(srv, rcvid, 0, "unknown component '%s'", m->comp);
        kill_comp(idx, 0);
        return reply_text(srv, rcvid, 1, "sent SIGKILL to %s (fault injection)", m->comp);
    case LL_CTRL_HANG:
        if (idx < 0)
            return reply_text(srv, rcvid, 0, "unknown component '%s'", m->comp);
        st->comp[idx].hang_requested = 1;
        return reply_text(srv, rcvid, 1, "%s will stop responding (fault injection)", m->comp);
    case LL_CTRL_RATE:
        st->prescribed_ml_h = m->value;
        return reply_text(srv, rcvid, 1, "prescribed rate %.1f ml/h", m->value);
    case LL_CTRL_SET: {
        int v = (int)m->value;
        if (!strcmp(m->key, "fixed_priority")) {
            if ((v ? 1 : 0) == st->cfg_fixed_priority)
                return reply_text(srv, rcvid, 1, "priority inheritance already %s",
                                  v ? "OFF" : "ON");
            st->cfg_fixed_priority = v ? 1 : 0;
            kill_comp(LL_COMP_PUMPDRV, 1); /* channel flags are set at creation */
            return reply_text(srv, rcvid, 1,
                              "pumpdrv restarting with priority inheritance %s",
                              v ? "OFF (_NTO_CHF_FIXED_PRIORITY)" : "ON");
        }
        if (!strcmp(m->key, "telemetry_burst_us")) {
            st->cfg_telemetry_burst_us = v;
            return reply_text(srv, rcvid, 1, "telemetry burst %d us", v);
        }
        if (!strcmp(m->key, "telemetry_period_us")) {
            st->cfg_telemetry_period_us = v;
            return reply_text(srv, rcvid, 1, "telemetry period %d us", v);
        }
        if (!strcmp(m->key, "pump_xfer_us")) {
            st->cfg_pump_xfer_us = v;
            return reply_text(srv, rcvid, 1, "pump SPI transaction %d us", v);
        }
        if (!strcmp(m->key, "sensor_occlusion")) {
            st->cfg_sensor_occlusion = v ? 1 : 0;
            return reply_text(srv, rcvid, 1, "line occlusion %s", v ? "INJECTED" : "cleared");
        }
        if (!strcmp(m->key, "prescribed_ml_h")) {
            st->prescribed_ml_h = m->value;
            return reply_text(srv, rcvid, 1, "prescribed rate %.1f ml/h", m->value);
        }
        return reply_text(srv, rcvid, 0, "unknown key '%s'", m->key);
    }
    default:
        return reply_text(srv, rcvid, 0, "unknown command %d", m->cmd);
    }
}

/* ---------------------------------------------------------------- main */

static void open_log(void)
{
    char path[320];
    snprintf(path, sizeof(path), "%s/lifeline.log", ll_rundir());
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd >= 0) {
        dup2(fd, STDERR_FILENO);
        close(fd);
    }
}

int main(int argc, char **argv)
{
    ll_log_init("guardian");
    if (ll_opt_long(argc, argv, "log", 1))
        open_log();
    signal(SIGPIPE, SIG_IGN);

    const char *bindir = ll_opt_str(argc, argv, "bindir", NULL);
    if (bindir) {
        snprintf(g_bindir, sizeof(g_bindir), "%s", bindir);
    } else {
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s", argv[0]);
        snprintf(g_bindir, sizeof(g_bindir), "%s", dirname(tmp));
    }
    g_ktrace = (int)ll_opt_long(argc, argv, "ktrace", 1);

    if (ll_trace_open(1) == -1 || !(st = ll_state_open(1))) {
        ll_log("cannot create shared memory: %s", strerror(errno));
        return 1;
    }
    st->guardian_pid = (int32_t)getpid();
    const char *cpath = ll_opt_str(argc, argv, "contracts", "contracts.toml");
    int nk = ll_contracts_load(st, cpath);
    ll_log("Lifeline %s on %s - contracts: %s (%d values)", LL_VERSION, LL_PLATFORM, cpath, nk);
    for (int i = 0; i < LL_NCONTRACTS; i++)
        ll_log("  contract %-12s limit %u us%s", st->contract[i].name, st->contract[i].limit_us,
               i == LL_K_DOSE_PERIOD ? " jitter" : "");

    /* defaults (keep what a previous guardian left in a live state block) */
    if (st->prescribed_ml_h <= 0)
        st->prescribed_ml_h = 120.0;
    if (st->cfg_telemetry_burst_us == 0)
        st->cfg_telemetry_burst_us = 6000;
    if (st->cfg_telemetry_period_us == 0)
        st->cfg_telemetry_period_us = 20000;
    if (st->cfg_pump_xfer_us == 0)
        st->cfg_pump_xfer_us = 800;
    st->cfg_fixed_priority = (int)ll_opt_long(argc, argv, "fixed", st->cfg_fixed_priority);

    if (ll_set_self_prio(LL_PRIO_GUARDIAN) == -1)
        ll_log("warning: cannot set priority %d: %s", LL_PRIO_GUARDIAN, strerror(errno));

    ll_server_t *srv = ll_server_attach(LL_SVC_GUARDIAN, 0);
    if (!srv) {
        ll_log("attach %s: %s", LL_SVC_GUARDIAN, strerror(errno));
        return 1;
    }

    static const int prios[LL_NCOMP] = { LL_PRIO_SENSOR, LL_PRIO_PUMPDRV, LL_PRIO_DOSER,
                                         LL_PRIO_TELEMETRY };
    for (int i = 0; i < LL_NCOMP; i++) {
        ll_comp_t *c = &st->comp[i];
        if (c->pid > 0)
            kill(c->pid, SIGKILL); /* leftovers from a previous guardian */
        memset(c, 0, sizeof(*c));
        snprintf(c->name, sizeof(c->name), "%s", ll_comp_name(i));
        c->prio = prios[i];
    }
    /* order matters: servers before their clients */
    spawn_comp(LL_COMP_SENSOR);
    spawn_comp(LL_COMP_PUMPDRV);
    ll_sleep_us(50000);
    spawn_comp(LL_COMP_DOSER);
    spawn_comp(LL_COMP_TELEMETRY);

    uint64_t next_check = ll_now_ns() + 100000000ull;
    for (;;) {
        char buf[LL_MSG_MAX];
        ll_rcvinfo_t info;
        int rcvid = ll_receive(srv, buf, sizeof(buf), &info, 10);
        if (rcvid == 0 && info.pulse_code == LL_PULSE_HEARTBEAT) {
            on_heartbeat(info.pulse_value);
        } else if (rcvid > 0) {
            ll_msghdr_t *h = (ll_msghdr_t *)buf;
            if (h->type == LL_MSG_CTRL)
                handle_ctrl(srv, rcvid, (ll_ctrl_t *)buf);
            else
                ll_reply(srv, rcvid, -1, NULL, 0);
        }

        reap();
        uint64_t now = ll_now_ns();
        if (now >= next_check) {
            next_check = now + 100000000ull;
            check_contracts();
            check_heartbeats();
        }
        if (g_pend.active && now >= g_pend.dump_at_ns)
            finish_incident();
    }
}
