/*
 * agentd - Lifeline's remote introspection and control daemon.
 *
 * One JSON object per line over TCP (default port 7777). Request:
 *     {"op":"overview"}
 *     {"op":"cycles","n":500}
 *     {"op":"threads"}
 *     {"op":"logs","n":100}
 *     {"op":"incidents"}
 *     {"op":"incident","id":"INC-0002"}
 *     {"op":"flight","ms":500}
 *     {"op":"ktrace","ms":500}                     (QNX: tracelogger)
 *     {"op":"restart"|"kill"|"hang","comp":"doser"}
 *     {"op":"set","key":"fixed_priority","value":0}
 * Response: one line, {"ok":true,...} or {"ok":false,"error":"..."}.
 *
 * It reads the shared state and flight recorder directly, asks the kernel
 * about threads (QNX: /proc + devctl(DCMD_PROC_TIDSTATUS), which also tells
 * who a SEND/REPLY-blocked thread is waiting on), and forwards control
 * requests to the guardian by message passing.
 */
#include "ll_common.h"
#include "ll_trace.h"
#include "lifeline.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__QNXNTO__)
#include <devctl.h>
#include <spawn.h>
#include <sys/procfs.h>
#include <sys/states.h>
extern char **environ;
#endif

static ll_state_t *st;

/* --------------------------------------------------------- string buffer */

typedef struct {
    char *p;
    size_t len, cap;
} sb_t;

static void sb_grow(sb_t *b, size_t need)
{
    if (b->len + need + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + need + 1)
        cap *= 2;
    b->p = realloc(b->p, cap);
    b->cap = cap;
}

static void sb_printf(sb_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void sb_printf(sb_t *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    sb_grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

static void sb_json_str(sb_t *b, const char *s)
{
    sb_printf(b, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            sb_printf(b, "\\%c", c);
        else if (c == '\n')
            sb_printf(b, "\\n");
        else if (c == '\t')
            sb_printf(b, "\\t");
        else if (c < 0x20)
            sb_printf(b, "\\u%04x", c);
        else
            sb_printf(b, "%c", c);
    }
    sb_printf(b, "\"");
}

/* Append a whole file verbatim (it is already JSON). */
static int sb_file(sb_t *b, const char *path, size_t max)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char buf[8192];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && total < max) {
        sb_grow(b, n);
        memcpy(b->p + b->len, buf, n);
        b->len += n;
        total += n;
    }
    fclose(f);
    while (b->len && (b->p[b->len - 1] == '\n' || b->p[b->len - 1] == '\r'))
        b->len--;
    b->p[b->len] = '\0';
    return total ? 0 : -1; /* an empty file is not JSON */
}

/* ------------------------------------------------------- request parsing */

static int json_get_str(const char *js, const char *key, char *out, size_t len)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p)
        return -1;
    p = strchr(p + strlen(pat), ':');
    if (!p)
        return -1;
    while (*++p == ' ') {
    }
    if (*p != '"')
        return -1;
    p++;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < len)
        out[i++] = *p++;
    out[i] = '\0';
    return 0;
}

static double json_get_num(const char *js, const char *key, double def)
{
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p)
        return def;
    p = strchr(p + strlen(pat), ':');
    if (!p)
        return def;
    p++;
    while (*p == ' ' || *p == '"')
        p++;
    if (!strncmp(p, "true", 4))
        return 1;
    if (!strncmp(p, "false", 5))
        return 0;
    char *end;
    double v = strtod(p, &end);
    return end == p ? def : v;
}

/* ------------------------------------------------------------------- ops */

static const char *comp_state_name(int s)
{
    switch (s) {
    case LL_CS_RUNNING: return "running";
    case LL_CS_RESTARTING: return "restarting";
    case LL_CS_HUNG: return "hung";
    case LL_CS_FAILED: return "failed";
    default: return "stopped";
    }
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}

