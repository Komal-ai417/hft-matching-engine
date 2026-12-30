// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Karyampudi Komal
//
// ============================================================================
// LobsterFeed.h — LOBSTER sample-data parsing for the hft engine's replay
// and validation tools. KEPT OUTSIDE the production matching headers: the
// engine's public trading API is untouched; this adapter lives in tools/
// and translates feed events into engine commands where the semantics
// agree.
//
// Format reference: https://php.lobsterdata.com/info/DataStructure.php
//   message file   : time, event_type, order_id, size, price, direction
//   orderbook file : ask_price_1, ask_size_1, bid_price_1, bid_size_1, ...
//                    (level-major: ask fields first, then bid fields, per
//                     level — verified against the provider samples)
//
// Event types (LOBSTER):
//   1 new limit order (visible submission)
//   2 partial cancellation (size reduction, keeps priority & id)
//   3 deletion (full removal of the remaining order)
//   4 execution of a visible limit order
//   5 execution of a hidden limit order
//   6 trading halt indicator (direction: 1 halt, -1 quote-only, -2 resume)
//   7 other (e.g. auction matches / crosses in newer files)
//
// Prices are integers in units of 1/10,000 of a dollar; direction -1/1
// gives the side (1 = buy/bid side, -1 = sell/ask side). Times are seconds
// since midnight with nanosecond precision printed in decimal.
// ============================================================================

#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace hft::lobster {

/// One message-file row, parsed with integer arithmetic only.
struct Message {
    uint64_t timestamp_ns = 0;  // seconds*1e9 + fractional part
    int event_type = 0;         // 1..7 (LOBSTER semantics, above)
    uint64_t order_id = 0;      // external feed id (NOT an engine id)
    uint32_t size = 0;
    int64_t price = 0;          // 1/10,000 dollar units; may be -9999999999 ("dummy"/unknown)
    int direction = 0;          // +1 buy side, -1 sell side
};

/// One orderbook-file row: per level, ask price/size then bid price/size.
/// `levels` is exactly `depth` entries when the row is well-formed.
struct BookRow {
    struct Level {
        int64_t ask_price = 0;
        uint64_t ask_size = 0;
        int64_t bid_price = 0;
        uint64_t bid_size = 0;
    };
    std::vector<Level> levels;
};

/// Parse result: false with `error` set on malformed input.
struct ParseResult {
    bool ok = false;
    std::string error;
    size_t line = 0;  // 1-based line number of the failure
};

/// Parse a decimal timestamp ("34200.004241176") into integer nanoseconds
/// WITHOUT floating point: split at '.', parse both halves as integers,
/// scale the fraction by 10^(9 - frac_len). Longer fractions are truncated
/// to nanoseconds; no fraction is fine.
inline bool parse_timestamp_ns(const char* begin, const char* end, uint64_t& out_ns) {
    const char* dot = nullptr;
    for (const char* p = begin; p != end; ++p) {
        if (*p == '.') {
            dot = p;
            break;
        }
    }
    uint64_t secs = 0;
    const char* sec_end = dot ? dot : end;
    if (begin == sec_end) return false;
    for (const char* p = begin; p != sec_end; ++p) {
        if (*p < '0' || *p > '9') return false;
        if (secs > (UINT64_MAX - 9) / 10) return false;
        secs = secs * 10 + static_cast<uint64_t>(*p - '0');
    }
    uint64_t nanos = 0;
    if (dot) {
        const char* frac = dot + 1;
        size_t len = static_cast<size_t>(end - frac);
        if (len == 0) return false;
        size_t take = len > 9 ? 9 : len;
        uint64_t frac_val = 0;
        for (size_t i = 0; i < take; ++i) {
            if (frac[i] < '0' || frac[i] > '9') return false;
            frac_val = frac_val * 10 + static_cast<uint64_t>(frac[i] - '0');
        }
        static constexpr uint64_t kPow10[10] = {1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000,
                                                1000000000};
        nanos = frac_val * kPow10[9 - take];
    }
    out_ns = secs * 1000000000ull + nanos;
    return true;
}

