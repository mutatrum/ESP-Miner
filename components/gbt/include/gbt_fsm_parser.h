#ifndef GBT_FSM_PARSER_H_
#define GBT_FSM_PARSER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "coinbase_builder.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GBT_MAX_RAW_TX_BYTES    (3800000)   // 3.8 MB buffer in PSRAM
#define GBT_ENVELOPE_BUF_SIZE   (16384)     // 16 KB buffer for outer JSON envelope (without transactions)
#define GBT_PREV_HASH_HEX_LEN   (65)
#define GBT_COMMITMENT_HEX_LEN  (96)
#define GBT_LONGPOLLID_MAX_LEN  (128)

typedef struct {
    uint32_t version;
    uint32_t nbits;
    uint32_t curtime;
    uint32_t height;
    uint64_t coinbase_value;
    char previous_block_hash[GBT_PREV_HASH_HEX_LEN];
    char default_witness_commitment[GBT_COMMITMENT_HEX_LEN];
    char longpollid[GBT_LONGPOLLID_MAX_LEN];

    // Static PSRAM buffer for raw serialized transactions (required by submitblock)
    uint8_t *raw_tx_data;
    size_t raw_tx_len;
    size_t raw_tx_cap;
    size_t tx_count;

    // Streaming O(log N) Merkle branch computed on-the-fly during parsing
    coinbase_merkle_stream_t merkle_stream;
    uint8_t merkle_path[COINBASE_MAX_MERKLE_BRANCHES][32];
    size_t merkle_path_count;

    // Reusable buffer for outer JSON envelope (with "transactions":[] spliced)
    char *envelope_buf;
    size_t envelope_len;
    size_t envelope_cap;

    bool allocated;
} gbt_template_t;

typedef enum {
    GBT_STREAM_OUTER = 0,
    GBT_STREAM_WAIT_TX_COLON,
    GBT_STREAM_WAIT_TX_ARRAY,
    GBT_STREAM_IN_TX_ARRAY,
} gbt_stream_mode_t;

typedef enum {
    GBT_TX_SEEK_KEY = 0,
    GBT_TX_READ_KEY,
    GBT_TX_AFTER_KEY,
    GBT_TX_PARSE_DATA,
    GBT_TX_PARSE_TXID,
    GBT_TX_SKIP_VALUE,
} gbt_tx_state_t;

typedef struct {
    gbt_stream_mode_t mode;
    gbt_tx_state_t tx_state;

    // Outer JSON tracking
    int brace_depth;
    int bracket_depth;
    bool seen_root_open;
    bool in_string;
    bool escape_next;
    bool capturing_outer_key;
    char key_buf[32];
    size_t key_len;

    // Transaction array/object tracking
    int tx_obj_depth;
    int tx_skip_depth;
    bool tx_in_string;
    bool tx_escape_next;
    int active_tx_key;

    // Streaming hex decode for tx "data"
    bool in_tx_data;
    bool has_carry_nibble;
    uint8_t carry_nibble;

    // Hex capture for tx "txid"
    bool in_tx_txid;
    char txid_hex_buf[65];
    size_t txid_hex_len;

    // Overall status
    bool has_error;
    char error_msg[64];
    bool template_complete;
} gbt_fsm_parser_t;

/**
 * Allocate the static PSRAM buffers for the template once.
 */
esp_err_t gbt_template_init(gbt_template_t *tmpl);

/**
 * Reset template counters before streaming a new block template.
 * Reuses existing PSRAM allocations with zero realloc overhead.
 */
void gbt_template_reset(gbt_template_t *tmpl);

/**
 * Free template PSRAM buffers if GBT mode is disabled.
 */
void gbt_template_free(gbt_template_t *tmpl);

/**
 * Initialize hybrid streaming parser state.
 */
void gbt_fsm_parser_init(gbt_fsm_parser_t *parser);

/**
 * Feed a chunk of incoming JSON bytes into the hybrid streaming parser.
 * Streams "transactions" ("data" directly into PSRAM and "txid" into the
 * streaming Merkle branch accumulator), splices "transactions":[] into the
 * outer JSON envelope, and parses the outer envelope with yyjson once the
 * root JSON object completes.
 */
esp_err_t gbt_fsm_parser_feed(gbt_fsm_parser_t *parser,
                             gbt_template_t *tmpl,
                             const uint8_t *chunk,
                             size_t chunk_len);

#ifdef __cplusplus
}
#endif

#endif // GBT_FSM_PARSER_H_
