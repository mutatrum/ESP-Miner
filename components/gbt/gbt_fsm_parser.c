#include "gbt_fsm_parser.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "utils.h"
#include "yyjson.h"

static const char *TAG = "gbt_fsm_parser";

enum {
    TX_KEY_NONE = 0,
    TX_KEY_DATA,
    TX_KEY_TXID,
};

static void decode_txid_hex_to_internal_bin(const char *hex_str, uint8_t dest[32])
{
    // Bitcoin txid in JSON-RPC is big-endian display hex;
    // internal SHA-256 / Merkle tree byte order is reversed (little-endian).
    uint8_t tmp[32];
    hex2bin(hex_str, tmp, 32);
    for (int i = 0; i < 32; i++) {
        dest[i] = tmp[31 - i];
    }
}

static bool envelope_append(gbt_fsm_parser_t *parser, gbt_template_t *tmpl, char c)
{
    if (!tmpl->envelope_buf || tmpl->envelope_len + 1 >= tmpl->envelope_cap) {
        parser->has_error = true;
        strlcpy(parser->error_msg, "GBT outer JSON envelope overflow", sizeof(parser->error_msg));
        return false;
    }
    tmpl->envelope_buf[tmpl->envelope_len++] = c;
    return true;
}

static esp_err_t parse_envelope_yyjson(gbt_fsm_parser_t *parser, gbt_template_t *tmpl)
{
    tmpl->envelope_buf[tmpl->envelope_len] = '\0';

    yyjson_doc *doc = yyjson_read(tmpl->envelope_buf, tmpl->envelope_len, 0);
    if (!doc) {
        parser->has_error = true;
        strlcpy(parser->error_msg, "Failed to parse GBT JSON envelope", sizeof(parser->error_msg));
        return ESP_FAIL;
    }

    yyjson_val *root = yyjson_doc_get_root(doc);
    if (!yyjson_is_obj(root)) {
        yyjson_doc_free(doc);
        parser->has_error = true;
        strlcpy(parser->error_msg, "GBT JSON root is not an object", sizeof(parser->error_msg));
        return ESP_FAIL;
    }

    // Check JSON-RPC error field
    yyjson_val *err_val = yyjson_obj_get(root, "error");
    if (err_val && !yyjson_is_null(err_val)) {
        const char *msg = NULL;
        if (yyjson_is_obj(err_val)) {
            yyjson_val *msg_val = yyjson_obj_get(err_val, "message");
            if (yyjson_is_str(msg_val)) {
                msg = yyjson_get_str(msg_val);
            }
        } else if (yyjson_is_str(err_val)) {
            msg = yyjson_get_str(err_val);
        }
        parser->has_error = true;
        strlcpy(parser->error_msg, msg ? msg : "GBT RPC error", sizeof(parser->error_msg));
        yyjson_doc_free(doc);
        return ESP_FAIL;
    }

    // Support both JSON-RPC envelope {"result": {...}} and direct template object
    yyjson_val *res = yyjson_obj_get(root, "result");
    yyjson_val *obj = (res && yyjson_is_obj(res)) ? res : root;

    yyjson_val *v;
    if ((v = yyjson_obj_get(obj, "version")) && yyjson_is_uint(v)) {
        tmpl->version = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(obj, "curtime")) && yyjson_is_uint(v)) {
        tmpl->curtime = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(obj, "height")) && yyjson_is_uint(v)) {
        tmpl->height = (uint32_t)yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(obj, "coinbasevalue")) && yyjson_is_uint(v)) {
        tmpl->coinbase_value = yyjson_get_uint(v);
    }
    if ((v = yyjson_obj_get(obj, "bits")) && yyjson_is_str(v)) {
        tmpl->nbits = (uint32_t)strtoul(yyjson_get_str(v), NULL, 16);
    }
    if ((v = yyjson_obj_get(obj, "previousblockhash")) && yyjson_is_str(v)) {
        strlcpy(tmpl->previous_block_hash, yyjson_get_str(v), sizeof(tmpl->previous_block_hash));
    }
    if ((v = yyjson_obj_get(obj, "default_witness_commitment")) && yyjson_is_str(v)) {
        strlcpy(tmpl->default_witness_commitment, yyjson_get_str(v), sizeof(tmpl->default_witness_commitment));
    }
    if ((v = yyjson_obj_get(obj, "longpollid")) && yyjson_is_str(v)) {
        strlcpy(tmpl->longpollid, yyjson_get_str(v), sizeof(tmpl->longpollid));
    }

    yyjson_doc_free(doc);
    parser->template_complete = true;
    return ESP_OK;
}