/// Parse a signed integer in [begin, end). Rejects empty / non-numeric.
inline bool parse_int64(const char* begin, const char* end, int64_t& out) {
    if (begin == end) return false;
    bool neg = false;
    if (*begin == '-') {
        neg = true;
        ++begin;
    } else if (*begin == '+') {
        ++begin;
    }
    if (begin == end) return false;
    uint64_t v = 0;
    for (const char* p = begin; p != end; ++p) {
        if (*p < '0' || *p > '9') return false;
        if (v > (UINT64_MAX - 9) / 10) return false;
        v = v * 10 + static_cast<uint64_t>(*p - '0');
        if (v > 9223372036854775807ull) return false;  // int64 overflow
    }
    out = neg ? -static_cast<int64_t>(v) : static_cast<int64_t>(v);
    return true;
}

/// Parse an unsigned integer in [begin, end).
inline bool parse_uint64(const char* begin, const char* end, uint64_t& out) {
    if (begin == end) return false;
    uint64_t v = 0;
    for (const char* p = begin; p != end; ++p) {
        if (*p < '0' || *p > '9') return false;
        if (v > (UINT64_MAX - 9) / 10) return false;
        v = v * 10 + static_cast<uint64_t>(*p - '0');
    }
    out = v;
    return true;
}

/// LOBSTER's "dummy price" marker: -9999999999 means the price field is
/// not meaningful for this event (documented in the provider FAQ).
inline bool is_dummy_price(int64_t price) { return price == -9999999999ll; }

/// Streaming message-file reader: one row per next() call. Keeps the file
/// in memory (samples are small); a mmap variant is a documented future
/// optimization. Malformed rows fail with the 1-based line number.
class MessageReader {
   public:
    MessageReader() = default;
    explicit MessageReader(std::vector<char> data) : data_(std::move(data)) {}

    /// Load a file; false + error on I/O failure.
    static bool load(const std::string& path, MessageReader& out, std::string& error) {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) {
            error = "cannot open " + path;
            return false;
        }
        std::vector<char> buf;
        char chunk[65536];
        size_t n;
        while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) buf.insert(buf.end(), chunk, chunk + n);
        const bool err = std::ferror(f) != 0;
        std::fclose(f);
        if (err) {
            error = "read error on " + path;
            return false;
        }
        out = MessageReader(std::move(buf));
        return true;
    }

    /// Next row; returns false at clean EOF. A malformed row sets `error`
    /// with its 1-based line number and returns false.
    bool next(Message& msg, std::string& error, size_t& line_no) {
        while (pos_ < data_.size()) {
            const size_t line_start = pos_;
            ++line_no_current_;
            while (pos_ < data_.size() && data_[pos_] != '\n') ++pos_;
            const char* ls = data_.data() + line_start;
            const char* le = data_.data() + pos_;
            if (pos_ < data_.size()) ++pos_;         // consume '\n'
            if (le > ls && le[-1] == '\r') --le;     // CRLF tolerated
            if (ls == le) continue;                  // blank line
            line_no = line_no_current_;
            if (!parse_row(ls, le, msg)) {
                error = "malformed message row at line " + std::to_string(line_no_current_);
                return false;
            }
            return true;
        }
        return false;
    }

    /// Total rows read so far.
    size_t rows() const { return rows_; }

    /// The raw bytes (for cheap pre-counts by callers).
    const std::vector<char>& raw() const { return data_; }

   private:
    static bool split6(const char* ls, const char* le, const char* fields[6], const char* field_ends[6]) {
        int nf = 0;
        const char* start = ls;
        for (const char* p = ls;; ++p) {
            if (p == le || *p == ',') {
                if (nf >= 6) return false;
                fields[nf] = start;
                field_ends[nf] = p;
                ++nf;
                start = p + 1;
                if (p == le) break;
            }
        }
        return nf == 6;
    }

    bool parse_row(const char* ls, const char* le, Message& msg) {
        const char* f[6];
        const char* fe[6];
        if (!split6(ls, le, f, fe)) return false;
        uint64_t u = 0;
        int64_t s = 0;
        if (!parse_timestamp_ns(f[0], fe[0], msg.timestamp_ns)) return false;
        if (!parse_int64(f[1], fe[1], s) || s < 1 || s > 7) return false;
        msg.event_type = static_cast<int>(s);
        if (!parse_uint64(f[2], fe[2], u)) return false;
        msg.order_id = u;
        if (!parse_uint64(f[3], fe[3], u)) return false;
        msg.size = static_cast<uint32_t>(u);
        if (!parse_int64(f[4], fe[4], msg.price)) return false;
        if (!parse_int64(f[5], fe[5], s) || (s != 1 && s != -1)) return false;
        msg.direction = static_cast<int>(s);
        ++rows_;
        return true;
    }

    std::vector<char> data_;
    size_t pos_ = 0;
    size_t line_no_current_ = 0;
    size_t rows_ = 0;
};

