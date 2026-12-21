#include "gbt_client.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "yyjson.h"

#include "coinbase_builder.h"
#include "gbt_parser.h"
#include "global_state.h"
#include "miner_job.h"
#include "mining.h"
#include "pool.h"
#include "stratum_api.h"
#include "stratum_task.h"
#include "system.h"
#include "utils.h"

static const char *TAG = "gbt_client";

#define GBT_HTTP_READ_CHUNK_SIZE    (16384)
#define GBT_RPC_TIMEOUT_MS          (30000)
#define GBT_SAFETY_FALLBACK_MS      (30000)
#define GBT_LONGPOLL_TIMEOUT_MS     (65000)

static gbt_template_t s_template = { 0 };
static uint8_t s_cached_coinbase_tx[COINBASE_MAX_TX_LEN];
static size_t s_cached_coinbase_tx_len = 0;
static uint8_t s_current_merkle_root[32];
static uint8_t s_extranonce[8] = { 0 };
static uint64_t s_extranonce_counter = 0;

static TaskHandle_t s_gbt_task_handle = NULL;
static TaskHandle_t s_longpoll_task_handle = NULL;
static volatile bool s_longpoll_interrupted = false;
static volatile bool s_gbt_should_stop = false;
static char s_current_longpollid[GBT_LONGPOLLID_MAX_LEN] = { 0 };
static uint16_t s_active_pool_idx = 0;
static uint8_t s_slot_cursor = 0;

static void format_rpc_url(char *dst, size_t dst_size, const char *url, uint16_t port)
{
    if (!url) {
        dst[0] = '\0';
        return;
    }
    const char *scheme = "http://";
    if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0) {
        scheme = "";
    }
    const char *colon = strrchr(url, ':');
    if (colon && colon > url + 6) {
        snprintf(dst, dst_size, "%s%s", scheme, url);
    } else {
        snprintf(dst, dst_size, "%s%s:%u", scheme, url, port > 0 ? port : 8332);
    }
}

static void decode_display_hash_to_header_order(const char *hex_str, uint8_t dest[32])
{
    uint8_t tmp[32];
    hex2bin(hex_str, tmp, sizeof(tmp));
    for (size_t i = 0; i < 32; i++) {
        dest[i] = tmp[31 - i];
    }
}

static void gbt_stop_longpoll_task(void)
{
    s_gbt_should_stop = true;
    if (s_longpoll_task_handle) {
        xTaskNotifyGive(s_longpoll_task_handle);
    }
}

void gbt_close_connection(GlobalState *gs, uint16_t pool_idx)
{
    (void)gs;
    if (pool_idx == s_active_pool_idx) {
        gbt_stop_longpoll_task();
    }
}

void gbt_abort_connection(uint16_t pool_idx)
{
    if (pool_idx == s_active_pool_idx) {
        gbt_stop_longpoll_task();
        if (s_gbt_task_handle) {
            xTaskNotifyGive(s_gbt_task_handle);
        }
    }
}

static esp_err_t http_write_all(esp_http_client_handle_t client, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        int ret = esp_http_client_write(client, buf + sent, len - sent);
        if (ret <= 0) {
            ESP_LOGE(TAG, "Failed writing to HTTP client (ret=%d)", ret);
            return ESP_FAIL;
        }
        sent += (size_t)ret;
    }
    return ESP_OK;
}

static esp_err_t http_write_hex_bytes(esp_http_client_handle_t client, const uint8_t *data, size_t len)
{
    char hex_chunk[1024];
    size_t chunk_bytes = sizeof(hex_chunk) / 2;

    for (size_t pos = 0; pos < len; pos += chunk_bytes) {
        size_t to_write = (len - pos > chunk_bytes) ? chunk_bytes : (len - pos);
        for (size_t i = 0; i < to_write; i++) {
            uint8_t byte = data[pos + i];
            hex_chunk[i * 2]     = "0123456789abcdef"[(byte >> 4) & 0x0f];
            hex_chunk[i * 2 + 1] = "0123456789abcdef"[byte & 0x0f];
        }
        ESP_RETURN_ON_ERROR(http_write_all(client, hex_chunk, to_write * 2), TAG, "stream hex chunk");
    }
    return ESP_OK;
}

