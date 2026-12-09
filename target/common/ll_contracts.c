#include "ll_contracts.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set_default(ll_contract_t *c, const char *name, uint32_t limit, uint32_t nominal)
{
    memset(c, 0, sizeof(*c));
    snprintf(c->name, sizeof(c->name), "%s", name);
    c->limit_us = limit;
    c->nominal_us = nominal;
    c->ok = 1;
    c->incident_after = 1;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return s;
}

int ll_contracts_load(ll_state_t *st, const char *path)
{
    set_default(&st->contract[LL_K_DOSE_CYCLE], "dose_cycle", 2000, 0);
    set_default(&st->contract[LL_K_DOSE_PERIOD], "dose_period", 3000, 10000);
    set_default(&st->contract[LL_K_RESTART], "restart", 50000, 0);
    set_default(&st->contract[LL_K_HEARTBEAT], "heartbeat", 150000, 0);

    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char line[256], section[32] = "";
    int n = 0;
    while (fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash)
            *hash = '\0';
        char *s = trim(line);
        if (*s == '\0')
            continue;
        if (*s == '[') {
            char *end = strchr(s, ']');
            if (end) {
                *end = '\0';
                snprintf(section, sizeof(section), "%s", trim(s + 1));
            }
            continue;
        }
        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *key = trim(s), *val = trim(eq + 1);
        if (*val == '"')
            continue; /* strings (descriptions) are for the host */
        long v = strtol(val, NULL, 10);
        for (int i = 0; i < LL_NCONTRACTS; i++) {
            ll_contract_t *c = &st->contract[i];
            if (strcmp(c->name, section) != 0)
                continue;
            if (!strcmp(key, "max_us") || !strcmp(key, "max_jitter_us") ||
                !strcmp(key, "max_gap_us")) {
                c->limit_us = (uint32_t)v;
                n++;
            } else if (!strcmp(key, "period_us")) {
                c->nominal_us = (uint32_t)v;
                n++;
            } else if (!strcmp(key, "incident_after")) {
                c->incident_after = v > 0 ? (uint32_t)v : 1;
                n++;
            }
        }
    }
    fclose(f);
    return n;
}