static void op_overview(sb_t *b)
{
    uint64_t now = ll_now_ns();
    sb_printf(b, "\"platform\":\"%s\",\"version\":\"%s\",\"uptime_s\":%.3f,", LL_PLATFORM,
              LL_VERSION, (double)(now - st->boot_ns) / 1e9);
    sb_printf(b,
              "\"pump\":{\"prescribed_ml_h\":%.2f,\"rate_ml_h\":%.2f,\"flow_ml_h\":%.2f,"
              "\"pressure_kpa\":%.2f,\"delivered_ml\":%.4f,\"alarm\":%d,\"cycle_seq\":%llu},",
              st->prescribed_ml_h, st->pump_rate_ml_h, st->flow_ml_h, st->pressure_kpa,
              st->delivered_ml, st->alarm, (unsigned long long)st->cycle_seq);
    sb_printf(b,
              "\"config\":{\"fixed_priority\":%d,\"telemetry_burst_us\":%d,"
              "\"telemetry_period_us\":%d,\"pump_xfer_us\":%d,\"sensor_occlusion\":%d},",
              st->cfg_fixed_priority, st->cfg_telemetry_burst_us, st->cfg_telemetry_period_us,
              st->cfg_pump_xfer_us, st->cfg_sensor_occlusion);

    sb_printf(b, "\"components\":[");
    for (int i = 0; i < LL_NCOMP; i++) {
        ll_comp_t *c = &st->comp[i];
        sb_printf(b,
                  "%s{\"name\":\"%s\",\"pid\":%d,\"state\":\"%s\",\"prio\":%d,\"restarts\":%u,"
                  "\"hangs\":%u,\"last_restart_us\":%llu,\"heartbeat_age_ms\":%.1f,"
                  "\"uptime_s\":%.2f}",
                  i ? "," : "", c->name, c->pid, comp_state_name(c->state), c->prio,
                  c->restarts, c->hangs, (unsigned long long)c->last_restart_us,
                  c->last_hb_ns ? (double)(now - c->last_hb_ns) / 1e6 : -1.0,
                  c->started_ns ? (double)(now - c->started_ns) / 1e9 : 0.0);
    }
    sb_printf(b, "],\"guardian_pid\":%d,", st->guardian_pid);

    sb_printf(b, "\"contracts\":[");
    for (int i = 0; i < LL_NCONTRACTS; i++) {
        ll_contract_t *k = &st->contract[i];
        sb_printf(b,
                  "%s{\"name\":\"%s\",\"ok\":%s,\"limit_us\":%u,\"nominal_us\":%u,"
                  "\"worst_us\":%u,\"violations\":%llu,\"incident_after\":%u}",
                  i ? "," : "", k->name, k->ok ? "true" : "false", k->limit_us, k->nominal_us,
                  k->worst_us, (unsigned long long)k->violations, k->incident_after);
    }
    sb_printf(b, "],\"incidents_total\":%llu,\"last_incident\":",
              (unsigned long long)st->incidents_total);
    sb_json_str(b, st->last_incident);

    /* statistics over the last second of cycles */
    uint64_t head = st->cycle_head;
    uint32_t lat[100];
    int n = 0;
    uint32_t max_jit = 0;
    for (uint64_t i = head > 100 ? head - 100 : 0; i < head; i++) {
        ll_cycle_t *c = &st->cycles[i % LL_CYCLES];
        lat[n++] = c->latency_ns / 1000;
        int64_t d = (int64_t)c->period_ns / 1000 - 10000;
        uint32_t j = (uint32_t)(d < 0 ? -d : d);
        if (j > max_jit)
            max_jit = j;
    }
    if (n) {
        qsort(lat, (size_t)n, sizeof(lat[0]), cmp_u32);
        sb_printf(b,
                  ",\"last_1s\":{\"cycles\":%d,\"latency_p50_us\":%u,\"latency_p99_us\":%u,"
                  "\"latency_max_us\":%u,\"jitter_max_us\":%u}",
                  n, lat[n / 2], lat[(n * 99) / 100], lat[n - 1], max_jit);
    }
}

