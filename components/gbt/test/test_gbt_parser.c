#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "unity.h"
#include "gbt_parser.h"
#include "utils.h"

static const char s_sample_gbt_json[] =
"{\n"
"  \"result\": {\n"
"    \"capabilities\": [\"proposal\"],\n"
"    \"version\": 536870912,\n"
"    \"previousblockhash\": \"000000000000000000021b7787bf4c2c01fa9596ddc81e9fcf08f88bb8ef8f87\",\n"
"    \"transactions\": [\n"
"      {\n"
"        \"data\": \"02000000010000000000000000000000000000000000000000000000000000000000000000ffffffff0100f2052a01000000160014000000000000000000000000000000000000000000000000\",\n"
"        \"txid\": \"4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b\",\n"
"        \"hash\": \"4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b\",\n"
"        \"fee\": 1000\n"
"      }\n"
"    ],\n"
"    \"coinbaseaux\": {\n"
"      \"flags\": \"\"\n"
"    },\n"
"    \"coinbasevalue\": 312500000,\n"
"    \"longpollid\": \"test_longpoll_id_9876\",\n"
"    \"target\": \"00000000000000000002b8610000000000000000000000000000000000000000\",\n"
"    \"mintime\": 1726870000,\n"
"    \"mutable\": [\"time\", \"transactions\", \"prevblock\"],\n"
"    \"noncerange\": \"00000000ffffffff\",\n"
"    \"sigoplimit\": 80000,\n"
"    \"sizelimit\": 4000000,\n"
"    \"weightlimit\": 4000000,\n"
"    \"curtime\": 1726870500,\n"
"    \"bits\": \"1702b861\",\n"
"    \"height\": 840000,\n"
"    \"default_witness_commitment\": \"aa21a9ed6f2334f5904d9c7adca3630f9a5658e45cc23588933b9f3feab9058b\"\n"
"  },\n"
"  \"error\": null,\n"
"  \"id\": 1\n"
"}\n";

TEST_CASE("GBT Parser - full JSON in single feed", "[gbt_parser]")
{
    gbt_template_t tmpl = {
        .raw_tx_cap = 16 * 1024,
    };
    esp_err_t err = gbt_template_init(&tmpl);
    TEST_ASSERT_EQUAL(ESP_OK, err);

    gbt_parser_t parser;
    gbt_parser_init(&parser);

    size_t json_len = strlen(s_sample_gbt_json);
    err = gbt_parser_feed(&parser, &tmpl, (const uint8_t *)s_sample_gbt_json, json_len);
    TEST_ASSERT_EQUAL(ESP_OK, err);

    TEST_ASSERT_EQUAL_UINT32(536870912, tmpl.version);
    TEST_ASSERT_EQUAL_UINT32(840000, tmpl.height);
    TEST_ASSERT_EQUAL_UINT32(1726870500, tmpl.curtime);
    TEST_ASSERT_EQUAL_HEX32(0x1702b861, tmpl.nbits);
    TEST_ASSERT_EQUAL_UINT64(312500000ULL, tmpl.coinbase_value);
    TEST_ASSERT_EQUAL_STRING("000000000000000000021b7787bf4c2c01fa9596ddc81e9fcf08f88bb8ef8f87", tmpl.previous_block_hash);
    TEST_ASSERT_EQUAL_STRING("test_longpoll_id_9876", tmpl.longpollid);
    TEST_ASSERT_EQUAL_STRING("aa21a9ed6f2334f5904d9c7adca3630f9a5658e45cc23588933b9f3feab9058b", tmpl.default_witness_commitment);

    TEST_ASSERT_EQUAL(1, tmpl.tx_count);
    TEST_ASSERT_EQUAL(77, tmpl.raw_tx_len);
    TEST_ASSERT_EQUAL(1, tmpl.merkle_path_count);

    // Verify first 4 bytes of tx data are version 2: 02 00 00 00
    TEST_ASSERT_EQUAL_HEX8(0x02, tmpl.raw_tx_data[0]);
    TEST_ASSERT_EQUAL_HEX8(0x00, tmpl.raw_tx_data[1]);
    TEST_ASSERT_EQUAL_HEX8(0x00, tmpl.raw_tx_data[2]);
    TEST_ASSERT_EQUAL_HEX8(0x00, tmpl.raw_tx_data[3]);

    // Verify merkle_path[0] equals the single txid in internal byte order (reversed from RPC display hex)
    // txid: "4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b"
    TEST_ASSERT_EQUAL_HEX8(0x3b, tmpl.merkle_path[0][0]);
    TEST_ASSERT_EQUAL_HEX8(0xa3, tmpl.merkle_path[0][1]);
    TEST_ASSERT_EQUAL_HEX8(0x4a, tmpl.merkle_path[0][31]);

    gbt_template_free(&tmpl);
}

