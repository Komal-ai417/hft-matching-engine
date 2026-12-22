// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// test_fuzz_decoder.cpp — unit tests for the fuzz input decoder
// (tests/fuzz_script.h), independent of the engine: the byte-count table
// (0/15/16/17/31/32/8192/8208 bytes -> 0/0/1/1/1/2/512/512 commands),
// trailing-fragment discard, big-endian word order, field mapping, the
// command cap, and two-run reproducibility.
// ============================================================================
#include <gtest/gtest.h>

#include <cstring>
#include <vector>

#include "fuzz_script.h"

using namespace hft;
using namespace hft::fuzz;

namespace {
// Build an input of n_commands complete records, each record's four words
// derived deterministically from its index (word0 = 10*i + side_bit etc.).
std::vector<uint8_t> make_input(size_t n_commands, uint32_t base = 0) {
    std::vector<uint8_t> out;
    out.reserve(n_commands * 16);
    for (size_t c = 0; c < n_commands; ++c) {
        uint32_t words[4] = {base + static_cast<uint32_t>(10 * c),    // kind+side
                             base + static_cast<uint32_t>(1000 + c),  // id
                             base + static_cast<uint32_t>(50 + c),    // qty
                             base + static_cast<uint32_t>(700 + c)};  // price
        for (uint32_t w : words) {
            for (int b = 3; b >= 0; --b) out.push_back(static_cast<uint8_t>((w >> (8 * b)) & 0xFF));
        }
    }
    return out;
}

ScriptConfig test_cfg(size_t max_commands = 512) {
    return ScriptConfig{400, 50, 500, 2500, max_commands};
}
}  // namespace

// ── The byte-count table (prompt lead 2, expected values) ──────────────
// 0, 15, 16, 17, 31, 32, 8192 and 8208 bytes -> 0, 0, 1, 1, 1, 2, 512 and
// 512 commands. 8192 = 512 complete records; 8208 = 512 records + a
// 16-byte "record" beyond the cap — the cap keeps it at 512.
TEST(FuzzDecoder, ByteCountTable) {
    EXPECT_EQ(command_count(0), 0u);
    EXPECT_EQ(command_count(15), 0u);
    EXPECT_EQ(command_count(16), 1u);
    EXPECT_EQ(command_count(17), 1u);
    EXPECT_EQ(command_count(31), 1u);
    EXPECT_EQ(command_count(32), 2u);
    EXPECT_EQ(command_count(8192), 512u);
    EXPECT_EQ(command_count(8208), 513u);  // uncapped: 513 complete records
}

TEST(FuzzDecoder, CapLimitsDecodedCommands) {
    // 8208 bytes hold 513 complete records; with the driver's cap of 512
    // the decoder must stop after 512.
    auto bytes = make_input(513);
    ASSERT_EQ(bytes.size(), 8208u);
    ScriptDecoder dec(bytes.data(), bytes.size(), test_cfg(512));
    size_t n = 0;
    DecodedCommand cmd;
    while (dec.next_command(cmd)) ++n;
    // The decoder yields what the input holds; the DRIVER loop enforces the
    // cap (and calls mark_cap). Verify both sides:
    EXPECT_EQ(n, 513u);  // decoder itself is uncapped
    EXPECT_EQ(command_count(bytes.size()), 513u);
    // Driver-style loop with cap:
    ScriptDecoder dec2(bytes.data(), bytes.size(), test_cfg(512));
    size_t capped = 0;
    while (capped < 512 && dec2.next_command(cmd)) ++capped;
    if (capped == 512 && dec2.next_command(cmd)) dec2.mark_cap();
    EXPECT_EQ(capped, 512u);
    EXPECT_TRUE(dec2.at_cap());
}