static void gbt_longpoll_task(void *pvParameters)
{
    GlobalState *gs = (GlobalState *)pvParameters;
    char longpoll_url[160];
    char post_data[256];

    while (!s_gbt_should_stop) {
        // Wait until notified of a new longpollid
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        if (s_gbt_should_stop || s_current_longpollid[0] == '\0') {
            continue;
        }

        PoolConfig *pool = &gs->SYSTEM_MODULE.pools[s_active_pool_idx];
        if (!pool->url || pool->url[0] == '\0') {
            continue;
        }

        format_rpc_url(longpoll_url, sizeof(longpoll_url), pool->url, pool->port);
        snprintf(post_data, sizeof(post_data),
                 "{\"jsonrpc\":\"1.0\",\"id\":\"lp\",\"method\":\"getblocktemplate\",\"params\":[{\"rules\":[\"segwit\"],\"longpollid\":\"%s\"}]}",
                 s_current_longpollid);

        esp_http_client_config_t config = {
            .url = longpoll_url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = GBT_LONGPOLL_TIMEOUT_MS,
        };

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        if (pool->user && pool->user[0] != '\0') {
            esp_http_client_set_username(client, pool->user);
            esp_http_client_set_password(client, pool->pass ? pool->pass : "");
            esp_http_client_set_authtype(client, HTTP_AUTH_TYPE_BASIC);
        }
        esp_http_client_set_header(client, "Content-Type", "application/json");

        esp_err_t err = esp_http_client_open(client, strlen(post_data));
        if (err == ESP_OK) {
            http_write_all(client, post_data, strlen(post_data));
            esp_http_client_fetch_headers(client);

            int status = esp_http_client_get_status_code(client);
            if (status == 200) {
                ESP_LOGI(TAG, "Long-poll unblocked! New block detected on network");
                s_longpoll_interrupted = true;
                if (s_gbt_task_handle) {
                    xTaskNotifyGive(s_gbt_task_handle);
                }
            }
            esp_http_client_close(client);
        }
        esp_http_client_cleanup(client);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    s_longpoll_task_handle = NULL;
    vTaskDelete(NULL);
}

esp_err_t gbt_run(GlobalState *gs, uint16_t pool_idx, const stratum_connection_info_t *addr)
{
    (void)addr;
    if (!gs || pool_idx >= MAX_POOLS) {
        return ESP_ERR_INVALID_ARG;
    }

    PoolConfig *pool = &gs->SYSTEM_MODULE.pools[pool_idx];
    s_active_pool_idx = pool_idx;
    s_gbt_task_handle = xTaskGetCurrentTaskHandle();
    s_gbt_should_stop = false;

    // Strict validation: payout_address must decode to a valid Bitcoin script
    if (!coinbase_validate_address(pool->payout_address)) {
        ESP_LOGE(TAG, "Pool %u GBT payout address '%s' is INVALID. Aborting GBT.",
                 pool_idx, pool->payout_address ? pool->payout_address : "");
        POOL_set_connection_info(gs, pool_idx, "GBT: Invalid payout address");
        return ESP_ERR_INVALID_ARG;
    }

    // Lazy initialization of GBT PSRAM buffers
    ESP_RETURN_ON_ERROR(gbt_template_init(&s_template), TAG, "allocate GBT PSRAM buffers");

    uint8_t *chunk = esp_psram_is_initialized()
        ? (uint8_t *)heap_caps_malloc(GBT_HTTP_READ_CHUNK_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
        : NULL;
    if (!chunk) {
        chunk = (uint8_t *)malloc(GBT_HTTP_READ_CHUNK_SIZE);
    }
    if (!chunk) {
        ESP_LOGE(TAG, "Failed to allocate GBT HTTP read buffer");
        POOL_set_connection_info(gs, pool_idx, "GBT: Out of memory");
        return ESP_ERR_NO_MEM;
    }

    // Spawn background long-poll task if not already running
    if (!s_longpoll_task_handle) {
        xTaskCreate(gbt_longpoll_task, "gbt_longpoll", 4096, gs, 3, &s_longpoll_task_handle);
    }

    char rpc_url[160];
    format_rpc_url(rpc_url, sizeof(rpc_url), pool->url, pool->port);

    const char *gbt_req = "{\"jsonrpc\":\"1.0\",\"id\":\"gbt\",\"method\":\"getblocktemplate\",\"params\":[{\"rules\":[\"segwit\"]}]}";
    gbt_parser_t parser;

    ESP_LOGI(TAG, "Starting GBT mining against node %s (Payout: %s)", rpc_url, pool->payout_address);

    while (!stratum_reconnect_requested() && !s_gbt_should_stop) {
        gbt_template_reset(&s_template);
        gbt_parser_init(&parser);
        s_longpoll_interrupted = false;

        esp_http_client_config_t config = {
            .url = rpc_url,
            .method = HTTP_METHOD_POST,
            .timeout_ms = GBT_RPC_TIMEOUT_MS,
            .buffer_size = GBT_HTTP_READ_CHUNK_SIZE,
        };

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) {
            ESP_LOGE(TAG, "Failed to init HTTP client");
            POOL_set_connection_info(gs, pool_idx, "GBT: Internal error");
            gbt_stop_longpoll_task();
            free(chunk);
            return ESP_FAIL;
        }

        if (pool->user && pool->user[0] != '\0') {
            esp_http_client_set_username(client, pool->user);
            esp_http_client_set_password(client, pool->pass ? pool->pass : "");
            esp_http_client_set_authtype(client, HTTP_AUTH_TYPE_BASIC);
        }
        esp_http_client_set_header(client, "Content-Type", "application/json");

        int64_t fetch_start_us = esp_timer_get_time();
        esp_err_t err = esp_http_client_open(client, strlen(gbt_req));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open GBT POST request: %s", esp_err_to_name(err));
            POOL_set_connection_info(gs, pool_idx, "GBT: Connection failed");
            esp_http_client_cleanup(client);
            gbt_stop_longpoll_task();
            free(chunk);
            return err;
        }

        http_write_all(client, gbt_req, strlen(gbt_req));
        int content_length = esp_http_client_fetch_headers(client);
        (void)content_length;
        int status_code = esp_http_client_get_status_code(client);

        if (status_code != 200) {
            char err_buf[128] = {0};
            char conn_err[64];
            int r = esp_http_client_read(client, err_buf, sizeof(err_buf) - 1);
            if (r > 0 && (strstr(err_buf, "initial sync") || strstr(err_buf, "downloading blocks") || strstr(err_buf, "-10"))) {
                snprintf(conn_err, sizeof(conn_err), "GBT: Node in IBD (500)");
            } else if (status_code == 401) {
                snprintf(conn_err, sizeof(conn_err), "GBT: Auth rejected (401)");
            } else {
                snprintf(conn_err, sizeof(conn_err), "GBT: HTTP %d", status_code);
            }
            POOL_set_connection_info(gs, pool_idx, conn_err);
            ESP_LOGE(TAG, "GBT request failed with HTTP %d%s%s", status_code, r > 0 ? ": " : "", r > 0 ? err_buf : "");
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            gbt_stop_longpoll_task();
            free(chunk);
            return ESP_FAIL;
        }

        // Stream JSON directly into the parser in 16 KB chunks
        int read_len = 0;
        while ((read_len = esp_http_client_read(client, (char *)chunk, GBT_HTTP_READ_CHUNK_SIZE)) > 0) {
            err = gbt_parser_feed(&parser, &s_template, chunk, (size_t)read_len);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "GBT parser error: %s", parser.error_msg);
                break;
            }
        }

        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        if (err != ESP_OK || s_template.height == 0 || s_template.nbits == 0) {
            ESP_LOGE(TAG, "Failed to stream complete GBT template");
            POOL_set_connection_info(gs, pool_idx, "GBT: Parse error");
            gbt_stop_longpoll_task();
            free(chunk);
            return ESP_FAIL;
        }

        int64_t elapsed_ms = (esp_timer_get_time() - fetch_start_us) / 1000;
        ESP_LOGI(TAG, "GBT Template #%" PRIu32 " streamed in %" PRId64 " ms: %zu txs, %zu raw bytes in PSRAM",
                 s_template.height, elapsed_ms, s_template.tx_count, s_template.raw_tx_len);

        // Build rolling extranonce
        s_extranonce_counter++;
        s_extranonce[0] = (uint8_t)(s_extranonce_counter & 0xff);
        s_extranonce[1] = (uint8_t)((s_extranonce_counter >> 8) & 0xff);
        s_extranonce[2] = (uint8_t)((s_extranonce_counter >> 16) & 0xff);
        s_extranonce[3] = (uint8_t)((s_extranonce_counter >> 24) & 0xff);
        uint32_t rnd = esp_random();
        s_extranonce[4] = (uint8_t)(rnd & 0xff);
        s_extranonce[5] = (uint8_t)((rnd >> 8) & 0xff);
        s_extranonce[6] = (uint8_t)((rnd >> 16) & 0xff);
        s_extranonce[7] = (uint8_t)((rnd >> 24) & 0xff);

        uint8_t coinbase_txid[32];
        err = coinbase_build_tx(s_template.height,
                                s_template.coinbase_value,
                                pool->payout_address,
                                s_template.default_witness_commitment,
                                s_extranonce,
                                sizeof(s_extranonce),
                                pool->miner_tag,
                                s_cached_coinbase_tx,
                                sizeof(s_cached_coinbase_tx),
                                &s_cached_coinbase_tx_len,
                                coinbase_txid);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed building coinbase tx");
            gbt_stop_longpoll_task();
            free(chunk);
            return err;
        }

        coinbase_update_merkle_root(coinbase_txid,
                                    s_template.merkle_path,
                                    s_template.merkle_path_count,
                                    s_current_merkle_root);

        // Notify long-poll task of new longpollid
        if (s_template.longpollid[0] != '\0') {
            strlcpy(s_current_longpollid, s_template.longpollid, sizeof(s_current_longpollid));
            if (s_longpoll_task_handle) {
                xTaskNotifyGive(s_longpoll_task_handle);
            }
        }

        // Activate job in per-pool ring buffer and notify create_jobs_task
        s_slot_cursor = (uint8_t)((s_slot_cursor + 1) % MINER_JOB_POOL_SIZE);
        miner_job_t *target_job = POOL_get_job_slot(gs, pool_idx, s_slot_cursor);
        if (!target_job) {
            ESP_LOGE(TAG, "Failed to obtain job slot for pool %u", pool_idx);
            gbt_stop_longpoll_task();
            free(chunk);
            return ESP_FAIL;
        }

        target_job->type = JOB_TYPE_GBT;
        target_job->pool_id = (uint8_t)pool_idx;
        nbits_to_target(s_template.nbits, target_job->pool_target);
        double net_diff = target_to_diff(target_job->pool_target);
        target_job->version_mask = BIP320_VERSION_ROLLING_MASK;
        target_job->version = s_template.version;
        target_job->ntime = s_template.curtime;
        target_job->nbits = s_template.nbits;
        target_job->clean_jobs = true;
        target_job->extranonce1_len = 0;
        target_job->extranonce2_len = 0;

        // Convert previousblockhash display hex (BE) to Bitcoin header byte order (LE)
        decode_display_hash_to_header_order(s_template.previous_block_hash, target_job->prev_hash);

        memcpy(target_job->merkle_root, s_current_merkle_root, 32);
        snprintf(target_job->job_id, sizeof(target_job->job_id), "gbt-%" PRIu32, s_template.height);

        POOL_notify_work_received(gs, pool_idx);
        POOL_set_difficulty(gs, pool_idx, net_diff);

        char conn_info[64];
        snprintf(conn_info, sizeof(conn_info), "GBT: Block %" PRIu32, s_template.height);
        POOL_set_connection_info(gs, pool_idx, conn_info);

        bool is_active_pool = stratum_check_primary_handover(gs, pool_idx);
        if (is_active_pool) {
            gs->block_height = (int)s_template.height;
            SYSTEM_notify_new_ntime(gs, target_job->ntime);
            if (gs->create_jobs_task_handle) {
                xTaskNotify(gs->create_jobs_task_handle,
                            POOL_encode_job_notification(pool_idx, s_slot_cursor),
                            eSetValueWithOverwrite);
            }
        }

        // Wait for long-poll unblock or safety fallback timeout (30 seconds)
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(GBT_SAFETY_FALLBACK_MS));

        if (s_longpoll_interrupted) {
            ESP_LOGI(TAG, "Switching to next block template immediately via Long-Poll interrupt");
        }
    }

    gbt_stop_longpoll_task();
    free(chunk);
    return ESP_OK;
}

