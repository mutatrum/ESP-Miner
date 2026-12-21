#ifndef COINBASE_BUILDER_H_
#define COINBASE_BUILDER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define COINBASE_MAX_SCRIPT_PUBKEY_LEN  (83)
#define COINBASE_MAX_SCRIPTSIG_LEN      (100)
#define COINBASE_MAX_TX_LEN             (1024)
#define COINBASE_MAX_MERKLE_BRANCHES    (32)
#define COINBASE_DEFAULT_TAG            "/AxeOS/"
#define COINBASE_MAX_TAG_LEN            (64)

/**
 * Validate that an address is a valid Bitcoin address (P2PKH, P2SH, P2WPKH, P2WSH, P2TR).
 */
bool coinbase_validate_address(const char *address);

/**
 * Convert a Bitcoin address to its corresponding scriptPubKey.
 */
esp_err_t coinbase_address_to_script(const char *address,
                                     uint8_t *script,
                                     size_t script_cap,
                                     size_t *script_len);

/**
 * Build a BIP 34 compliant coinbase scriptSig containing block height, miner tag, and extranonce.
 * Strictly verifies consensus length constraint: 2 <= scriptsig_len <= 100 bytes.
 */
esp_err_t coinbase_build_scriptsig(uint32_t height,
                                  const uint8_t *extranonce,
                                  size_t extranonce_len,
                                  const char *tag,
                                  uint8_t *scriptsig,
                                  size_t *scriptsig_len);

/**
 * Build a complete coinbase transaction (both witness and legacy serialized formats).
 * Calculates the 32-byte coinbase txid for Merkle tree insertion.
 */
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
                            uint8_t coinbase_txid[32]);

/**
 * Compute the initial Merkle tree and extract the Coinbase Merkle branch.
 * Stores up to MAX_MERKLE_BRANCHES hashes in merkle_path.
 */
esp_err_t coinbase_compute_merkle_path(const uint8_t coinbase_txid[32],
                                       const uint8_t *txid_hashes,
                                       size_t tx_count,
                                       uint8_t merkle_path[COINBASE_MAX_MERKLE_BRANCHES][32],
                                       size_t *merkle_path_count,
                                       uint8_t merkle_root[32]);

/**
 * Streaming O(log N) Merkle branch accumulator for leaf 0 (coinbase).
 * Computes the coinbase Merkle branch incrementally as template txids arrive,
 * without storing the full list of transaction hashes.
 */
typedef struct {
    uint8_t stack[COINBASE_MAX_MERKLE_BRANCHES][32];
    uint8_t merkle_path[COINBASE_MAX_MERKLE_BRANCHES][32];
    size_t subtree_level;
    size_t subtree_count;
    size_t path_count;
    bool finalized;
} coinbase_merkle_stream_t;

/**
 * Initialize a streaming Merkle branch accumulator before pushing template txids.
 */
void coinbase_merkle_stream_init(coinbase_merkle_stream_t *stream);

/**
 * Push a single non-coinbase transaction hash (32-byte internal byte order)
 * into the streaming Merkle branch accumulator.
 */
esp_err_t coinbase_merkle_stream_push_txid(coinbase_merkle_stream_t *stream,
                                           const uint8_t txid[32]);

/**
 * Finalize the streaming Merkle branch accumulator after the last template txid.
 * Outputs the Coinbase Merkle branch (merkle_path and merkle_path_count).
 */
void coinbase_merkle_stream_finish(coinbase_merkle_stream_t *stream,
                                   uint8_t merkle_path[COINBASE_MAX_MERKLE_BRANCHES][32],
                                   size_t *merkle_path_count);

/**
 * Fast extranonce roll: updates Merkle root using the cached Coinbase Merkle branch (< 5 microseconds).
 */
void coinbase_update_merkle_root(const uint8_t new_coinbase_txid[32],
                                 const uint8_t merkle_path[COINBASE_MAX_MERKLE_BRANCHES][32],
                                 size_t merkle_path_count,
                                 uint8_t new_merkle_root[32]);

/**
 * Serialize an 80-byte Bitcoin block header from canonical Bitcoin header byte order.
 */
void coinbase_serialize_block_header(uint32_t version,
                                    const uint8_t prev_block_hash[32],
                                    const uint8_t merkle_root[32],
                                    uint32_t ntime,
                                    uint32_t nbits,
                                    uint32_t nonce,
                                    uint8_t header[80]);

#ifdef __cplusplus
}
#endif

#endif // COINBASE_BUILDER_H_