TEST_CASE("GBT Parser - streaming in tiny chunks across token boundaries", "[gbt_parser]")
{
    gbt_template_t tmpl = {
        .raw_tx_cap = 16 * 1024,
    };
    esp_err_t err = gbt_template_init(&tmpl);
    TEST_ASSERT_EQUAL(ESP_OK, err);

    gbt_parser_t parser;
    gbt_parser_init(&parser);

    size_t json_len = strlen(s_sample_gbt_json);
    const size_t chunk_size = 7; // prime number to force splits across all possible byte alignments

    for (size_t offset = 0; offset < json_len; offset += chunk_size) {
        size_t len = (offset + chunk_size <= json_len) ? chunk_size : (json_len - offset);
        err = gbt_parser_feed(&parser, &tmpl, (const uint8_t *)(s_sample_gbt_json + offset), len);
        TEST_ASSERT_EQUAL(ESP_OK, err);
    }

    TEST_ASSERT_EQUAL_UINT32(536870912, tmpl.version);
    TEST_ASSERT_EQUAL_UINT32(840000, tmpl.height);
    TEST_ASSERT_EQUAL_UINT32(1726870500, tmpl.curtime);
    TEST_ASSERT_EQUAL_HEX32(0x1702b861, tmpl.nbits);
    TEST_ASSERT_EQUAL_UINT64(312500000ULL, tmpl.coinbase_value);
    TEST_ASSERT_EQUAL_STRING("000000000000000000021b7787bf4c2c01fa9596ddc81e9fcf08f88bb8ef8f87", tmpl.previous_block_hash);
    TEST_ASSERT_EQUAL_STRING("test_longpoll_id_9876", tmpl.longpollid);
    TEST_ASSERT_EQUAL_STRING("aa21a9ed6f2334f5904d9c7adca3630f9a5658e45cc23588933b9f3feab9058b", tmpl.default_witness_commitment);

    TEST_ASSERT_EQUAL(1, tmpl.tx_count);
    TEST_ASSERT_EQUAL(77, tmpl.raw_tx_len);
    TEST_ASSERT_EQUAL(1, tmpl.merkle_path_count);
    TEST_ASSERT_EQUAL_HEX8(0x3b, tmpl.merkle_path[0][0]);
    TEST_ASSERT_EQUAL_HEX8(0x4a, tmpl.merkle_path[0][31]);

    gbt_template_free(&tmpl);
}

