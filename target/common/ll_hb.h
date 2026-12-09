#ifndef LL_HB_H
#define LL_HB_H

#include "lifeline.h"

void ll_hb_init(ll_state_t *st, int comp_idx);
/* Call often; sends at most one heartbeat pulse per 50 ms. */
void ll_hb_tick(void);
/* True while fault injection asks this component to behave hung. */
int ll_hb_hung(void);

#endif