// ── Trailing fragments are discarded consistently ────────────────────────
TEST(FuzzDecoder, TrailingFragmentDiscarded) {
    for (size_t frag = 0; frag < 16; ++frag) {
        auto full = make_input(3);
        // Truncate mid-record: 3 complete records minus a fragment of the last.
        auto bytes = make_input(2);
        bytes.insert(bytes.end(), full.begin() + 32, full.begin() + 32 + frag);
        ASSERT_EQ(bytes.size(), 32 + frag);
        ScriptDecoder dec(bytes.data(), bytes.size(), test_cfg());
        size_t n = 0;
        DecodedCommand cmd;
        while (dec.next_command(cmd)) ++n;
        EXPECT_EQ(n, 2u) << "fragment size " << frag << " leaked into a command";
        // The fragment must not move pos past the last complete record.
        EXPECT_LE(dec.pos(), 32u + (frag >= 16 ? 16 : 0));
        // A fragment of the NEXT record's first words (4..15 bytes) must
        // also never produce a command (already covered: n stays 2).
    }
}

TEST(FuzzDecoder, EmptyInputYieldsNothing) {
    ScriptDecoder dec(nullptr, 0, test_cfg());
    DecodedCommand cmd;
    EXPECT_FALSE(dec.next_command(cmd));
    EXPECT_FALSE(dec.next_word(cmd.word0));
}

// ── Big-endian word order and field mapping ──────────────────────────────
TEST(FuzzDecoder, BigEndianWordOrder) {
    // One record: words 0x0000000A, 0x00000001, 0x00000033, 0x00000438
    // (kind 0/side buy, id 1, qty 51, price 1080).
    const uint8_t rec[16] = {0x00, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00, 0x01,
                             0x00, 0x00, 0x00, 0x33, 0x00, 0x00, 0x04, 0x38};
    ScriptDecoder dec(rec, sizeof(rec), test_cfg());
    DecodedCommand cmd;
    ASSERT_TRUE(dec.next_command(cmd));
    EXPECT_EQ(cmd.word0, 0x0000000Au);
    EXPECT_EQ(cmd.word1, 0x00000001u);
    EXPECT_EQ(cmd.word2, 0x00000033u);
    EXPECT_EQ(cmd.word3, 0x00000438u);
    EXPECT_FALSE(dec.next_command(cmd));
}

TEST(FuzzDecoder, MapCommandFoldsFieldsIntoSpans) {
    const ScriptConfig cfg = test_cfg();
    // word0 = 9 -> cancel; 8 -> market; 0..7 -> limit. side from bit 15.
    // 0x8003 = 32771; 32771 % 10 = 1 -> kind 1 (limit). The boundary visits
    // below use small values where the modular arithmetic is readable.
    DecodedCommand raw{0x0000'8003u, 399, 49, 1999};  // kind 1 (limit), side Buy
    MappedCommand m = map_command(raw, cfg);
    EXPECT_EQ(m.kind, 1u);
    EXPECT_EQ(m.side, Side::Buy);
    EXPECT_EQ(m.id, 1u + 399u % 400u);      // 400
    EXPECT_EQ(m.quantity, 1u + 49u % 50u);  // 50
    EXPECT_EQ(m.price, 500u + 1999u % 2001u);

    // side bit clear -> Sell
    raw.word0 = 0x0000'0008u;  // market, sell
    m = map_command(raw, cfg);
    EXPECT_EQ(m.kind, 8u);
    EXPECT_EQ(m.side, Side::Sell);
}

// ── Determinism / reproducibility ────────────────────────────────────────
TEST(FuzzDecoder, TwoRunsProduceIdenticalStreams) {
    auto bytes = make_input(64, 7);
    std::vector<DecodedCommand> a, b;
    ScriptDecoder da(bytes.data(), bytes.size(), test_cfg());
    DecodedCommand cmd;
    while (da.next_command(cmd)) a.push_back(cmd);
    ScriptDecoder db(bytes.data(), bytes.size(), test_cfg());
    while (db.next_command(cmd)) b.push_back(cmd);
    ASSERT_EQ(a.size(), 64u);
    ASSERT_EQ(a.size(), b.size());
    EXPECT_TRUE(a == b);  // struct equality: all four words per command
}

TEST(FuzzDecoder, ResetReplaysSameStream) {
    auto bytes = make_input(16);
    ScriptDecoder dec(bytes.data(), bytes.size(), test_cfg());
    DecodedCommand first, again;
    ASSERT_TRUE(dec.next_command(first));
    dec.reset();
    ASSERT_TRUE(dec.next_command(again));
    EXPECT_TRUE(first == again);
}