TEST_CASE("GBT Parser - multiple transactions with depends arrays compute streaming merkle path", "[gbt_parser]")
{
    static const char multi_tx_json[] =
        "{"
        "\"result\":{"
        "\"version\":536870912,"
        "\"previousblockhash\":\"000000000000000000021b7787bf4c2c01fa9596ddc81e9fcf08f88bb8ef8f87\","
        "\"transactions\":["
        "{\"data\":\"01020304\",\"txid\":\"00000000000000000000000000000000000000000000000000000000000000aa\",\"depends\":[],\"fee\":100},"
        "{\"depends\":[1],\"txid\":\"bb000000000000000000000000000000000000000000000000000000000000cc\",\"data\":\"deadbeefcafe\"}"
        "],"
        "\"coinbasevalue\":312500500,"
        "\"curtime\":1726870600,"
        "\"bits\":\"1702b861\","
        "\"height\":840001"
        "},\"error\":null,\"id\":\"gbt\"}";

    gbt_template_t tmpl = {
        .raw_tx_cap = 4096,
    };
    TEST_ASSERT_EQUAL(ESP_OK, gbt_template_init(&tmpl));

    gbt_parser_t parser;
    gbt_parser_init(&parser);
    TEST_ASSERT_EQUAL(ESP_OK, gbt_parser_feed(&parser, &tmpl, (const uint8_t *)multi_tx_json, strlen(multi_tx_json)));

    TEST_ASSERT_EQUAL_UINT32(840001, tmpl.height);
    TEST_ASSERT_EQUAL_UINT64(312500500ULL, tmpl.coinbase_value);
    TEST_ASSERT_EQUAL(2, tmpl.tx_count);
    TEST_ASSERT_EQUAL(10, tmpl.raw_tx_len);
    TEST_ASSERT_EQUAL(2, tmpl.merkle_path_count);

    // merkle_path[0] is tx[0] reversed: 0xaa, 0x00, ...
    TEST_ASSERT_EQUAL_HEX8(0xaa, tmpl.merkle_path[0][0]);
    // merkle_path[1] is double_sha256(tx[1] || tx[1]) since 3 total leaves (coinbase, tx0, tx1)
    uint8_t tx1_bin[32] = { 0 };
    tx1_bin[0] = 0xcc;
    tx1_bin[31] = 0xbb;
    uint8_t pair[64];
    memcpy(pair, tx1_bin, 32);
    memcpy(pair + 32, tx1_bin, 32);
    uint8_t expected_path1[32];
    double_sha256_bin(pair, sizeof(pair), expected_path1);
    TEST_ASSERT_EQUAL_MEMORY(expected_path1, tmpl.merkle_path[1], 32);

    TEST_ASSERT_EQUAL_HEX8(0xde, tmpl.raw_tx_data[4]);
    TEST_ASSERT_EQUAL_HEX8(0xfe, tmpl.raw_tx_data[9]);

    gbt_template_free(&tmpl);
}

TEST_CASE("GBT Parser - JSON-RPC error object fails cleanly", "[gbt_parser]")
{
    static const char rpc_err_json[] =
        "{\"result\":null,\"error\":{\"code\":-10,\"message\":\"Bitcoin is downloading blocks...\"},\"id\":\"gbt\"}";

    gbt_template_t tmpl = {
        .raw_tx_cap = 4096,
    };
    TEST_ASSERT_EQUAL(ESP_OK, gbt_template_init(&tmpl));

    gbt_parser_t parser;
    gbt_parser_init(&parser);
    esp_err_t err = gbt_parser_feed(&parser, &tmpl, (const uint8_t *)rpc_err_json, strlen(rpc_err_json));
    TEST_ASSERT_EQUAL(ESP_FAIL, err);
    TEST_ASSERT_TRUE(parser.has_error);
    TEST_ASSERT_EQUAL_STRING("Bitcoin is downloading blocks...", parser.error_msg);

    gbt_template_free(&tmpl);
}

TEST_CASE("GBT Parser - missing or null result object fails cleanly", "[gbt_parser]")
{
    static const char null_result_json[] = "{\"result\":null,\"error\":null,\"id\":\"gbt\"}";

    gbt_template_t tmpl = {
        .raw_tx_cap = 4096,
    };
    TEST_ASSERT_EQUAL(ESP_OK, gbt_template_init(&tmpl));

    gbt_parser_t parser;
    gbt_parser_init(&parser);
    esp_err_t err = gbt_parser_feed(&parser, &tmpl, (const uint8_t *)null_result_json, strlen(null_result_json));
    TEST_ASSERT_EQUAL(ESP_FAIL, err);
    TEST_ASSERT_TRUE(parser.has_error);

    gbt_template_free(&tmpl);
}