static void op_cycles(sb_t *b, int n)
{
    if (n <= 0 || n > LL_CYCLES)
        n = 500;
    uint64_t head = st->cycle_head;
    uint64_t start = head > (uint64_t)n ? head - (uint64_t)n : 0;
    sb_printf(b, "\"cycles\":[");
    for (uint64_t i = start; i < head; i++) {
        ll_cycle_t *c = &st->cycles[i % LL_CYCLES];
        sb_printf(b, "%s[%llu,%.3f,%u,%u,%.2f,%.2f]", i > start ? "," : "",
                  (unsigned long long)c->seq, (double)(c->t_start_ns - st->boot_ns) / 1e6,
                  c->latency_ns / 1000, c->period_ns / 1000, c->rate_ml_h, c->flow_ml_h);
    }
    sb_printf(b, "],\"columns\":[\"seq\",\"t_ms\",\"latency_us\",\"period_us\",\"rate_ml_h\","
                 "\"flow_ml_h\"]");
}

static const char *proc_label(int pid)
{
    if (pid == st->guardian_pid)
        return "guardian";
    for (int i = 0; i < LL_NCOMP; i++)
        if (st->comp[i].pid == pid)
            return st->comp[i].name;
    if (pid == (int)getpid())
        return "agentd";
    return "?";
}

#if defined(__QNXNTO__)
static const char *qnx_state(int s)
{
    switch (s) {
    case STATE_DEAD: return "DEAD";
    case STATE_RUNNING: return "RUNNING";
    case STATE_READY: return "READY";
    case STATE_STOPPED: return "STOPPED";
    case STATE_SEND: return "SEND";
    case STATE_RECEIVE: return "RECEIVE";
    case STATE_REPLY: return "REPLY";
    case STATE_WAITPAGE: return "WAITPAGE";
    case STATE_SIGSUSPEND: return "SIGSUSPEND";
    case STATE_SIGWAITINFO: return "SIGWAITINFO";
    case STATE_NANOSLEEP: return "NANOSLEEP";
    case STATE_MUTEX: return "MUTEX";
    case STATE_CONDVAR: return "CONDVAR";
    case STATE_JOIN: return "JOIN";
    case STATE_INTR: return "INTR";
    case STATE_SEM: return "SEM";
    default: return "OTHER";
    }
}