/// Streaming orderbook-file reader (ask, ask_size, bid, bid_size per
/// level). The depth is fixed per file; rows must be uniform.
class BookReader {
   public:
    BookReader() = default;
    explicit BookReader(std::vector<char> data) : data_(std::move(data)) {}

    static bool load(const std::string& path, BookReader& out, std::string& error) {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) {
            error = "cannot open " + path;
            return false;
        }
        std::vector<char> buf;
        char chunk[65536];
        size_t n;
        while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) buf.insert(buf.end(), chunk, chunk + n);
        const bool err = std::ferror(f) != 0;
        std::fclose(f);
        if (err) {
            error = "read error on " + path;
            return false;
        }
        out = BookReader(std::move(buf));
        return true;
    }

    /// Next row; returns false at clean EOF. Malformed rows (wrong field
    /// count for the depth, bad numerics) fail with the line number.
    bool next(BookRow& row, std::string& error, size_t& line_no) {
        while (pos_ < data_.size()) {
            const size_t line_start = pos_;
            ++line_no_current_;
            while (pos_ < data_.size() && data_[pos_] != '\n') ++pos_;
            const char* ls = data_.data() + line_start;
            const char* le = data_.data() + pos_;
            if (pos_ < data_.size()) ++pos_;
            if (le > ls && le[-1] == '\r') --le;
            if (ls == le) continue;
            line_no = line_no_current_;
            row.levels.clear();
            if (!parse_row(ls, le, row)) {
                error = "malformed orderbook row at line " + std::to_string(line_no_current_);
                return false;
            }
            // Depth lock: the first row fixes it; later rows must match.
            if (depth_ == 0) {
                depth_ = row.levels.size();
            } else if (row.levels.size() != depth_) {
                error = "orderbook row " + std::to_string(line_no_current_) + " has " +
                        std::to_string(row.levels.size()) + " levels; expected " + std::to_string(depth_);
                return false;
            }
            return true;
        }
        return false;
    }

    size_t rows() const { return rows_; }
    size_t depth() const { return depth_; }

   private:
    bool parse_row(const char* ls, const char* le, BookRow& row) {
        // Fields: for each level, ask_price, ask_size, bid_price, bid_size.
        // Split the whole line first.
        std::vector<const char*> f, fe;
        const char* start = ls;
        for (const char* p = ls;; ++p) {
            if (p == le || *p == ',') {
                f.push_back(start);
                fe.push_back(p);
                start = p + 1;
                if (p == le) break;
            }
        }
        if (f.empty() || f.size() % 4 != 0) return false;
        const size_t levels = f.size() / 4;
        row.levels.resize(levels);
        for (size_t l = 0; l < levels; ++l) {
            int64_t ap = 0, bp = 0;
            uint64_t as = 0, bs = 0;
            if (!parse_int64(f[4 * l + 0], fe[4 * l + 0], ap)) return false;
            if (!parse_uint64(f[4 * l + 1], fe[4 * l + 1], as)) return false;
            if (!parse_int64(f[4 * l + 2], fe[4 * l + 2], bp)) return false;
            if (!parse_uint64(f[4 * l + 3], fe[4 * l + 3], bs)) return false;
            row.levels[l] = BookRow::Level{ap, as, bp, bs};
        }
        ++rows_;
        return true;
    }

    std::vector<char> data_;
    size_t pos_ = 0;
    size_t line_no_current_ = 0;
    size_t rows_ = 0;
    size_t depth_ = 0;
};

}  // namespace hft::lobster
