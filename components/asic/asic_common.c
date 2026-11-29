#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdio.h>
#include <math.h>
#include <arpa/inet.h>
#include "asic_common.h"
#include "bm_job_packet.h"
#include "bm1397.h"
#include "mining.h"
#include "serial.h"
#include "esp_log.h"
#include "crc.h"
#include "esp_timer.h"
#include "pll.h"
#include "utils.h"

#define PREAMBLE 0xAA55

static const char * TAG = "common";
static char asic_chain_error[96];

static void format_asic_indices(char *buffer, size_t buffer_size, int first_index, int end_index)
{
    size_t offset = 0;

    for (int index = first_index; index < end_index; index++) {
        int written = snprintf(buffer + offset, buffer_size - offset, "%s%d", index == first_index ? "" : ",", index);
        if (written < 0 || (size_t) written >= buffer_size - offset) {
            snprintf(buffer, buffer_size, "%d-%d", first_index, end_index - 1);
            return;
        }

        offset += written;
    }
}

void clear_asic_chain_error(void)
{
    asic_chain_error[0] = '\0';
}

const char *get_asic_chain_error(void)
{
    return asic_chain_error[0] == '\0' ? NULL : asic_chain_error;
}

unsigned char _reverse_bits(unsigned char num)
{
    unsigned char reversed = 0;
    int i;

    for (i = 0; i < 8; i++) {
        reversed <<= 1;      // Left shift the reversed variable by 1
        reversed |= num & 1; // Use bitwise OR to set the rightmost bit of reversed to the current bit of num
        num >>= 1;           // Right shift num by 1 to get the next bit
    }

    return reversed;
}

int _largest_power_of_two(int num)
{
    int power = 0;

    while (num > 1) {
        num = num >> 1;
        power++;
    }

    return 1 << power;
}

int _next_power_of_two(int num)
{
    if (num <= 1)
        return 1;

    int power = 1;

    while (power < num) {
        power <<= 1;
    }

    return power;
}

int count_asic_chips_with_id_alias(uint16_t asic_count, uint16_t chip_id, uint16_t chip_id_alias, int chip_id_response_length)
{
    uint8_t buffer[11] = {0};

    clear_asic_chain_error();

    int chip_counter = 0;
    while (true) {
        int received = SERIAL_rx(buffer, chip_id_response_length, 1000);
        if (received == 0) break;

        if (received == -1) {
            ESP_LOGE(TAG, "Error reading CHIP_ID");
            break;
        }

        if (received != chip_id_response_length) {
            ESP_LOGE(TAG, "Invalid CHIP_ID response length: expected %d, got %d", chip_id_response_length, received);
            ESP_LOG_BUFFER_HEX(TAG, buffer, received);
            break;
        }

        uint16_t received_preamble = (buffer[0] << 8) | buffer[1];
        if (received_preamble != PREAMBLE) {
            ESP_LOGW(TAG, "Preamble mismatch: expected 0x%04x, got 0x%04x", PREAMBLE, received_preamble);
            ESP_LOG_BUFFER_HEX(TAG, buffer, received);
            continue;
        }

        uint16_t received_chip_id = (buffer[2] << 8) | buffer[3];
        if (received_chip_id != chip_id && received_chip_id != chip_id_alias) {
            if (chip_id == chip_id_alias) {
                ESP_LOGW(TAG, "CHIP_ID response mismatch: expected 0x%04x, got 0x%04x", chip_id, received_chip_id);
            } else {
                ESP_LOGW(TAG, "CHIP_ID response mismatch: expected 0x%04x or 0x%04x, got 0x%04x", chip_id, chip_id_alias, received_chip_id);
            }
            ESP_LOG_BUFFER_HEX(TAG, buffer, received);
            continue;
        }

        if (crc5(buffer + 2, received - 2) != 0) {
            ESP_LOGW(TAG, "Checksum failed on CHIP_ID response");
            ESP_LOG_BUFFER_HEX(TAG, buffer, received);
            continue;
        }

        ESP_LOGI(TAG, "Chip %d detected: CORE_NUM: 0x%02x ADDR: 0x%02x", chip_counter, buffer[4], buffer[5]);

        chip_counter++;
    }    
    
    if (chip_counter != asic_count) {
        ESP_LOGE(TAG, "%i chip(s) detected on the chain, expected %i", chip_counter, asic_count);

        char asic_indices[64];
        if (chip_counter < asic_count) {
            format_asic_indices(asic_indices, sizeof(asic_indices), chip_counter, asic_count);
            snprintf(asic_chain_error, sizeof(asic_chain_error), "ASIC %s not found", asic_indices);
        } else {
            format_asic_indices(asic_indices, sizeof(asic_indices), asic_count, chip_counter);
            snprintf(asic_chain_error, sizeof(asic_chain_error), "Unexpected ASIC %s detected", asic_indices);
        }
        ESP_LOGE(TAG, "%s", asic_chain_error);

        return 0;
    }

    return chip_counter;
}