static void threads_of(sb_t *b, int pid, int *first)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/ctl", pid);
    int fd = open(path, O_RDONLY);
    if (fd == -1) {
        snprintf(path, sizeof(path), "/proc/%d/as", pid);
        fd = open(path, O_RDONLY);
    }
    if (fd == -1)
        return;
    procfs_status ts;
    memset(&ts, 0, sizeof(ts));
    for (ts.tid = 1;; ts.tid++) {
        if (devctl(fd, DCMD_PROC_TIDSTATUS, &ts, sizeof(ts), NULL) != EOK)
            break;
        const char *blocked_on = "";
        int bpid = 0;
        if (ts.state == STATE_SEND || ts.state == STATE_REPLY) {
            bpid = ts.blocked.connect.pid;
            blocked_on = proc_label(bpid);
        }
        sb_printf(b,
                  "%s{\"process\":\"%s\",\"pid\":%d,\"tid\":%d,\"prio\":%d,\"base_prio\":%d,"
                  "\"policy\":\"%s\",\"state\":\"%s\",\"cpu\":%d,\"cpu_time_ms\":%.1f,"
                  "\"blocked_on_pid\":%d,\"blocked_on\":\"%s\"}",
                  *first ? "" : ",", proc_label(pid), pid, ts.tid, ts.priority, ts.real_priority,
                  ts.policy == SCHED_FIFO ? "FIFO" : ts.policy == SCHED_RR ? "RR" : "OTHER",
                  qnx_state(ts.state), ts.last_cpu, (double)ts.sutime / 1e6, bpid, blocked_on);
        *first = 0;
    }
    close(fd);
}
#else
static void threads_of(sb_t *b, int pid, int *first)
{
    char dpath[64];
    snprintf(dpath, sizeof(dpath), "/proc/%d/task", pid);
    DIR *d = opendir(dpath);
    if (!d)
        return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (!isdigit((unsigned char)de->d_name[0]))
            continue;
        int tid = atoi(de->d_name);
        char path[96], buf[1024];
        snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", pid, tid);
        FILE *f = fopen(path, "r");
        if (!f)
            continue;
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = '\0';
        char *p = strrchr(buf, ')');
        if (!p)
            continue;
        /* fields after ')' start at field 3 */
        char state = 0;
        unsigned long utime = 0, stime = 0;
        long rt_prio = 0, policy = 0, cpu = 0;
        char *tok = strtok(p + 2, " ");
        for (int field = 3; tok; field++, tok = strtok(NULL, " ")) {
            if (field == 3)
                state = tok[0];
            else if (field == 14)
                utime = strtoul(tok, NULL, 10);
            else if (field == 15)
                stime = strtoul(tok, NULL, 10);
            else if (field == 39)
                cpu = atol(tok);
            else if (field == 40)
                rt_prio = atol(tok);
            else if (field == 41)
                policy = atol(tok);
        }
        const char *sname = state == 'R' ? "RUNNING/READY" : state == 'S' ? "BLOCKED"
                          : state == 'D' ? "WAIT" : state == 'Z' ? "DEAD" : "OTHER";
        sb_printf(b,
                  "%s{\"process\":\"%s\",\"pid\":%d,\"tid\":%d,\"prio\":%ld,\"base_prio\":%ld,"
                  "\"policy\":\"%s\",\"state\":\"%s\",\"cpu\":%ld,\"cpu_time_ms\":%.1f,"
                  "\"blocked_on_pid\":0,\"blocked_on\":\"\"}",
                  *first ? "" : ",", proc_label(pid), pid, tid, rt_prio, rt_prio,
                  policy == 1 ? "FIFO" : policy == 2 ? "RR" : "OTHER", sname, cpu,
                  (double)(utime + stime) * 1000.0 / (double)sysconf(_SC_CLK_TCK));
        *first = 0;
    }
    closedir(d);
}
#endif

static void op_threads(sb_t *b)
{
    int first = 1;
    sb_printf(b, "\"threads\":[");
    if (st->guardian_pid > 0)
        threads_of(b, st->guardian_pid, &first);
    for (int i = 0; i < LL_NCOMP; i++)
        if (st->comp[i].pid > 0)
            threads_of(b, st->comp[i].pid, &first);
    sb_printf(b, "]");
}

static void op_logs(sb_t *b, int n)
{
    if (n <= 0 || n > 2000)
        n = 100;
    char path[320];
    snprintf(path, sizeof(path), "%s/lifeline.log", ll_rundir());
    FILE *f = fopen(path, "r");
    sb_printf(b, "\"lines\":[");
    if (!f) {
        sb_printf(b, "]");
        return;
    }
    /* read the tail: last ~n lines */
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long from = size > n * 200L ? size - n * 200L : 0;
    fseek(f, from, SEEK_SET);
    char line[600];
    char **lines = calloc((size_t)n, sizeof(char *));
    int count = 0;
    if (from > 0 && !fgets(line, sizeof(line), f)) { /* skip partial line */
    }
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        free(lines[count % n]);
        lines[count % n] = strdup(line);
        count++;
    }
    fclose(f);
    int start = count > n ? count - n : 0;
    for (int i = start; i < count; i++) {
        if (i > start)
            sb_printf(b, ",");
        sb_json_str(b, lines[i % n]);
    }
    for (int i = 0; i < n; i++)
        free(lines[i]);
    free(lines);
    sb_printf(b, "]");
}

