#ifndef LL_CONTRACTS_H
#define LL_CONTRACTS_H

#include "lifeline.h"

/* Fill st->contract[] with defaults, then override from a contracts.toml
 * file (simple `[section]` + `key = number` subset). Returns number of
 * values read from the file, or -1 if the file could not be opened. */
int ll_contracts_load(ll_state_t *st, const char *path);

#endif