int count_asic_chips(uint16_t asic_count, uint16_t chip_id, int chip_id_response_length)
{
    return count_asic_chips_with_id_alias(asic_count, chip_id, chip_id, chip_id_response_length);
}

esp_err_t receive_work(uint8_t * buffer, int buffer_size, uint64_t *out_timestamp_us)
{
    int received = SERIAL_rx(buffer, buffer_size, 10000);
    if (out_timestamp_us) {
        *out_timestamp_us = esp_timer_get_time();
    }

    if (received < 0) {
        ESP_LOGE(TAG, "UART error in serial RX");
        return ESP_FAIL;
    }

    if (received == 0) {
        ESP_LOGD(TAG, "UART timeout in serial RX");
        return ESP_FAIL;
    }

    if (received != buffer_size) {
        ESP_LOGE(TAG, "Invalid response length %i", received);
        ESP_LOG_BUFFER_HEX(TAG, buffer, received);
        SERIAL_clear_buffer();
        return ESP_FAIL;
    }

    uint16_t received_preamble = (buffer[0] << 8) | buffer[1];
    if (received_preamble != PREAMBLE) {
        ESP_LOGE(TAG, "Preamble mismatch: got 0x%04x, expected 0x%04x", received_preamble, PREAMBLE);
        ESP_LOG_BUFFER_HEX(TAG, buffer, received);
        SERIAL_clear_buffer();
        return ESP_FAIL;
    }

    if (crc5(buffer + 2, buffer_size - 2) != 0) {
        ESP_LOGE(TAG, "Checksum failed on response");        
        ESP_LOG_BUFFER_HEX(TAG, buffer, received);
        SERIAL_clear_buffer();
        return ESP_FAIL;
    }

    return ESP_OK;
}

void get_difficulty_mask(uint8_t difficulty_power, uint8_t *job_difficulty_mask)
{
    // Register 0x14 (TICKET_MASK) filters candidate nonces by requiring `difficulty_power` leading zero bits.
    // The mask is a contiguous bitmask (1 << power) - 1, representing difficulty 2^power.
    uint32_t mask = (difficulty_power >= 32) ? 0xFFFFFFFFU : ((1U << difficulty_power) - 1);

    job_difficulty_mask[0] = 0x00;
    job_difficulty_mask[1] = 0x14; // TICKET_MASK

    job_difficulty_mask[2] = _reverse_bits((mask >> 24) & 0xFF);
    job_difficulty_mask[3] = _reverse_bits((mask >> 16) & 0xFF);
    job_difficulty_mask[4] = _reverse_bits((mask >>  8) & 0xFF);
    job_difficulty_mask[5] = _reverse_bits( mask        & 0xFF);
}

uint8_t calculate_effective_asic_difficulty(double expected_ghs)
{
    double raw_diff = expected_ghs * 1e9 / NONCE_SPACE;
    if (raw_diff < 1.5) {
        return 0;
    }

    return (uint8_t)(log2(raw_diff / 1.5) + 1);
}

uint16_t bm_address_stride(uint16_t addr_space, uint16_t max_addr_stride, size_t asic_count)
{
    if (addr_space == 0 || max_addr_stride == 0 || asic_count == 0 || asic_count > addr_space) {
        return 0;
    }

    uint16_t stride = (uint16_t)(addr_space / asic_count);
    return (stride > max_addr_stride) ? max_addr_stride : stride;
}

