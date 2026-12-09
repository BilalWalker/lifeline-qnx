/*
 * Lifeline system definitions: service names, message formats, pulse codes,
 * and the shared-memory state block every component maps.
 */
#ifndef LIFELINE_H
#define LIFELINE_H

#include <stdint.h>
#include "ll_ipc.h"

/* Service names (name_attach on QNX, abstract sockets on Linux). */
#define LL_SVC_SENSOR   "lifeline_sensor"
#define LL_SVC_PUMP     "lifeline_pump"     /* Linux only; QNX uses /dev/pump */
#define LL_SVC_GUARDIAN "lifeline_guardian"
#define LL_DEV_PUMP     "/dev/pump"

/* Message types: above QNX _IO_MAX (0x1ff). */
enum {
    LL_MSG_SENSOR_READ = 0x4001,
    LL_MSG_PUMP_CMD    = 0x4002,
    LL_MSG_CTRL        = 0x4003,
};

/* Pulse codes to the guardian. value = component index. */
enum {
    LL_PULSE_HEARTBEAT = 10,
};

typedef struct {
    ll_msghdr_t hdr;
} ll_sensor_req_t;

typedef struct {
    double flow_ml_h;
    double pressure_kpa;
    uint64_t t_ns;
} ll_sensor_reply_t;

typedef struct {
    ll_msghdr_t hdr;
    double rate_ml_h;
    uint64_t cycle_seq;
} ll_pump_cmd_t;

/* Control messages to the guardian (from agentd). */
enum {
    LL_CTRL_RESTART = 1, /* restart component by name */
    LL_CTRL_KILL,        /* kill -9 component (fault injection) */
    LL_CTRL_HANG,        /* make component stop heartbeating (fault injection) */
    LL_CTRL_SET,         /* set config key = value (may restart component) */
    LL_CTRL_RATE,        /* set prescribed rate */
};

typedef struct {
    ll_msghdr_t hdr;
    int32_t cmd;
    char comp[24];
    char key[32];
    double value;
} ll_ctrl_t;

typedef struct {
    int32_t ok;
    char text[200];
} ll_ctrl_reply_t;

/* ---------------------------------------------------------------- state */

#define LL_MAX_COMP 6

enum { LL_COMP_SENSOR, LL_COMP_PUMPDRV, LL_COMP_DOSER, LL_COMP_TELEMETRY, LL_NCOMP };

enum { LL_CS_STOPPED = 0, LL_CS_RUNNING, LL_CS_RESTARTING, LL_CS_HUNG, LL_CS_FAILED };

typedef struct {
    char name[16];
    int32_t pid;
    int32_t state;
    int32_t prio;
    uint32_t restarts;
    uint32_t hangs;
    uint64_t started_ns;
    uint64_t last_hb_ns;
    uint64_t last_restart_us; /* exit -> first heartbeat of replacement */
    uint64_t died_ns;
    int32_t hang_requested;   /* fault injection: stop heartbeating */
} ll_comp_t;

typedef struct {
    uint64_t seq;
    uint64_t t_start_ns;
    uint32_t latency_ns;  /* cycle_start -> cycle_end */
    uint32_t period_ns;   /* previous cycle_start -> this cycle_start */
    float rate_ml_h;
    float flow_ml_h;
} ll_cycle_t;

#define LL_CYCLES 2048 /* ~20 s at 100 Hz */

enum { LL_K_DOSE_CYCLE, LL_K_DOSE_PERIOD, LL_K_RESTART, LL_K_HEARTBEAT, LL_NCONTRACTS };

typedef struct {
    char name[24];
    uint32_t limit_us;      /* max_us / max_jitter_us / max_gap_us */
    uint32_t nominal_us;    /* period_us for dose_period */
    uint32_t ok;            /* 1 = currently satisfied */
    uint64_t violations;
    uint32_t worst_us;      /* worst measurement in the last window */
    uint64_t last_violation_ns;
    uint32_t incident_after; /* late cycles within 1 s that open an incident */
} ll_contract_t;

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint64_t boot_ns;
    int32_t guardian_pid;

    /* --- checkpoint: survives doser restarts (bumpless restart) --- */
    double prescribed_ml_h;
    double delivered_ml;
    double ctrl_integral;
    uint64_t cycle_seq;

    /* --- live process values --- */
    double flow_ml_h;
    double pressure_kpa;
    double pump_rate_ml_h;
    int32_t alarm;          /* 0 none, 1 occlusion, 2 doser lost (fail-safe stop) */
    uint64_t pump_last_cmd_ns;

    /* --- cycle history (single writer: doser) --- */
    volatile uint64_t cycle_head;
    ll_cycle_t cycles[LL_CYCLES];

    /* --- components (writer: guardian, heartbeats) --- */
    ll_comp_t comp[LL_MAX_COMP];

    /* --- configuration knobs (writer: guardian) --- */
    int32_t cfg_fixed_priority;  /* pumpdrv channel without priority inheritance */
    int32_t cfg_telemetry_burst_us;
    int32_t cfg_telemetry_period_us;
    int32_t cfg_sensor_occlusion;
    int32_t cfg_pump_xfer_us;    /* simulated SPI transaction time */

    /* --- contracts (writer: guardian) --- */
    ll_contract_t contract[LL_NCONTRACTS];
    uint64_t incidents_total;
    char last_incident[32];
} ll_state_t;

#define LL_STATE_MAGIC 0x4c4c5354u /* "LLST" */
#define LL_STATE_VERSION 5

/* Map /lifeline_state. create=1 only in the guardian. NULL on failure. */
ll_state_t *ll_state_open(int create);

/* Append one cycle record (doser only). */
void ll_state_push_cycle(ll_state_t *st, const ll_cycle_t *c);

static inline const char *ll_comp_name(int idx)
{
    static const char *n[] = { "sensor", "pumpdrv", "doser", "telemetry" };
    return idx >= 0 && idx < LL_NCOMP ? n[idx] : "?";
}

#endif