static int is_incident_id(const char *id)
{
    if (strncmp(id, "INC-", 4) != 0 || strlen(id) > 12)
        return 0;
    for (const char *p = id + 4; *p; p++)
        if (!isdigit((unsigned char)*p))
            return 0;
    return 1;
}

static void op_incidents(sb_t *b)
{
    char dir[320];
    snprintf(dir, sizeof(dir), "%s/incidents", ll_rundir());
    DIR *d = opendir(dir);
    sb_printf(b, "\"incidents\":[");
    int first = 1;
    if (d) {
        struct dirent *de;
        while ((de = readdir(d))) {
            size_t l = strlen(de->d_name);
            if (l < 6 || strcmp(de->d_name + l - 5, ".json") != 0)
                continue;
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
            /* skip a file we cannot read or that is empty, rather than
             * break the whole reply */
            size_t mark = b->len;
            if (!first)
                sb_printf(b, ",");
            if (sb_file(b, path, 64 * 1024) == -1) {
                b->len = mark;
                b->p[mark] = '\0';
                continue;
            }
            first = 0;
        }
        closedir(d);
    }
    sb_printf(b, "]");
}

static void jsonl_as_array(sb_t *b, const char *path, size_t max)
{
    FILE *f = fopen(path, "r");
    sb_printf(b, "[");
    if (f) {
        char line[512];
        int first = 1;
        size_t total = 0;
        while (fgets(line, sizeof(line), f) && total < max) {
            line[strcspn(line, "\r\n")] = '\0';
            if (!line[0])
                continue;
            sb_printf(b, "%s%s", first ? "" : ",", line);
            total += strlen(line);
            first = 0;
        }
        fclose(f);
    }
    sb_printf(b, "]");
}

static int op_incident(sb_t *b, const char *id)
{
    if (!is_incident_id(id))
        return -1;
    char path[320];
    snprintf(path, sizeof(path), "%s/incidents/%s.json", ll_rundir(), id);
    sb_printf(b, "\"incident\":");
    if (sb_file(b, path, 64 * 1024) == -1)
        return -1;
    snprintf(path, sizeof(path), "%s/incidents/%s.events.jsonl", ll_rundir(), id);
    sb_printf(b, ",\"events\":");
    jsonl_as_array(b, path, 4 * 1024 * 1024);
    return 0;
}

static void op_flight(sb_t *b, int ms)
{
    if (ms <= 0 || ms > 2000)
        ms = 500;
    char path[320];
    snprintf(path, sizeof(path), "%s/flight-live.jsonl", ll_rundir());
    FILE *f = fopen(path, "w");
    int n = 0;
    if (f) {
        n = ll_trace_dump_jsonl(f, ll_now_ns() - (uint64_t)ms * 1000000ull);
        fclose(f);
    }
    sb_printf(b, "\"count\":%d,\"events\":", n);
    jsonl_as_array(b, path, 4 * 1024 * 1024);
}

static int op_ktrace(sb_t *b, int ms, char *err, size_t errlen)
{
#if defined(__QNXNTO__)
    if (ms <= 0 || ms > 2000)
        ms = 500;
    char kev[320], txt[320], secs[16];
    snprintf(kev, sizeof(kev), "%s/ktrace-live.kev", ll_rundir());
    snprintf(txt, sizeof(txt), "%s/ktrace-live.txt", ll_rundir());
    snprintf(secs, sizeof(secs), "%.3f", ms / 1000.0);
    pid_t pid;
    char *a1[] = { "tracelogger", "-n", "0", "-s", secs, "-f", kev, NULL };
    if (posix_spawnp(&pid, "tracelogger", NULL, NULL, a1, environ) != 0) {
        snprintf(err, errlen, "cannot run tracelogger");
        return -1;
    }
    int status;
    waitpid(pid, &status, 0);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, txt, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    char *a2[] = { "traceprinter", "-f", kev, NULL };
    if (posix_spawnp(&pid, "traceprinter", &fa, NULL, a2, environ) != 0) {
        snprintf(err, errlen, "cannot run traceprinter");
        return -1;
    }
    waitpid(pid, &status, 0);
    posix_spawn_file_actions_destroy(&fa);
    FILE *f = fopen(txt, "r");
    if (!f) {
        snprintf(err, errlen, "no traceprinter output");
        return -1;
    }
    sb_printf(b, "\"format\":\"traceprinter\",\"text\":");
    sb_t t = { 0 };
    char line[512];
    size_t total = 0;
    while (fgets(line, sizeof(line), f) && total < 8 * 1024 * 1024) {
        sb_printf(&t, "%s", line);
        total += strlen(line);
    }
    fclose(f);
    sb_json_str(b, t.p ? t.p : "");
    free(t.p);
    return 0;
#else
    snprintf(err, errlen,
             "kernel tracing needs QNX (tracelogger); on the Linux shim use op \"flight\"");
    return -1;
#endif
}