double bm_serial_nonces_per_core(uint16_t addr_space, uint16_t max_addr_stride, size_t asic_count, size_t cores)
{
    uint16_t stride = bm_address_stride(addr_space, max_addr_stride, asic_count);
    if (stride == 0 || cores == 0) {
        return 0.0;
    }

    int cores_up = _next_power_of_two((int)cores);
    return (NONCE_SPACE / (double)cores_up) * ((double)stride / (double)addr_space);
}

uint32_t calculate_bm_hcn(uint16_t addr_space, uint16_t max_addr_stride, double nonce_percent, float frequency_mhz, size_t asic_count, size_t cores)
{
    if (nonce_percent <= 0.0 || frequency_mhz <= 0.0f) {
        return 0;
    }

    double hcn_space = bm_serial_nonces_per_core(addr_space, max_addr_stride, asic_count, cores);
    if (hcn_space <= 0.0) {
        return 0;
    }

    double hcn_raw = nonce_percent * (hcn_space * (double)FREQ_MULT / (double)frequency_mhz * 0.5);
    if (hcn_raw <= (double)BM13XX_HCN_RELOAD_OVERRUN) {
        return 0;
    }

    return (uint32_t)hcn_raw - BM13XX_HCN_RELOAD_OVERRUN;
}

float calculate_bm_hcn_timeout_ms(uint32_t hcn, size_t small_cores, size_t cores, uint64_t version_size, float timeout_percent)
{
    if (hcn == 0 || cores == 0 || small_cores < cores) {
        return 0.0f;
    }

    int cores_up = _next_power_of_two((int)cores);
    int small_cores_up = _next_power_of_two((int)small_cores);
    float midstates = (float)small_cores_up / (float)cores_up;
    float serial_versions = (float)version_size / midstates;
    if (serial_versions < 1.0f) {
        serial_versions = 1.0f;
    }

    // 1 HCN unit = 2 periods of the 25 MHz crystal = 80 ns = 1 / 12,500 ms
    float fullspace_timeout_ms = serial_versions * ((float)hcn / 12500.0f);
    return timeout_percent * fullspace_timeout_ms;
}

float calculate_bm_timeout_ms(uint16_t addr_space, uint16_t max_addr_stride, float frequency_mhz, size_t asic_count, size_t small_cores, size_t cores, uint64_t version_size, float timeout_percent)
{
    if (small_cores < cores || frequency_mhz <= 0.0f) {
        return 0.0f;
    }

    double serial_nonces = bm_serial_nonces_per_core(addr_space, max_addr_stride, asic_count, cores);
    if (serial_nonces <= 0.0) {
        return 0.0f;
    }

    // Round up to the nearest power of 2 some asic constants
    int cores_up = _next_power_of_two((int)cores);
    int small_cores_up = _next_power_of_two((int)small_cores);

    // Calculate the time to scan the full nonce * version space
    // effectively how many iterations we have to do
    // First we remove the parallel nonces/versions
    // then we end up with `time = space / frequency`
    float midstates = (float)small_cores_up / (float)cores_up;
    float serial_versions = (float)version_size / midstates;
    if (serial_versions < 1.0f) {
        serial_versions = 1.0f;
    }
    float fullspace_timeout_ms = serial_versions * (float)serial_nonces / (frequency_mhz * 1000.0f);

    return timeout_percent * fullspace_timeout_ms;
}

bool bm13xx_decode_job_result(asic_job_store_t *store,
                              uint8_t small_core_bits,
                              uint16_t address_stride,
                              uint32_t wire_nonce,
                              uint8_t wire_chip_slot,
                              uint16_t wire_version,
                              task_result *result)
{
    if (address_stride == 0 || result == NULL) {
        return false;
    }

    uint8_t slot = bm_decode_wire_job_slot(wire_chip_slot, small_core_bits);
    uint8_t small_core_id = bm_decode_wire_sub_id(wire_chip_slot, small_core_bits);

    if (!asic_job_store_lookup(store, slot, &result->job)) {
        return false;
    }

    uint32_t nonce_h = ntohl(wire_nonce);
    uint8_t asic_nr = (uint8_t)(((nonce_h >> 17) & 0xff) / address_stride);
    uint8_t core_id = (uint8_t)((nonce_h >> 25) & 0x7f);
    uint32_t version_bits = ((uint32_t)ntohs(wire_version) << 13);
    uint32_t mask = result->job.version_mask & BIP320_VERSION_ROLLING_MASK;
    result->rolled_version = (result->job.version & ~mask) | (version_bits & mask);
    result->nonce = wire_nonce;
    result->asic_nr = asic_nr;
    result->core_id = core_id;
    result->small_core_id = small_core_id;

    return true;
}

