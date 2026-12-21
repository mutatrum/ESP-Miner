#ifndef GBT_CLIENT_H_
#define GBT_CLIENT_H_

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "asic_job.h"
#include "stratum_driver.h"

struct GlobalState;
typedef struct GlobalState GlobalState;

#ifdef __cplusplus
extern "C" {
#endif

extern const stratum_driver_t g_gbt_driver;

/**
 * Main worker loop for Direct GBT Solo Mining.
 * Dispatched from stratum_task when pool protocol is STRATUM_PROTOCOL_GBT.
 */
esp_err_t gbt_run(GlobalState *gs, uint16_t pool_idx, const stratum_connection_info_t *addr);

void gbt_close_connection(GlobalState *gs, uint16_t pool_idx);

void gbt_abort_connection(uint16_t pool_idx);

/**
 * Submit share / found block to the connected Bitcoin Core node via submitblock.
 */
int gbt_submit_share(GlobalState *gs,
                     const asic_job_t *active_job,
                     uint32_t nonce,
                     uint32_t rolled_version,
                     uint64_t *sent_time_us);

/**
 * Direct submitblock RPC execution.
 */
esp_err_t gbt_submit_block(GlobalState *gs,
                           const asic_job_t *active_job,
                           uint32_t nonce,
                           uint32_t rolled_version);

#ifdef __cplusplus
}
#endif

#endif // GBT_CLIENT_H_
