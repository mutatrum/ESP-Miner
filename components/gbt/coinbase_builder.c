#include "coinbase_builder.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "coinbase_decoder.h"
#include "esp_check.h"
#include "esp_log.h"
#include "mining_job_bytes.h"
#include "utils.h"

static const char *TAG = "coinbase_builder";

#define COINBASE_VERSION 2

bool coinbase_validate_address(const char *address)
{
    if (!address || address[0] == '\0') {
        return false;
    }
    uint8_t script[COINBASE_MAX_SCRIPT_PUBKEY_LEN];
    size_t script_len = 0;
    return coinbase_address_to_script(address, script, sizeof(script), &script_len) == ESP_OK;
}

esp_err_t coinbase_address_to_script(const char *address,
                                     uint8_t *script,
                                     size_t script_cap,
                                     size_t *script_len)
{
    if (!address || !address[0] || !script || !script_len) {
        return ESP_ERR_INVALID_ARG;
    }
    *script_len = 0;

    size_t len = coinbase_decode_address_to_scriptpubkey(address, script, script_cap);
    if (len == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    *script_len = len;
    return ESP_OK;
}

static esp_err_t build_bip34_height_script(uint32_t height, uint8_t *height_script, size_t *height_script_len)
{
    if (!height_script || !height_script_len) {
        return ESP_ERR_INVALID_ARG;
    }

    if (height == 0) {
        height_script[0] = OP_0;
        *height_script_len = 1;
        return ESP_OK;
    }
    if (height <= 16) {
        height_script[0] = (uint8_t)(OP_1 + height - 1);
        *height_script_len = 1;
        return ESP_OK;
    }

    uint8_t encoded[5];
    size_t len = 0;
    uint32_t value = height;
    while (value > 0) {
        encoded[len++] = value & 0xff;
        value >>= 8;
    }
    if (encoded[len - 1] & 0x80) {
        encoded[len++] = 0;
    }
    if (len > 5) {
        return ESP_ERR_INVALID_ARG;
    }

    height_script[0] = (uint8_t)len;
    memcpy(height_script + 1, encoded, len);
    *height_script_len = len + 1;
    return ESP_OK;
}

esp_err_t coinbase_build_scriptsig(uint32_t height,
                                  const uint8_t *extranonce,
                                  size_t extranonce_len,
                                  const char *tag,
                                  uint8_t *scriptsig,
                                  size_t *scriptsig_len)
{
    if (!scriptsig || !scriptsig_len || extranonce_len > 16) {
        return ESP_ERR_INVALID_ARG;
    }

    const char *effective_tag = (tag && tag[0] != '\0') ? tag : COINBASE_DEFAULT_TAG;
    size_t tag_len = strlen(effective_tag);
    if (tag_len > COINBASE_MAX_TAG_LEN) {
        tag_len = COINBASE_MAX_TAG_LEN;
    }

    uint8_t height_script[6];
    size_t height_script_len = 0;
    ESP_RETURN_ON_ERROR(build_bip34_height_script(height, height_script, &height_script_len),
                        TAG, "build BIP34 height script");

    size_t pos = 0;

    // 1. BIP 34 height push
    memcpy(scriptsig + pos, height_script, height_script_len);
    pos += height_script_len;

    // 2. Miner tag push (opcode + data)
    scriptsig[pos++] = (uint8_t)tag_len;
    memcpy(scriptsig + pos, effective_tag, tag_len);
    pos += tag_len;

    // 3. Extranonce push (opcode + data)
    if (extranonce_len > 0) {
        scriptsig[pos++] = (uint8_t)extranonce_len;
        if (extranonce) {
            memcpy(scriptsig + pos, extranonce, extranonce_len);
        } else {
            memset(scriptsig + pos, 0, extranonce_len);
        }
        pos += extranonce_len;
    }

    // Bitcoin consensus constraint: 2 <= scriptsig_len <= 100
    if (pos < 2 || pos > COINBASE_MAX_SCRIPTSIG_LEN) {
        ESP_LOGE(TAG, "Coinbase scriptSig len %zu exceeds bounds (2..100)", pos);
        return ESP_ERR_INVALID_SIZE;
    }

    *scriptsig_len = pos;
    return ESP_OK;
}

static size_t serialize_coinbase_internal(uint32_t height,
                                         uint64_t coinbase_value,
                                         const uint8_t *payout_script,
                                         size_t payout_script_len,
                                         const uint8_t *commitment_script,
                                         size_t commitment_script_len,
                                         const uint8_t *extranonce,
                                         size_t extranonce_len,
                                         const char *tag,
                                         bool include_witness,
                                         uint8_t *out,
                                         size_t out_cap)
{
    uint8_t scriptsig[COINBASE_MAX_SCRIPTSIG_LEN];
    size_t scriptsig_len = 0;
    if (coinbase_build_scriptsig(height, extranonce, extranonce_len, tag, scriptsig, &scriptsig_len) != ESP_OK) {
        return 0;
    }

    size_t pos = 0;

    // Version (uint32 LE)
    if (out && pos + 4 <= out_cap) {
        write_le32(out + pos, COINBASE_VERSION);
    }
    pos += 4;

    // Witness marker and flag (0x00, 0x01)
    if (include_witness) {
        if (out && pos + 2 <= out_cap) {
            out[pos + 0] = 0x00;
            out[pos + 1] = 0x01;
        }
        pos += 2;
    }

    // Input count: 1
    pos += coinbase_encode_varint(out ? out + pos : NULL, 1);

    // Prevout: 32 zero bytes
    if (out && pos + 32 <= out_cap) {
        memset(out + pos, 0, 32);
    }
    pos += 32;

    // Prevout index: 0xffffffff
    if (out && pos + 4 <= out_cap) {
        memset(out + pos, 0xff, 4);
    }
    pos += 4;

    // scriptSig length + bytes
    pos += coinbase_encode_varint(out ? out + pos : NULL, scriptsig_len);
    if (out && pos + scriptsig_len <= out_cap) {
        memcpy(out + pos, scriptsig, scriptsig_len);
    }
    pos += scriptsig_len;

    // Sequence: 0xffffffff
    if (out && pos + 4 <= out_cap) {
        memset(out + pos, 0xff, 4);
    }
    pos += 4;

    // Output count: 1 or 2
    uint64_t output_count = (commitment_script_len > 0) ? 2 : 1;
    pos += coinbase_encode_varint(out ? out + pos : NULL, output_count);

    // Output 1: Payout value + script
    if (out && pos + 8 <= out_cap) {
        write_le32(out + pos, (uint32_t)(coinbase_value & 0xffffffffULL));
        write_le32(out + pos + 4, (uint32_t)(coinbase_value >> 32));
    }
    pos += 8;

    pos += coinbase_encode_varint(out ? out + pos : NULL, payout_script_len);
    if (out && pos + payout_script_len <= out_cap) {
        memcpy(out + pos, payout_script, payout_script_len);
    }
    pos += payout_script_len;

    // Output 2: SegWit commitment (value = 0)
    if (commitment_script_len > 0) {
        if (out && pos + 8 <= out_cap) {
            memset(out + pos, 0, 8);
        }
        pos += 8;

        pos += coinbase_encode_varint(out ? out + pos : NULL, commitment_script_len);
        if (out && pos + commitment_script_len <= out_cap) {
            memcpy(out + pos, commitment_script, commitment_script_len);
        }
        pos += commitment_script_len;
    }

    // Witness stack (if include_witness)
    if (include_witness) {
        pos += coinbase_encode_varint(out ? out + pos : NULL, 1);  // 1 stack item
        pos += coinbase_encode_varint(out ? out + pos : NULL, 32); // 32 bytes witness reserved value
        if (out && pos + 32 <= out_cap) {
            memset(out + pos, 0, 32);
        }
        pos += 32;
    }

    // Locktime: 0 (uint32 LE)
    if (out && pos + 4 <= out_cap) {
        memset(out + pos, 0, 4);
    }
    pos += 4;

    return pos;
}

esp_err_t coinbase_build_tx(uint32_t height,
                            uint64_t coinbase_value,
                            const char *payout_address,
                            const char *witness_commitment_hex,
                            const uint8_t *extranonce,
                            size_t extranonce_len,
                            const char *tag,
                            uint8_t *coinbase_tx,
                            size_t coinbase_tx_cap,
                            size_t *coinbase_tx_len,
                            uint8_t coinbase_txid[32])
{
    if (!payout_address || !coinbase_tx || !coinbase_tx_len || !coinbase_txid) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t payout_script[COINBASE_MAX_SCRIPT_PUBKEY_LEN];
    size_t payout_script_len = 0;
    ESP_RETURN_ON_ERROR(coinbase_address_to_script(payout_address, payout_script, sizeof(payout_script), &payout_script_len),
                        TAG, "parse payout address");

    uint8_t commitment_script[COINBASE_MAX_SCRIPT_PUBKEY_LEN];
    size_t commitment_script_len = 0;
    if (witness_commitment_hex && witness_commitment_hex[0] != '\0') {
        size_t hex_len = strlen(witness_commitment_hex);
        commitment_script_len = hex_len / 2;
        if (hex_len % 2 != 0 || commitment_script_len > sizeof(commitment_script)) {
            ESP_LOGE(TAG, "Invalid witness commitment hex length: %zu", hex_len);
            return ESP_ERR_INVALID_ARG;
        }
        if (hex2bin(witness_commitment_hex, commitment_script, commitment_script_len) != commitment_script_len) {
            ESP_LOGE(TAG, "Failed decoding witness commitment hex");
            return ESP_ERR_INVALID_ARG;
        }
    }

    bool include_witness = (commitment_script_len > 0);

    // 1. Build full coinbase tx (with witness if segwit commitment present)
    size_t full_len = serialize_coinbase_internal(height, coinbase_value,
                                                  payout_script, payout_script_len,
                                                  commitment_script, commitment_script_len,
                                                  extranonce, extranonce_len, tag,
                                                  include_witness, NULL, 0);
    if (full_len == 0 || full_len > coinbase_tx_cap) {
        return ESP_ERR_INVALID_SIZE;
    }
    serialize_coinbase_internal(height, coinbase_value,
                                payout_script, payout_script_len,
                                commitment_script, commitment_script_len,
                                extranonce, extranonce_len, tag,
                                include_witness, coinbase_tx, coinbase_tx_cap);
    *coinbase_tx_len = full_len;

    // 2. Build legacy coinbase tx (to compute coinbase_txid without witness data)
    uint8_t legacy_buf[COINBASE_MAX_TX_LEN];
    size_t legacy_len = serialize_coinbase_internal(height, coinbase_value,
                                                    payout_script, payout_script_len,
                                                    commitment_script, commitment_script_len,
                                                    extranonce, extranonce_len, tag,
                                                    false, legacy_buf, sizeof(legacy_buf));
    if (legacy_len == 0) {
        return ESP_ERR_INVALID_SIZE;
    }

    // Double SHA-256 of legacy serialization gives txid
    double_sha256_bin(legacy_buf, legacy_len, coinbase_txid);
    return ESP_OK;
}

void coinbase_merkle_stream_init(coinbase_merkle_stream_t *stream)
{
    if (!stream) {
        return;
    }
    memset(stream, 0, sizeof(*stream));
}

esp_err_t coinbase_merkle_stream_push_txid(coinbase_merkle_stream_t *stream,
                                           const uint8_t txid[32])
{
    if (!stream || !txid || stream->finalized) {
        return ESP_ERR_INVALID_ARG;
    }
    if (stream->subtree_level >= COINBASE_MAX_MERKLE_BRANCHES) {
        return ESP_ERR_NO_MEM;
    }

    uint8_t h[32];
    memcpy(h, txid, 32);

    size_t rel = stream->subtree_count;
    size_t level = 0;
    while ((rel & (1U << level)) != 0) {
        uint8_t pair[64];
        memcpy(pair, stream->stack[level], 32);
        memcpy(pair + 32, h, 32);
        double_sha256_bin(pair, sizeof(pair), h);
        level++;
    }

    memcpy(stream->stack[level], h, 32);
    stream->subtree_count++;

    if (stream->subtree_count == ((size_t)1U << stream->subtree_level)) {
        memcpy(stream->merkle_path[stream->path_count], h, 32);
        stream->path_count++;
        stream->subtree_level++;
        stream->subtree_count = 0;
    }

    return ESP_OK;
}

void coinbase_merkle_stream_finish(coinbase_merkle_stream_t *stream,
                                   uint8_t merkle_path[COINBASE_MAX_MERKLE_BRANCHES][32],
                                   size_t *merkle_path_count)
{
    if (!stream) {
        return;
    }

    if (!stream->finalized && stream->subtree_count > 0 &&
        stream->path_count < COINBASE_MAX_MERKLE_BRANCHES) {
        size_t rel = stream->subtree_count;
        size_t b = 0;
        while (((rel >> b) & 1U) == 0) {
            b++;
        }

        uint8_t h[32];
        memcpy(h, stream->stack[b], 32);

        for (size_t level = b; level < stream->subtree_level; level++) {
            uint8_t pair[64];
            if (level > b && ((rel >> level) & 1U) != 0) {
                memcpy(pair, stream->stack[level], 32);
                memcpy(pair + 32, h, 32);
            } else {
                memcpy(pair, h, 32);
                memcpy(pair + 32, h, 32);
            }
            double_sha256_bin(pair, sizeof(pair), h);
        }

        memcpy(stream->merkle_path[stream->path_count], h, 32);
        stream->path_count++;
        stream->subtree_count = 0;
    }

    stream->finalized = true;

    if (merkle_path && stream->path_count > 0) {
        memcpy(merkle_path, stream->merkle_path, stream->path_count * 32);
    }
    if (merkle_path_count) {
        *merkle_path_count = stream->path_count;
    }
}