bool bm1397_decode_job_result(asic_job_store_t *store,
                              uint16_t address_stride,
                              uint32_t wire_nonce,
                              uint8_t wire_chip_slot,
                              task_result *result)
{
    if (address_stride == 0 || result == NULL) {
        return false;
    }

    uint8_t slot = bm_decode_wire_job_slot(wire_chip_slot, BM1397_MIDSTATE_BITS);
    uint8_t rx_midstate_index = bm_decode_wire_sub_id(wire_chip_slot, BM1397_MIDSTATE_BITS);

    if (!asic_job_store_lookup(store, slot, &result->job)) {
        return false;
    }

    uint32_t rolled_version = result->job.version;
    for (int i = 0; i < rx_midstate_index; i++) {
        rolled_version = increment_bitmask(rolled_version, result->job.version_mask);
    }

    uint32_t nonce_h = ntohl(wire_nonce);
    uint8_t asic_nr = (uint8_t)(((nonce_h >> 17) & 0xff) / address_stride);
    uint8_t core_id = (uint8_t)((nonce_h >> 25) & 0x7f);

    result->rolled_version = rolled_version;
    result->nonce = wire_nonce;
    result->asic_nr = asic_nr;
    result->core_id = core_id;
    result->small_core_id = (uint8_t)(wire_chip_slot & 0x0f);

    return true;
}

void bm13xx_clear_work(asic_job_store_t *store)
{
    if (store) {
        asic_job_store_invalidate_all(store);
    }
}

void bm13xx_init_job_slots(asic_job_store_t *store, uint16_t capacity)
{
    if (!store || capacity == 0) {
        return;
    }
    if (store->entries != NULL) {
        bm13xx_destroy_job_slots(store);
    }
    asic_job_slot_entry_t *entries = (asic_job_slot_entry_t *)calloc(capacity, sizeof(asic_job_slot_entry_t));
    if (entries == NULL) {
        ESP_LOGE(TAG, "Failed to allocate %u Bitmain job slots", capacity);
        return;
    }
    asic_job_store_init(store, entries, capacity);
}

void bm13xx_destroy_job_slots(asic_job_store_t *store)
{
    if (!store) {
        return;
    }
    asic_job_store_destroy(store);
    if (store->entries != NULL) {
        free(store->entries);
        store->entries = NULL;
    }
}

#define MAX_TELEMETRY_CHIPS 8
#define MAX_TELEMETRY_CORES 512

// Map a column-ordered byte (bits 0..3 left column, 4..7 right column)
// to Unicode Braille U+2800..U+28FF (dot 7 is at bit 6, not bit 3).
static void mask_to_braille_utf8(uint8_t m, char out[4])
{
    uint8_t p = (m & 0x87) | ((m & 0x08) << 3) | ((m & 0x70) >> 1);
    out[0] = (char)0xE2;
    out[1] = (char)(0xA0 | (p >> 6));
    out[2] = (char)(0x80 | (p & 0x3F));
    out[3] = '\0';
}

typedef struct {
    uint16_t mask;
    uint16_t share_count;
} core_telemetry_t;

static core_telemetry_t seen_small_cores[MAX_TELEMETRY_CHIPS][MAX_TELEMETRY_CORES] = {0};
static uint32_t processed_shares = 0;

void log_share_telemetry(uint8_t asic_nr, uint16_t core_id, uint8_t small_core_id,
                         uint16_t max_cores, uint8_t max_small_cores)
{
    if (asic_nr < MAX_TELEMETRY_CHIPS && core_id < MAX_TELEMETRY_CORES && small_core_id < 16) {
        seen_small_cores[asic_nr][core_id].mask |= (uint16_t)(1U << small_core_id);
        if (seen_small_cores[asic_nr][core_id].share_count < UINT16_MAX) {
            seen_small_cores[asic_nr][core_id].share_count++;
        }
    }

    processed_shares++;
    if (processed_shares % 10000 == 0) {
        log_share_telemetry_summary(max_cores, max_small_cores);
    }
}

