#include "QuantXCore/data/CsvTickParser.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>

namespace QuantXCore::data {

namespace {

constexpr std::size_t kMaxFields = 8;
constexpr std::size_t kMaxInitialReserveRows = 1'000'000ULL;
constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

struct LineParseResult {
    std::optional<MarketTick> tick;
    std::string_view error;
};

template <typename T>
concept CsvNumeric =
    (std::unsigned_integral<T> && !std::same_as<std::remove_cv_t<T>, bool>) ||
    std::floating_point<T>;

// Splits `line` on `delim` into up to kMaxFields non-owning string_view tokens.
// Returns std::nullopt if the line contains more than kMaxFields tokens.
[[nodiscard]] std::optional<std::size_t> split_csv_line(
    std::string_view line,
    std::array<std::string_view, kMaxFields>& out,
    char delim = ',') noexcept {
    std::size_t count = 0;
    std::size_t start = 0;

    while (true) {
        if (count == kMaxFields) {
            return std::nullopt;
        }
        const std::size_t pos = line.find(delim, start);
        if (pos == std::string_view::npos) {
            out[count++] = line.substr(start);
            return count;
        }
        out[count++] = line.substr(start, pos - start);
        start = pos + 1;
    }
}

// Strips at most one trailing line ending ("\r\n", "\n", or "\r").
[[nodiscard]] std::string_view strip_line_ending(std::string_view sv) noexcept {
    if (!sv.empty() && sv.back() == '\n') {
        sv.remove_suffix(1);
    }
    if (!sv.empty() && sv.back() == '\r') {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] bool has_embedded_line_break(std::string_view sv) noexcept {
    return sv.find('\r') != std::string_view::npos ||
           sv.find('\n') != std::string_view::npos;
}

// Trims surrounding horizontal whitespace (' ' and '\t') only.
[[nodiscard]] std::string_view trim_horizontal(std::string_view sv) noexcept {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
        sv.remove_suffix(1);
    }
    return sv;
}

[[nodiscard]] constexpr char ascii_lower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] constexpr bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (ascii_lower(a[i]) != ascii_lower(b[i])) return false;
    }
    return true;
}

[[nodiscard]] bool matches_any(std::string_view token,
                               std::initializer_list<std::string_view> candidates) noexcept {
    for (const std::string_view candidate : candidates) {
        if (ascii_iequals(token, candidate)) return true;
    }
    return false;
}

template <CsvNumeric T>
[[nodiscard]] bool parse_numeric(std::string_view field, T& out) noexcept {
    field = trim_horizontal(field);
    if (field.empty()) return false;
    const char* const begin = field.data();
    const char* const end = begin + field.size();
    if constexpr (std::floating_point<T>) {
        const auto [ptr, ec] = std::from_chars(begin, end, out, std::chars_format::general);
        return ec == std::errc{} && ptr == end && std::isfinite(out);
    } else {
        const auto [ptr, ec] = std::from_chars(begin, end, out, 10);
        return ec == std::errc{} && ptr == end;
    }
}

[[nodiscard]] bool parse_bool(std::string_view field, bool& out) noexcept {
    field = trim_horizontal(field);
    if (field == "1" || field == "true" || field == "True" || field == "TRUE") {
        out = true;
        return true;
    }
    if (field == "0" || field == "false" || field == "False" || field == "FALSE") {
        out = false;
        return true;
    }
    return false;
}

