// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// fuzz_script.h — the deterministic byte-stream decoder shared by the
// libFuzzer driver (tools/fuzz_driver.cpp) and its unit tests
// (tests/test_fuzz_decoder.cpp).
//
// ENCODING (four big-endian uint32 words per command, 16 bytes/command):
//   word0  kind+side   — kind = word0 % 10 (0..7 limit, 8 market, 9 cancel);
//                         side = (word0 & 0x8000) ? Buy : Sell
//   word1  order id    — mapped into [1, ID_SPAN]
//   word2  quantity    — mapped into [1, QTY_SPAN]
//   word3  price       — mapped into [MIN_P, MAX_P]
//
// Only COMPLETE records are decoded: a trailing fragment of 1..15 bytes is
// ignored. A fragment never fabricates a command: the decoder stops once
// fewer than 4 bytes remain, and the short-word synthetic padding the old
// driver used at the end of input is gone. The command count for N bytes is
// therefore floor(N / 16), capped at MAX_COMMANDS.
//
// Corpus note (migration): inputs recorded under the old "each 4-byte chunk
// is one word, five words per command" misreading decoded a different
// command stream; corpora should be regenerated.
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "../src/Order.h"  // Price, Quantity, OrderId, Side (matching-engine value types)

namespace hft::fuzz {

/// Decode parameters: the spans the command fields are folded into. Kept as
/// plain values (not template constants) so tests can vary them.
struct ScriptConfig {
    uint32_t id_span;   // ids fold into [1, id_span]
    uint32_t qty_span;  // quantities fold into [1, qty_span]
    Price min_price;    // prices fold into [min_price, max_price]
    Price max_price;
    size_t max_commands;  // hard cap on decoded commands
};

/// One decoded command. Field values are the RAW words; mapping into the
/// configured spans happens in decode(). `usable` marks words the command
/// actually consumes (cancel ignores side-derived fields).
struct DecodedCommand {
    uint32_t word0;  // kind + side
    uint32_t word1;  // id
    uint32_t word2;  // quantity
    uint32_t word3;  // price

    [[nodiscard]] friend bool operator==(const DecodedCommand& a, const DecodedCommand& b) noexcept {
        return a.word0 == b.word0 && a.word1 == b.word1 && a.word2 == b.word2 && a.word3 == b.word3;
    }
};

/// Number of complete commands in `size` bytes (each command is four
/// 32-bit words = 16 bytes), before any cap is applied. A trailing
/// fragment of fewer than 16 bytes is not a command.
[[nodiscard]] inline size_t command_count(size_t size) noexcept {
    return size / 16;
}

/// Decoder state over the input bytes. Decoding is deterministic and
/// position-stable: two runs over the same bytes produce the same command
/// stream, and byte-unequal inputs diverge at their first differing word.
class ScriptDecoder {
   public:
    ScriptDecoder(const uint8_t* data, size_t size) noexcept : data_(data), size_(size) {}

    /// Read the next big-endian 32-bit word. Returns false when fewer than
    /// 4 bytes remain (end of complete records); `pos` is unchanged then.
    [[nodiscard]] bool next_word(uint32_t& out) noexcept {
        if (pos_ + 4 > size_) return false;
        uint32_t v = 0;
        for (int b = 0; b < 4; ++b) v = (v << 8) | data_[pos_++];
        out = v;
        return true;
    }

        /// Decode the next command. Returns false when a complete record is not
    /// available (trailing fragment or end of input). `pos` is unchanged.
    /// A true return counts the command in `decoded()` exactly once.
    [[nodiscard]] bool next_command(DecodedCommand& out) noexcept {
        const size_t start = pos_;
        if (!next_word(out.word0)) {
            pos_ = start;
            return false;
        }
        // The remaining three words share the record: if any is missing the
        // whole record is a trailing fragment and is discarded.
        if (!next_word(out.word1) || !next_word(out.word2) || !next_word(out.word3)) {
            pos_ = start;
            return false;
        }
        ++decoded_;  // one successful command, counted once
        return true;
    }

    /// Commands decoded so far (incremented exactly once per successful
    /// next_command; the counter used to exist but was never written).
    [[nodiscard]] size_t decoded() const noexcept { return decoded_; }

    /// True once the decoder cannot produce another command: the input is
    /// exhausted (including a trailing fragment too short to be one) or
    /// the command cap was marked. The old definition
    /// (`pos_ + 4 > size_`) reported done()==false forever on a trailing
    /// fragment (pos stops at the last record boundary) and ignored the
    /// cap entirely.
    [[nodiscard]] bool done() const noexcept { return at_cap_ || pos_ + 16 > size_; }

    /// Reset for a fresh pass over the same input (replay support).
    void reset() noexcept {
        pos_ = 0;
        decoded_ = 0;
        at_cap_ = false;
    }

    [[nodiscard]] size_t pos() const noexcept { return pos_; }

    /// Cap state: set when the command cap stops decoding early.
    [[nodiscard]] bool at_cap() const noexcept { return at_cap_; }

    /// Note that the cap was reached (called by the driver loop).
    void mark_cap() noexcept { at_cap_ = true; }

   private:
    const uint8_t* data_;
    size_t size_;
    size_t pos_ = 0;
    size_t decoded_ = 0;
    bool at_cap_ = false;
};

/// Map a raw command onto the engine's value domains. kind: 0..7 limit,
/// 8 market, 9 cancel. Side comes from bit 15 of word0.
struct MappedCommand {
    uint32_t kind;  // 0..7 = limit, 8 = market, 9 = cancel
    Side side;
    OrderId id;
    Quantity quantity;
    Price price;
};

[[nodiscard]] inline MappedCommand map_command(const DecodedCommand& raw, const ScriptConfig& cfg) noexcept {
    MappedCommand m;
    m.kind = raw.word0 % 10;
    m.side = (raw.word0 & 0x8000u) ? Side::Buy : Side::Sell;
    m.id = cfg.id_span ? (1 + raw.word1 % cfg.id_span) : 1;
    m.quantity = cfg.qty_span ? (1 + raw.word2 % cfg.qty_span) : 1;
    const uint32_t span = cfg.max_price >= cfg.min_price ? (cfg.max_price - cfg.min_price + 1) : 1;
    m.price = cfg.min_price + (raw.word3 % span);
    return m;
}

}  // namespace hft::fuzz