void log_share_telemetry_summary(uint16_t max_cores, uint8_t max_small_cores)
{
    int num_chars = (max_small_cores + 7) / 8;
    if (num_chars < 1) {
        num_chars = 1;
    } else if (num_chars > 2) {
        num_chars = 2;
    }

    ESP_LOGI("telemetry", "--- Small Core Telemetry Summary (%lu shares) ---", (unsigned long)processed_shares);
    for (int chip = 0; chip < MAX_TELEMETRY_CHIPS; chip++) {
        int active_cores = 0;
        int active_small_cores = 0;
        int highest_core = -1;
        uint32_t chip_shares = 0;

        for (int core = 0; core < MAX_TELEMETRY_CORES; core++) {
            core_telemetry_t tel = seen_small_cores[chip][core];
            if (tel.share_count > 0) {
                active_cores++;
                active_small_cores += __builtin_popcount(tel.mask);
                highest_core = core;
                chip_shares += tel.share_count;
            }
        }
        if (active_cores == 0) {
            continue;
        }

        int display_cores = (max_cores > 0 && max_cores <= MAX_TELEMETRY_CORES) ? max_cores : MAX_TELEMETRY_CORES;
        if (highest_core + 1 > display_cores) {
            display_cores = highest_core + 1;
        }
        int rows = (display_cores + 15) / 16;
        if (rows * 16 > MAX_TELEMETRY_CORES) {
            rows = MAX_TELEMETRY_CORES / 16;
        }

        ESP_LOGI("telemetry", "ASIC %d: active_cores=%d active_small_cores=%d shares=%lu (%d Braille char(s)/core, 'x'=0 shares):",
                 chip, active_cores, active_small_cores, (unsigned long)chip_shares, num_chars);
        for (int r = 0; r < rows; r++) {
            char line_buf[256];
            int offset = 0;
            offset += snprintf(line_buf + offset, sizeof(line_buf) - offset, "  C%03d-%03d: ", r * 16, r * 16 + 15);
            for (int c = 0; c < 16; c++) {
                int core = r * 16 + c;
                core_telemetry_t tel = seen_small_cores[chip][core];
                if (tel.share_count > 0) {
                    char lo[4];
                    mask_to_braille_utf8((uint8_t)(tel.mask & 0xFF), lo);
                    if (num_chars == 2) {
                        char hi[4];
                        mask_to_braille_utf8((uint8_t)((tel.mask >> 8) & 0xFF), hi);
                        offset += snprintf(line_buf + offset, sizeof(line_buf) - offset, "%s%s ", lo, hi);
                    } else {
                        offset += snprintf(line_buf + offset, sizeof(line_buf) - offset, "%s ", lo);
                    }
                } else {
                    if (num_chars == 2) {
                        offset += snprintf(line_buf + offset, sizeof(line_buf) - offset, "xx ");
                    } else {
                        offset += snprintf(line_buf + offset, sizeof(line_buf) - offset, "x ");
                    }
                }
            }
            ESP_LOGI("telemetry", "%s", line_buf);
        }

        // Find the maximum count of small cores seen on any core with >= 150 shares
        int max_seen = 0;
        for (int core = 0; core < MAX_TELEMETRY_CORES; core++) {
            core_telemetry_t tel = seen_small_cores[chip][core];
            if (tel.share_count >= 150) {
                int count = __builtin_popcount(tel.mask);
                if (count > max_seen) {
                    max_seen = count;
                }
            }
        }

        // Print any specific anomalies (cores with >= 150 shares but less than max_seen)
        if (max_seen > 0) {
            for (int core = 0; core < MAX_TELEMETRY_CORES; core++) {
                core_telemetry_t tel = seen_small_cores[chip][core];
                if (tel.share_count >= 150) {
                    int count = __builtin_popcount(tel.mask);
                    if (count < max_seen) {
                        int low = 0;
                        int high = 0;
                        if (tel.mask != 0) {
                            low = __builtin_ctz(tel.mask);
                            high = 31 - __builtin_clz(tel.mask);
                        }
                        ESP_LOGW("telemetry", "  -> ASIC %d Core %d has only %d small cores (max is %d)! range %d-%d (mask 0x%04X, shares %u)",
                                 chip, core, count, max_seen, low, high, tel.mask, tel.share_count);
                    }
                }
            }
        }
    }
}