static int g_guardian = -1;

static int op_ctrl(sb_t *b, int cmd, const char *comp, const char *key, double value, char *err,
                   size_t errlen)
{
    if (g_guardian <= 0)
        g_guardian = ll_connect(LL_SVC_GUARDIAN);
    if (g_guardian <= 0) {
        snprintf(err, errlen, "guardian not reachable");
        return -1;
    }
    ll_ctrl_t m;
    memset(&m, 0, sizeof(m));
    m.hdr.type = LL_MSG_CTRL;
    m.cmd = cmd;
    snprintf(m.comp, sizeof(m.comp), "%s", comp);
    snprintf(m.key, sizeof(m.key), "%s", key);
    m.value = value;
    ll_ctrl_reply_t r;
    memset(&r, 0, sizeof(r));
    if (ll_send(g_guardian, &m, sizeof(m), &r, sizeof(r)) < 0) {
        ll_disconnect(g_guardian);
        g_guardian = -1;
        snprintf(err, errlen, "guardian send failed: %s", strerror(errno));
        return -1;
    }
    if (!r.ok) {
        snprintf(err, errlen, "%s", r.text);
        return -1;
    }
    sb_printf(b, "\"result\":");
    sb_json_str(b, r.text);
    return 0;
}

static void handle(const char *req, sb_t *out)
{
    char op[32] = "", comp[32] = "", key[48] = "", id[32] = "", err[256] = "";
    json_get_str(req, "op", op, sizeof(op));
    json_get_str(req, "comp", comp, sizeof(comp));
    json_get_str(req, "key", key, sizeof(key));
    json_get_str(req, "id", id, sizeof(id));
    double value = json_get_num(req, "value", 0);

    sb_t b = { 0 };
    int rc = 0;
    if (!strcmp(op, "hello"))
        sb_printf(&b, "\"platform\":\"%s\",\"version\":\"%s\"", LL_PLATFORM, LL_VERSION);
    else if (!strcmp(op, "overview"))
        op_overview(&b);
    else if (!strcmp(op, "cycles"))
        op_cycles(&b, (int)json_get_num(req, "n", 500));
    else if (!strcmp(op, "threads"))
        op_threads(&b);
    else if (!strcmp(op, "logs"))
        op_logs(&b, (int)json_get_num(req, "n", 100));
    else if (!strcmp(op, "incidents"))
        op_incidents(&b);
    else if (!strcmp(op, "incident")) {
        rc = op_incident(&b, id);
        if (rc)
            snprintf(err, sizeof(err), "no such incident '%s'", id);
    } else if (!strcmp(op, "flight"))
        op_flight(&b, (int)json_get_num(req, "ms", 500));
    else if (!strcmp(op, "ktrace"))
        rc = op_ktrace(&b, (int)json_get_num(req, "ms", 500), err, sizeof(err));
    else if (!strcmp(op, "restart"))
        rc = op_ctrl(&b, LL_CTRL_RESTART, comp, "", 0, err, sizeof(err));
    else if (!strcmp(op, "kill"))
        rc = op_ctrl(&b, LL_CTRL_KILL, comp, "", 0, err, sizeof(err));
    else if (!strcmp(op, "hang"))
        rc = op_ctrl(&b, LL_CTRL_HANG, comp, "", 0, err, sizeof(err));
    else if (!strcmp(op, "set"))
        rc = op_ctrl(&b, LL_CTRL_SET, "", key, value, err, sizeof(err));
    else {
        rc = -1;
        snprintf(err, sizeof(err), "unknown op '%s'", op);
    }

    if (rc == 0) {
        sb_printf(out, "{\"ok\":true%s%s}\n", b.len ? "," : "", b.p ? b.p : "");
    } else {
        sb_printf(out, "{\"ok\":false,\"error\":");
        sb_json_str(out, err);
        sb_printf(out, "}\n");
    }
    free(b.p);
}

