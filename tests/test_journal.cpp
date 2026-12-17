// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// test_journal.cpp — Journal unit tests (Debug/Audit only; the class
// compiles out entirely in Release). Covers: power-of-two capacity
// rounding, record field round-trip, ring wrap / retained window
// arithmetic, clear(), dump() rendering and the event-name fallback.
// ============================================================================

#include <gtest/gtest.h>

#include <cstdio>
#include <string>

#include "../src/Journal.h"

#if HFT_DEBUG_TOOLS

using namespace hft;

TEST(JournalCapacity, NonPowerOfTwoRoundsDown) {
    Journal j(100);  // 100 -> bit_floor 64
    EXPECT_EQ(j.capacity(), 64u);
    Journal j0(0);  // degenerate: bumped to 1, stays 1 (mask 0)
    EXPECT_EQ(j0.capacity(), 1u);
    // A power of two passes through unchanged.
    Journal j8(8);
    EXPECT_EQ(j8.capacity(), 8u);
}

TEST(JournalRecord, FieldsRoundTrip) {
    Journal j(16);
    EXPECT_EQ(j.size(), 0u);
    EXPECT_EQ(j.total(), 0u);

    j.record(JournalEvent::OrderRejected, 42, 500, 7, /*side=*/1, /*reason=*/3);
    j.record(JournalEvent::OrderCancelled, 43, 600, 0, /*side=*/0);

    EXPECT_EQ(j.size(), 2u);
    EXPECT_EQ(j.total(), 2u);

    const JournalEntry& a = j.at(0);
    EXPECT_EQ(a.id, 42u);
    EXPECT_EQ(a.price, 500u);
    EXPECT_EQ(a.quantity, 7u);
    EXPECT_EQ(a.event, static_cast<uint8_t>(JournalEvent::OrderRejected));
    EXPECT_EQ(a.reason, 3u);
    EXPECT_EQ(a.side, 1u);
    EXPECT_EQ(a.pad_, 0u);       // padding is explicitly zeroed
    EXPECT_GT(a.timestamp, 0u);  // debug_timestamp() is populated

    const JournalEntry& b = j.at(1);
    EXPECT_EQ(b.id, 43u);
    EXPECT_EQ(b.event, static_cast<uint8_t>(JournalEvent::OrderCancelled));
    EXPECT_EQ(b.reason, 0u);  // default reason
}

TEST(JournalRing, WrapsRetainingNewestWindow) {
    Journal j(8);
    for (uint32_t i = 0; i < 20; ++i) {
        j.record(JournalEvent::OrderSubmitted, i, 0, 0, 0);
    }
    EXPECT_EQ(j.size(), 8u);    // retained window is capped at capacity
    EXPECT_EQ(j.total(), 20u);  // total keeps counting monotonically
    // at(0) is the oldest RETAINED event: ids 12..19.
    EXPECT_EQ(j.at(0).id, 12u);
    EXPECT_EQ(j.at(7).id, 19u);
    // Writes wrap back over the oldest slots (id 20 lands on id 12's slot):
    j.record(JournalEvent::OrderSubmitted, 20, 0, 0, 0);
    EXPECT_EQ(j.size(), 8u);
    EXPECT_EQ(j.total(), 21u);
    EXPECT_EQ(j.at(0).id, 13u);

    j.clear();
    EXPECT_EQ(j.size(), 0u);
    EXPECT_EQ(j.total(), 0u);  // clear resets the monotonic counter too
}

namespace {
std::string dump_to_string(const Journal& j, size_t max_lines) {
    std::FILE* f = std::tmpfile();
    if (f == nullptr) return {};  // tmpfile unavailable: fail visibly below
    j.dump(f, max_lines);
    std::rewind(f);
    std::string text;
    char buf[256];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    std::fclose(f);
    return text;
}
}  // namespace

TEST(JournalDump, RendersEventNamesAndFields) {
    Journal j(8);
    j.record(JournalEvent::OrderSubmitted, 7, 100, 10, 1);
    j.record(JournalEvent::OrderRested, 7, 100, 10, 1);
    j.record(JournalEvent::TradeExecuted, 9, 100, 4, 0);
    const std::string text = dump_to_string(j, 16);
    ASSERT_FALSE(text.empty());
    EXPECT_NE(text.find("SUBMIT"), std::string::npos);
    EXPECT_NE(text.find("REST"), std::string::npos);
    EXPECT_NE(text.find("TRADE"), std::string::npos);
    EXPECT_NE(text.find("id=7"), std::string::npos);
    EXPECT_NE(text.find("px=100"), std::string::npos);
    EXPECT_NE(text.find("qty=10"), std::string::npos);
}

TEST(JournalDump, MaxLinesKeepsNewestOnly) {
    Journal j(8);
    j.record(JournalEvent::OrderSubmitted, 1, 0, 0, 0);
    j.record(JournalEvent::OrderRested, 2, 0, 0, 0);
    const std::string text = dump_to_string(j, 1);      // last line only
    EXPECT_EQ(text.find("SUBMIT"), std::string::npos);  // oldest dropped
    EXPECT_NE(text.find("REST"), std::string::npos);    // newest retained
    EXPECT_NE(text.find("id=2"), std::string::npos);
}

TEST(JournalEventNames, UnknownEventFallsBackToQuestionMark) {
    EXPECT_STREQ(journal_event_name(JournalEvent::Count), "?");
    EXPECT_STREQ(journal_event_name(JournalEvent::OrderSubmitted), "SUBMIT");
}

#else
TEST(JournalRelease, CompilesOutOfRelease) {
    // Release: the entire Journal compiles out (documented zero-cost
    // contract). This pins the compile-time shape.
    static_assert(!HFT_DEBUG_TOOLS);
    SUCCEED();
}
#endif  // HFT_DEBUG_TOOLS
