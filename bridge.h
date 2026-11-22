#ifndef LHKT_BRIDGE_H
#define LHKT_BRIDGE_H

#include "loraham_kiss_tnc.h"

#ifdef __cplusplus
extern "C" {
#endif

int lhkt_bridge_run(const lhkt_config_t *cfg, lhkt_stats_t *stats);

#ifdef LHKT_TEST
void lhkt_test_bridge_set_radio_grace_ms(int64_t ms);
int64_t lhkt_test_bridge_radio_grace_next(int available, int64_t deadline_ms, int64_t now_ms);
int lhkt_test_bridge_radio_grace_expired(int64_t deadline_ms, int64_t now_ms);
#endif

#ifdef __cplusplus
}
#endif

#endif