[[nodiscard]] bool is_valid_symbol(std::string_view symbol) noexcept {
    if (symbol.empty()) return false;
    for (const char c : symbol) {
        const auto uc = static_cast<unsigned char>(c);
        // Reject ASCII control characters (0x00-0x1F, 0x7F) and internal spaces (0x20).
        if (uc <= 0x20 || uc == 0x7F) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_header_row(std::string_view line, CsvTickParser::Format format) noexcept {
    std::array<std::string_view, kMaxFields> fields{};
    const auto count_opt = split_csv_line(line, fields);
    if (!count_opt.has_value()) return false;
    const std::size_t n = *count_opt;

    switch (format) {
        case CsvTickParser::Format::STANDARD_QUANTX:
            if (n != 6) return false;
            return matches_any(trim_horizontal(fields[0]), {"timestamp", "time", "ts", "transact_time"}) &&
                   matches_any(trim_horizontal(fields[1]), {"symbol", "sym", "pair"}) &&
                   matches_any(trim_horizontal(fields[2]), {"price", "p"}) &&
                   matches_any(trim_horizontal(fields[3]), {"volume", "vol", "quantity", "qty", "q"}) &&
                   matches_any(trim_horizontal(fields[4]),
                               {"is_buyer_maker", "isbuyermaker", "buyer_maker", "m"}) &&
                   matches_any(trim_horizontal(fields[5]),
                               {"trade_id", "tradeid", "agg_trade_id", "id"});

        case CsvTickParser::Format::BINANCE_AGG_TRADE:
            if (n != 7 && n != 8) return false;
            if (!(matches_any(trim_horizontal(fields[0]), {"agg_trade_id", "trade_id", "tradeid", "id", "a"}) &&
                  matches_any(trim_horizontal(fields[1]), {"price", "p"}) &&
                  matches_any(trim_horizontal(fields[2]), {"quantity", "qty", "volume", "q"}) &&
                  matches_any(trim_horizontal(fields[3]),
                              {"first_trade_id", "first_id", "firsttradeid", "f"}) &&
                  matches_any(trim_horizontal(fields[4]),
                              {"last_trade_id", "last_id", "lasttradeid", "l"}) &&
                  matches_any(trim_horizontal(fields[5]),
                              {"transact_time", "timestamp", "time", "ts", "t"}) &&
                  matches_any(trim_horizontal(fields[6]),
                              {"is_buyer_maker", "isbuyermaker", "buyer_maker", "m"}))) {
                return false;
            }
            if (n == 8) {
                return matches_any(trim_horizontal(fields[7]),
                                   {"is_best_match", "isbestmatch", "best_match"});
            }
            return true;
    }
    return false;
}

[[nodiscard]] LineParseResult parse_line_detailed(std::string_view line,
                                                  CsvTickParser::Format format,
                                                  std::string_view default_symbol) {
    line = strip_line_ending(line);
    if (has_embedded_line_break(line)) {
        return {std::nullopt, "embedded CR/LF in CSV line"};
    }
    line = trim_horizontal(line);
    if (line.empty()) {
        return {std::nullopt, "empty line"};
    }

    std::array<std::string_view, kMaxFields> fields{};
    const auto count_opt = split_csv_line(line, fields);
    if (!count_opt.has_value()) {
        return {std::nullopt, "too many CSV fields"};
    }
    const std::size_t n = *count_opt;

    MarketTick tick;

    switch (format) {
        case CsvTickParser::Format::STANDARD_QUANTX: {
            // timestamp,symbol,price,volume,is_buyer_maker,trade_id
            if (n != 6) {
                return {std::nullopt, "wrong field count for STANDARD_QUANTX (expected 6)"};
            }

            if (!parse_numeric(fields[0], tick.timestamp)) {
                return {std::nullopt, "invalid timestamp"};
            }
            const std::string_view symbol = trim_horizontal(fields[1]);
            if (!is_valid_symbol(symbol)) {
                return {std::nullopt, "invalid or empty symbol"};
            }
            tick.symbol = std::string{symbol};
            if (!parse_numeric(fields[2], tick.price)) {
                return {std::nullopt, "invalid or non-finite price"};
            }
            if (!parse_numeric(fields[3], tick.volume)) {
                return {std::nullopt, "invalid or non-finite volume"};
            }
            if (!parse_bool(fields[4], tick.isBuyerMaker)) {
                return {std::nullopt, "invalid boolean for is_buyer_maker"};
            }
            if (!parse_numeric(fields[5], tick.trade_id)) {
                return {std::nullopt, "invalid trade_id"};
            }
            break;
        }
        case CsvTickParser::Format::BINANCE_AGG_TRADE: {
            // Futures (7 cols): trade_id,price,quantity,first_trade_id,last_trade_id,timestamp,is_buyer_maker
            // Spot    (8 cols): ...,is_best_match
            if (n != 7 && n != 8) {
                return {std::nullopt, "wrong field count for BINANCE_AGG_TRADE (expected 7 or 8)"};
            }

            if (!parse_numeric(fields[0], tick.trade_id)) {
                return {std::nullopt, "invalid trade_id"};
            }
            if (!parse_numeric(fields[1], tick.price)) {
                return {std::nullopt, "invalid or non-finite price"};
            }
            if (!parse_numeric(fields[2], tick.volume)) {
                return {std::nullopt, "invalid or non-finite volume"};
            }
            std::uint64_t first_trade_id = 0;
            std::uint64_t last_trade_id = 0;
            if (!parse_numeric(fields[3], first_trade_id)) {
                return {std::nullopt, "invalid first_trade_id"};
            }
            if (!parse_numeric(fields[4], last_trade_id)) {
                return {std::nullopt, "invalid last_trade_id"};
            }
            if (first_trade_id > last_trade_id) {
                return {std::nullopt, "first_trade_id exceeds last_trade_id"};
            }
            if (!parse_numeric(fields[5], tick.timestamp)) {
                return {std::nullopt, "invalid timestamp"};
            }
            if (!parse_bool(fields[6], tick.isBuyerMaker)) {
                return {std::nullopt, "invalid boolean for is_buyer_maker"};
            }
            if (n == 8) {
                bool is_best_match = false;
                if (!parse_bool(fields[7], is_best_match)) {
                    return {std::nullopt, "invalid boolean for is_best_match"};
                }
            }
            const std::string_view symbol = trim_horizontal(default_symbol);
            if (!is_valid_symbol(symbol)) {
                return {std::nullopt, "invalid or empty default_symbol"};
            }
            tick.symbol = std::string{symbol};
            break;
        }
        default:
            return {std::nullopt, "unsupported CSV format"};
    }

    if (tick.price <= 0.0) {
        return {std::nullopt, "price must be > 0"};
    }
    if (tick.volume < 0.0) {
        return {std::nullopt, "volume must be >= 0"};
    }
    if (tick.volume == 0.0) {
        tick.volume = 0.0;  // Normalize negative zero (-0.0) to positive zero (+0.0).
    }

    return {std::move(tick), {}};
}

}  // namespace

CsvTickParser::CsvTickParser(std::string file_path, Format format, std::string default_symbol)
    : file_path_(std::move(file_path)),
      format_(format),
      default_symbol_(std::move(default_symbol)) {}

std::optional<MarketTick> CsvTickParser::parse_line(std::string_view line,
                                                    Format format,
                                                    std::string_view default_symbol) {
    return parse_line_detailed(line, format, default_symbol).tick;
}

std::vector<MarketTick> CsvTickParser::parse_all() const {
    std::error_code fs_ec;
    const auto file_status = std::filesystem::status(file_path_, fs_ec);
    if (!fs_ec && std::filesystem::is_directory(file_status)) {
        throw std::runtime_error("CsvTickParser: path is a directory: " + file_path_);
    }

    std::ifstream file(file_path_, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        throw std::runtime_error("CsvTickParser: failed to open file: " + file_path_);
    }

    // Estimate row count from regular-file size with an upper cap to avoid
    // excessive pre-allocation on sparse or pathological files; std::vector
    // still grows dynamically for files exceeding the initial cap.
    std::vector<MarketTick> ticks;
    if (!fs_ec && std::filesystem::is_regular_file(file_status)) {
        const std::uintmax_t file_size = std::filesystem::file_size(file_path_, fs_ec);
        if (!fs_ec && file_size > 0) {
            const std::uintmax_t estimated_rows = file_size / 32ULL + 16ULL;
            const std::size_t reserve_rows = static_cast<std::size_t>(
                std::min<std::uintmax_t>(estimated_rows, kMaxInitialReserveRows));
            ticks.reserve(reserve_rows);
        }
    }

    std::string line;
    line.reserve(256);
    std::size_t line_number = 0;
    bool seen_non_empty_line = false;

    while (std::getline(file, line)) {
        ++line_number;
        std::string_view line_view = line;
        if (line_number == 1 && line_view.starts_with(kUtf8Bom)) {
            line_view.remove_prefix(kUtf8Bom.size());
        }
        line_view = strip_line_ending(line_view);
        if (has_embedded_line_break(line_view)) {
            throw std::runtime_error(
                "CsvTickParser: failed to parse " + file_path_ +
                " at line " + std::to_string(line_number) +
                ": embedded CR/LF in CSV line");
        }
        line_view = trim_horizontal(line_view);
        if (line_view.empty()) {
            continue;
        }
        if (!seen_non_empty_line) {
            seen_non_empty_line = true;
            if (is_header_row(line_view, format_)) {
                continue;
            }
        }

        auto parsed = parse_line_detailed(line_view, format_, default_symbol_);
        if (!parsed.tick.has_value()) {
            throw std::runtime_error(
                "CsvTickParser: failed to parse " + file_path_ +
                " at line " + std::to_string(line_number) +
                ": " + std::string(parsed.error));
        }
        ticks.push_back(std::move(*parsed.tick));
    }

    if (file.bad()) {
        throw std::runtime_error("CsvTickParser: I/O read error while reading file: " + file_path_);
    }

    return ticks;
}

}  // namespace QuantXCore::data