esp_err_t gbt_submit_block(GlobalState *gs,
                           const asic_job_t *active_job,
                           uint32_t nonce,
                           uint32_t rolled_version)
{
    if (!gs || !active_job || active_job->pool_id >= MAX_POOLS) {
        return ESP_ERR_INVALID_ARG;
    }

    PoolConfig *pool = &gs->SYSTEM_MODULE.pools[active_job->pool_id];
    if (!pool->url || pool->url[0] == '\0') {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!");
    ESP_LOGI(TAG, "FOUND SOLVED BLOCK ON BITCOIN NETWORK! SUBMITTING BLOCK!");
    ESP_LOGI(TAG, "!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!");

    char rpc_url[160];
    format_rpc_url(rpc_url, sizeof(rpc_url), pool->url, pool->port);

    uint8_t header[80];
    uint32_t final_version = rolled_version != 0 ? rolled_version : active_job->version;
    asic_job_header(active_job, nonce, final_version, header);

    // Calculate tx count varint (1 coinbase + s_template.tx_count)
    uint8_t varint_buf[9];
    size_t total_txs = 1 + s_template.tx_count;
    size_t varint_len = 0;
    if (total_txs < 0xfd) {
        varint_buf[0] = (uint8_t)total_txs;
        varint_len = 1;
    } else if (total_txs <= 0xffff) {
        varint_buf[0] = 0xfd;
        varint_buf[1] = total_txs & 0xff;
        varint_buf[2] = (total_txs >> 8) & 0xff;
        varint_len = 3;
    } else {
        varint_buf[0] = 0xfe;
        varint_buf[1] = total_txs & 0xff;
        varint_buf[2] = (total_txs >> 8) & 0xff;
        varint_buf[3] = (total_txs >> 16) & 0xff;
        varint_buf[4] = (total_txs >> 24) & 0xff;
        varint_len = 5;
    }

    const char *prefix = "{\"jsonrpc\":\"1.0\",\"id\":\"submit\",\"method\":\"submitblock\",\"params\":[\"";
    const char *suffix = "\"]}";

    size_t block_hex_len = (80 + varint_len + s_cached_coinbase_tx_len + s_template.raw_tx_len) * 2;
    size_t content_length = strlen(prefix) + block_hex_len + strlen(suffix);

    esp_http_client_config_t config = {
        .url = rpc_url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = GBT_RPC_TIMEOUT_MS,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        ESP_LOGE(TAG, "Failed to init HTTP client for submitblock");
        return ESP_FAIL;
    }

    if (pool->user && pool->user[0] != '\0') {
        esp_http_client_set_username(client, pool->user);
        esp_http_client_set_password(client, pool->pass ? pool->pass : "");
        esp_http_client_set_authtype(client, HTTP_AUTH_TYPE_BASIC);
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");

    esp_err_t err = esp_http_client_open(client, content_length);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open submitblock request: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    // 1. JSON prefix
    http_write_all(client, prefix, strlen(prefix));

    // 2. 80-byte winning header in hex
    http_write_hex_bytes(client, header, sizeof(header));

    // 3. Tx count varint in hex
    http_write_hex_bytes(client, varint_buf, varint_len);

    // 4. Coinbase tx in hex
    http_write_hex_bytes(client, s_cached_coinbase_tx, s_cached_coinbase_tx_len);

    // 5. Stream the entire PSRAM raw tx data in 1 KB chunks directly from byte 0 to end
    if (s_template.raw_tx_len > 0) {
        http_write_hex_bytes(client, s_template.raw_tx_data, s_template.raw_tx_len);
    }

    // 6. JSON suffix
    http_write_all(client, suffix, strlen(suffix));

    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);

    char response_buf[512] = { 0 };
    int resp_len = esp_http_client_read(client, response_buf, sizeof(response_buf) - 1);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    ESP_LOGI(TAG, "submitblock response (HTTP %d): %s", status, response_buf);

    if (resp_len > 0) {
        yyjson_doc *doc = yyjson_read(response_buf, (size_t)resp_len, 0);
        if (doc) {
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *res = yyjson_obj_get(root, "result");
            yyjson_val *err_item = yyjson_obj_get(root, "error");
            if ((!res || yyjson_is_null(res)) && (!err_item || yyjson_is_null(err_item))) {
                ESP_LOGI(TAG, "SUCCESS! BLOCK ACCEPTED BY BITCOIN NETWORK!");
                POOL_notify_submitted_share(gs, active_job->pool_id);
                POOL_notify_accepted_share(gs, active_job->pool_id);
                yyjson_doc_free(doc);
                return ESP_OK;
            }
            yyjson_doc_free(doc);
        }
    }

    return ESP_FAIL;
}

int gbt_submit_share(GlobalState *gs,
                     const asic_job_t *active_job,
                     uint32_t nonce,
                     uint32_t rolled_version,
                     uint64_t *sent_time_us)
{
    if (!gs || !active_job) {
        return -1;
    }

    if (sent_time_us) {
        *sent_time_us = esp_timer_get_time();
    }

    uint8_t hash_result[32];
    if (!mining_nonce_hash(active_job, nonce, rolled_version, hash_result)) {
        return -1;
    }

    uint8_t network_target[32];
    nbits_to_target(active_job->nbits, network_target);

    double diff = target_to_diff(hash_result);
    double net_diff = target_to_diff(network_target);

    ESP_LOGI(TAG, "GBT Share evaluated: diff=%.2f, net_diff=%.2f, nonce=0x%08" PRIx32,
             diff, net_diff, nonce);

    if (uint256_lte(hash_result, network_target)) {
        esp_err_t err = gbt_submit_block(gs, active_job, nonce, rolled_version);
        return (err == ESP_OK) ? 0 : -1;
    }

    // Standard share does not meet network difficulty; in solo GBT mining, only full blocks are submitted
    return 0;
}

const stratum_driver_t g_gbt_driver = {
    .protocol = STRATUM_PROTOCOL_GBT,
    .name = "GBT",
    .run = gbt_run,
    .close_connection = gbt_close_connection,
    .abort_connection = gbt_abort_connection,
    .submit_share = gbt_submit_share,
};