esp_err_t gbt_template_init(gbt_template_t *tmpl)
{
    if (!tmpl) {
        return ESP_ERR_INVALID_ARG;
    }
    if (tmpl->allocated) {
        gbt_template_reset(tmpl);
        return ESP_OK;
    }

    if (tmpl->raw_tx_cap == 0) {
        tmpl->raw_tx_cap = GBT_MAX_RAW_TX_BYTES;
    }
    if (tmpl->tx_cap == 0) {
        tmpl->tx_cap = GBT_MAX_TX_COUNT;
    }
    if (tmpl->envelope_cap == 0) {
        tmpl->envelope_cap = GBT_ENVELOPE_BUF_SIZE;
    }

    if (esp_psram_is_initialized()) {
        tmpl->raw_tx_data  = (uint8_t *)heap_caps_malloc(tmpl->raw_tx_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        tmpl->txid_hashes  = (uint8_t *)heap_caps_malloc(tmpl->tx_cap * 32, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        tmpl->tx_offsets   = (uint32_t *)heap_caps_malloc(tmpl->tx_cap * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        tmpl->tx_lengths   = (uint32_t *)heap_caps_malloc(tmpl->tx_cap * sizeof(uint32_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        tmpl->envelope_buf = (char *)heap_caps_malloc(tmpl->envelope_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    if (!tmpl->raw_tx_data || !tmpl->txid_hashes || !tmpl->tx_offsets || !tmpl->tx_lengths || !tmpl->envelope_buf) {
        if (!tmpl->raw_tx_data)  tmpl->raw_tx_data  = (uint8_t *)malloc(tmpl->raw_tx_cap);
        if (!tmpl->txid_hashes)  tmpl->txid_hashes  = (uint8_t *)malloc(tmpl->tx_cap * 32);
        if (!tmpl->tx_offsets)   tmpl->tx_offsets   = (uint32_t *)malloc(tmpl->tx_cap * sizeof(uint32_t));
        if (!tmpl->tx_lengths)   tmpl->tx_lengths   = (uint32_t *)malloc(tmpl->tx_cap * sizeof(uint32_t));
        if (!tmpl->envelope_buf) tmpl->envelope_buf = (char *)malloc(tmpl->envelope_cap);
    }

    if (!tmpl->raw_tx_data || !tmpl->txid_hashes || !tmpl->tx_offsets || !tmpl->tx_lengths || !tmpl->envelope_buf) {
        ESP_LOGE(TAG, "Failed to allocate GBT PSRAM buffers (requested %zu bytes raw tx)", tmpl->raw_tx_cap);
        gbt_template_free(tmpl);
        return ESP_ERR_NO_MEM;
    }

    tmpl->allocated = true;
    gbt_template_reset(tmpl);
    return ESP_OK;
}

void gbt_template_reset(gbt_template_t *tmpl)
{
    if (!tmpl) return;

    tmpl->version = 0;
    tmpl->nbits = 0;
    tmpl->curtime = 0;
    tmpl->height = 0;
    tmpl->coinbase_value = 0;
    tmpl->previous_block_hash[0] = '\0';
    tmpl->default_witness_commitment[0] = '\0';
    tmpl->longpollid[0] = '\0';

    tmpl->raw_tx_len = 0;
    tmpl->tx_count = 0;
    tmpl->envelope_len = 0;
}

void gbt_template_free(gbt_template_t *tmpl)
{
    if (!tmpl) return;

    free(tmpl->raw_tx_data);
    free(tmpl->txid_hashes);
    free(tmpl->tx_offsets);
    free(tmpl->tx_lengths);
    free(tmpl->envelope_buf);

    tmpl->raw_tx_data = NULL;
    tmpl->txid_hashes = NULL;
    tmpl->tx_offsets = NULL;
    tmpl->tx_lengths = NULL;
    tmpl->envelope_buf = NULL;
    tmpl->raw_tx_len = 0;
    tmpl->tx_count = 0;
    tmpl->envelope_len = 0;
    tmpl->allocated = false;
}

void gbt_fsm_parser_init(gbt_fsm_parser_t *parser)
{
    if (!parser) return;
    memset(parser, 0, sizeof(*parser));
    parser->mode = GBT_STREAM_OUTER;
    parser->tx_state = GBT_TX_SEEK_KEY;
}

static void feed_tx_array_byte(gbt_fsm_parser_t *parser, gbt_template_t *tmpl, char c)
{
    // Outside any transaction object: look for '{' (new tx) or ']' (end of transactions array)
    if (parser->tx_obj_depth == 0) {
        if (c == ']') {
            if (envelope_append(parser, tmpl, ']')) {
                parser->bracket_depth--;
                parser->mode = GBT_STREAM_OUTER;
            }
        } else if (c == '{') {
            parser->tx_obj_depth = 1;
            parser->tx_state = GBT_TX_SEEK_KEY;
            parser->active_tx_key = TX_KEY_NONE;
            parser->current_tx_start_offset = tmpl->raw_tx_len;
        }
        return;
    }

    switch (parser->tx_state) {
        case GBT_TX_SEEK_KEY:
            if (c == '"') {
                parser->key_len = 0;
                parser->tx_escape_next = false;
                parser->tx_state = GBT_TX_READ_KEY;
            } else if (c == '}') {
                parser->tx_obj_depth--;
                if (parser->tx_obj_depth == 0 && tmpl->tx_count < tmpl->tx_cap) {
                    tmpl->tx_offsets[tmpl->tx_count] = (uint32_t)parser->current_tx_start_offset;
                    tmpl->tx_lengths[tmpl->tx_count] = (uint32_t)(tmpl->raw_tx_len - parser->current_tx_start_offset);
                    tmpl->tx_count++;
                }
            }
            break;

        case GBT_TX_READ_KEY:
            if (parser->tx_escape_next) {
                parser->tx_escape_next = false;
            } else if (c == '\\') {
                parser->tx_escape_next = true;
            } else if (c == '"') {
                parser->key_buf[parser->key_len] = '\0';
                if (strcmp(parser->key_buf, "data") == 0) {
                    parser->active_tx_key = TX_KEY_DATA;
                } else if (strcmp(parser->key_buf, "txid") == 0) {
                    parser->active_tx_key = TX_KEY_TXID;
                } else {
                    parser->active_tx_key = TX_KEY_NONE;
                }
                parser->tx_state = GBT_TX_AFTER_KEY;
            } else if (parser->key_len < sizeof(parser->key_buf) - 1) {
                parser->key_buf[parser->key_len++] = c;
            }
            break;

        case GBT_TX_AFTER_KEY:
            if (c == ':') {
                if (parser->active_tx_key == TX_KEY_DATA) {
                    parser->in_tx_data = false;
                    parser->has_carry_nibble = false;
                    parser->tx_state = GBT_TX_PARSE_DATA;
                } else if (parser->active_tx_key == TX_KEY_TXID) {
                    parser->in_tx_txid = false;
                    parser->txid_hex_len = 0;
                    parser->tx_state = GBT_TX_PARSE_TXID;
                } else {
                    parser->tx_skip_depth = 0;
                    parser->tx_in_string = false;
                    parser->tx_escape_next = false;
                    parser->tx_state = GBT_TX_SKIP_VALUE;
                }
            }
            break;

        case GBT_TX_PARSE_DATA:
            if (!parser->in_tx_data) {
                if (c == '"') {
                    parser->in_tx_data = true;
                    parser->has_carry_nibble = false;
                }
            } else {
                if (c == '"') {
                    parser->in_tx_data = false;
                    parser->tx_state = GBT_TX_SEEK_KEY;
                } else {
                    int nib = hex_val_table[(unsigned char)c];
                    if (nib >= 0) {
                        if (!parser->has_carry_nibble) {
                            parser->carry_nibble = (uint8_t)nib;
                            parser->has_carry_nibble = true;
                        } else {
                            uint8_t byte_val = (uint8_t)((parser->carry_nibble << 4) | (uint8_t)nib);
                            parser->has_carry_nibble = false;
                            if (tmpl->raw_tx_len < tmpl->raw_tx_cap) {
                                tmpl->raw_tx_data[tmpl->raw_tx_len++] = byte_val;
                            } else {
                                parser->has_error = true;
                                strlcpy(parser->error_msg, "Raw tx PSRAM buffer overflow", sizeof(parser->error_msg));
                            }
                        }
                    }
                }
            }
            break;

        case GBT_TX_PARSE_TXID:
            if (!parser->in_tx_txid) {
                if (c == '"') {
                    parser->in_tx_txid = true;
                    parser->txid_hex_len = 0;
                }
            } else {
                if (c == '"') {
                    parser->in_tx_txid = false;
                    if (parser->txid_hex_len == 64 && tmpl->tx_count < tmpl->tx_cap) {
                        parser->txid_hex_buf[64] = '\0';
                        decode_txid_hex_to_internal_bin(parser->txid_hex_buf,
                                                        tmpl->txid_hashes + (tmpl->tx_count * 32));
                    }
                    parser->tx_state = GBT_TX_SEEK_KEY;
                } else if (parser->txid_hex_len < 64 && isxdigit((unsigned char)c)) {
                    parser->txid_hex_buf[parser->txid_hex_len++] = c;
                }
            }
            break;

        case GBT_TX_SKIP_VALUE:
            if (parser->tx_in_string) {
                if (parser->tx_escape_next) {
                    parser->tx_escape_next = false;
                } else if (c == '\\') {
                    parser->tx_escape_next = true;
                } else if (c == '"') {
                    parser->tx_in_string = false;
                    if (parser->tx_skip_depth == 0) {
                        parser->tx_state = GBT_TX_SEEK_KEY;
                    }
                }
            } else {
                if (c == '"') {
                    parser->tx_in_string = true;
                } else if (c == '{' || c == '[') {
                    parser->tx_skip_depth++;
                } else if (c == '}' || c == ']') {
                    if (parser->tx_skip_depth > 0) {
                        parser->tx_skip_depth--;
                        if (parser->tx_skip_depth == 0) {
                            parser->tx_state = GBT_TX_SEEK_KEY;
                        }
                    } else if (c == '}') {
                        parser->tx_obj_depth--;
                        if (parser->tx_obj_depth == 0 && tmpl->tx_count < tmpl->tx_cap) {
                            tmpl->tx_offsets[tmpl->tx_count] = (uint32_t)parser->current_tx_start_offset;
                            tmpl->tx_lengths[tmpl->tx_count] = (uint32_t)(tmpl->raw_tx_len - parser->current_tx_start_offset);
                            tmpl->tx_count++;
                        }
                        parser->tx_state = GBT_TX_SEEK_KEY;
                    }
                } else if (c == ',' && parser->tx_skip_depth == 0) {
                    parser->tx_state = GBT_TX_SEEK_KEY;
                }
            }
            break;
    }
}

esp_err_t gbt_fsm_parser_feed(gbt_fsm_parser_t *parser,
                             gbt_template_t *tmpl,
                             const uint8_t *chunk,
                             size_t chunk_len)
{
    if (!parser || !tmpl || !chunk || !tmpl->allocated) {
        return ESP_ERR_INVALID_ARG;
    }

    for (size_t i = 0; i < chunk_len; i++) {
        if (parser->has_error) {
            return ESP_FAIL;
        }

        char c = (char)chunk[i];

        if (parser->mode == GBT_STREAM_IN_TX_ARRAY) {
            feed_tx_array_byte(parser, tmpl, c);
            continue;
        }

        if (!envelope_append(parser, tmpl, c)) {
            return ESP_FAIL;
        }

        if (parser->mode == GBT_STREAM_WAIT_TX_COLON) {
            if (c == ':') {
                parser->mode = GBT_STREAM_WAIT_TX_ARRAY;
                continue;
            } else if (isspace((unsigned char)c)) {
                continue;
            } else {
                parser->mode = GBT_STREAM_OUTER;
                // Fall through to track this byte normally in outer mode
            }
        }

        if (parser->mode == GBT_STREAM_WAIT_TX_ARRAY) {
            if (c == '[') {
                parser->bracket_depth++;
                parser->tx_obj_depth = 0;
                parser->tx_state = GBT_TX_SEEK_KEY;
                parser->mode = GBT_STREAM_IN_TX_ARRAY;
                continue;
            } else if (!isspace((unsigned char)c)) {
                parser->mode = GBT_STREAM_OUTER;
                // Fall through to track this byte normally in outer mode
            } else {
                continue;
            }
        }

        // GBT_STREAM_OUTER: track JSON string/nesting and intercept "transactions": [...]
        if (parser->in_string) {
            if (parser->escape_next) {
                parser->escape_next = false;
            } else if (c == '\\') {
                parser->escape_next = true;
            } else if (c == '"') {
                parser->in_string = false;
                if (parser->capturing_outer_key) {
                    parser->capturing_outer_key = false;
                    parser->key_buf[parser->key_len] = '\0';
                    if (strcmp(parser->key_buf, "transactions") == 0) {
                        parser->mode = GBT_STREAM_WAIT_TX_COLON;
                    }
                }
            } else if (parser->capturing_outer_key && parser->key_len < sizeof(parser->key_buf) - 1) {
                parser->key_buf[parser->key_len++] = c;
            }
        } else {
            if (c == '"') {
                parser->in_string = true;
                parser->escape_next = false;
                // Only intercept "transactions" at top-level or inside "result" object
                if (parser->bracket_depth == 0 && (parser->brace_depth == 1 || parser->brace_depth == 2)) {
                    parser->capturing_outer_key = true;
                    parser->key_len = 0;
                } else {
                    parser->capturing_outer_key = false;
                }
            } else if (c == '{') {
                parser->brace_depth++;
                parser->seen_root_open = true;
            } else if (c == '}') {
                parser->brace_depth--;
                if (parser->seen_root_open && parser->brace_depth == 0 && !parser->template_complete) {
                    return parse_envelope_yyjson(parser, tmpl);
                }
            } else if (c == '[') {
                parser->bracket_depth++;
            } else if (c == ']') {
                parser->bracket_depth--;
            }
        }
    }

    return parser->has_error ? ESP_FAIL : ESP_OK;
}
