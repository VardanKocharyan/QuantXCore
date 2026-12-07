#pragma once
// ============================================================================
// QuantXCore::data::CsvTickParser
// ----------------------------------------------------------------------------
// High-performance, zero-copy CSV tick parser.
//
// Design notes:
//   * `parse_line` never allocates for numeric fields (std::from_chars) and
//     only allocates once per tick for the `symbol` std::string member of
//     MarketTick itself (unavoidable, since MarketTick owns its symbol).
//   * Line splitting is done via std::string_view::find, no intermediate
//     std::vector<std::string> / std::stringstream / std::regex.
//   * `parse_all()` pre-reserves the output vector based on an estimate of
//     average bytes-per-line so the hot loop does not repeatedly reallocate.
// ============================================================================

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "QuantXCore/data/MarketTick.hpp"

namespace QuantXCore::data {

class CsvTickParser {
public:
    enum class Format {
        STANDARD_QUANTX,   // timestamp,symbol,price,volume,is_buyer_maker,trade_id
        BINANCE_AGG_TRADE  // trade_id,price,quantity,first_trade_id,last_trade_id,timestamp,is_buyer_maker[,is_best_match]
    };

    CsvTickParser(std::string file_path,
                  Format format,
                  std::string default_symbol = "BTCUSDT");

    // Parses a single CSV line in the given format into a MarketTick.
    // Zero-copy: string_view fields are parsed in place via std::from_chars.
    // Enforces exact field counts (6 for STANDARD_QUANTX; 7 for Futures or 8
    // with boolean is_best_match for Spot BINANCE_AGG_TRADE), finite positive
    // price, finite non-negative volume (-0.0 normalized to +0.0), valid
    // unsigned integer IDs/timestamps (with first_trade_id <= last_trade_id),
    // strict boolean tokens, and non-empty trimmed symbols.
    // Returns std::nullopt on malformed input, blank lines, or header rows.
    [[nodiscard]] static std::optional<MarketTick> parse_line(
        std::string_view line,
        Format format,
        std::string_view default_symbol = "BTCUSDT");

    // Reads the configured file end-to-end and parses every data row.
    // Pre-allocates capacity based on file size to avoid reallocation
    // churn on the hot path. Blank lines and a recognized leading CSV header
    // row are skipped. Malformed data rows throw std::runtime_error with the
    // file path, 1-based line number, and failure reason.
    [[nodiscard]] std::vector<MarketTick> parse_all() const;

    [[nodiscard]] const std::string& file_path() const noexcept { return file_path_; }
    [[nodiscard]] Format format() const noexcept { return format_; }

private:
    std::string file_path_;
    Format      format_;
    std::string default_symbol_;
};

}  // namespace QuantXCore::data