/* ---------------------------------------------------------------- server */

#define MAX_CONN 16

typedef struct {
    int fd;
    char in[4096];
    size_t inlen;
} conn_t;

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN) {
                struct pollfd pf = { fd, POLLOUT, 0 };
                poll(&pf, 1, 1000);
                continue;
            }
            return;
        }
        p += w;
        n -= (size_t)w;
    }
}

int main(int argc, char **argv)
{
    ll_log_init("agentd");
    signal(SIGPIPE, SIG_IGN);
    int port = (int)ll_opt_long(argc, argv, "port", 7777);

    for (int i = 0; i < 100 && !(st = ll_state_open(0)); i++)
        ll_sleep_us(50000);
    if (!st || ll_trace_open(0) == -1) {
        ll_log("no shared state (is the guardian running?)");
        return 1;
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(lfd, (struct sockaddr *)&a, sizeof(a)) == -1 || listen(lfd, 8) == -1) {
        ll_log("listen on %d: %s", port, strerror(errno));
        return 1;
    }
    ll_log("listening on tcp/%d (%s)", port, LL_PLATFORM);

    conn_t conns[MAX_CONN];
    int nconn = 0;
    for (;;) {
        struct pollfd pfd[MAX_CONN + 1];
        pfd[0].fd = lfd;
        pfd[0].events = POLLIN;
        for (int i = 0; i < nconn; i++) {
            pfd[i + 1].fd = conns[i].fd;
            pfd[i + 1].events = POLLIN;
        }
        if (poll(pfd, (nfds_t)nconn + 1, 1000) <= 0)
            continue;
        if ((pfd[0].revents & POLLIN) && nconn < MAX_CONN) {
            int c = accept(lfd, NULL, NULL);
            if (c >= 0) {
                setsockopt(c, IPPROTO_TCP, 1 /* TCP_NODELAY */, &one, sizeof(one));
                conns[nconn].fd = c;
                conns[nconn].inlen = 0;
                nconn++;
            }
        }
        for (int i = 0; i < nconn; i++) {
            if (!(pfd[i + 1].revents & (POLLIN | POLLHUP | POLLERR)))
                continue;
            conn_t *c = &conns[i];
            ssize_t r = recv(c->fd, c->in + c->inlen, sizeof(c->in) - c->inlen - 1, 0);
            if (r <= 0 || c->inlen + (size_t)r >= sizeof(c->in) - 1) {
                close(c->fd);
                conns[i] = conns[--nconn];
                break;
            }
            c->inlen += (size_t)r;
            c->in[c->inlen] = '\0';
            char *nl;
            while ((nl = strchr(c->in, '\n'))) {
                *nl = '\0';
                sb_t out = { 0 };
                handle(c->in, &out);
                send_all(c->fd, out.p, out.len);
                free(out.p);
                size_t used = (size_t)(nl - c->in) + 1;
                memmove(c->in, nl + 1, c->inlen - used + 1);
                c->inlen -= used;
            }
        }
    }
}
