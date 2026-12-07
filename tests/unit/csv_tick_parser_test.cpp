#include "QuantXCore/data/CsvTickParser.hpp"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace QuantXCore::data {
namespace {

using Format = CsvTickParser::Format;

class ScopedTempCsvFile {
public:
    explicit ScopedTempCsvFile(std::string_view contents, std::string_view tag = "csv_test") {
        static const auto process_salt = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        static std::atomic<std::uint64_t> counter{0};
        const auto id = counter.fetch_add(1, std::memory_order_relaxed);
        const auto dir = std::filesystem::temp_directory_path();
        path_ = dir / ("quantxcore_" + std::string(tag) + "_" +
                       std::to_string(process_salt) + "_" + std::to_string(id) + ".csv");

        std::ofstream out(path_, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            throw std::runtime_error("Failed to create temp CSV file: " + path_.string());
        }
        out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        out.flush();
        if (!out.good()) {
            throw std::runtime_error("Failed to write temp CSV file: " + path_.string());
        }
    }

    ~ScopedTempCsvFile() {
        std::error_code ec;
        std::filesystem::remove(path_, ec);
    }

    ScopedTempCsvFile(const ScopedTempCsvFile&) = delete;
    ScopedTempCsvFile& operator=(const ScopedTempCsvFile&) = delete;

    [[nodiscard]] std::string path() const { return path_.string(); }

private:
    std::filesystem::path path_;
};

void expect_valid_tick_invariants(const MarketTick& tick) {
    EXPECT_TRUE(std::isfinite(tick.price));
    EXPECT_GT(tick.price, 0.0);
    EXPECT_TRUE(std::isfinite(tick.volume));
    EXPECT_GE(tick.volume, 0.0);
    EXPECT_FALSE(std::signbit(tick.volume));
    EXPECT_FALSE(tick.symbol.empty());
    for (const char c : tick.symbol) {
        const auto uc = static_cast<unsigned char>(c);
        EXPECT_GT(uc, 0x20U) << "symbol='" << tick.symbol << "'";
        EXPECT_NE(uc, 0x7FU) << "symbol='" << tick.symbol << "'";
    }
}

std::string format_double_precise(double value) {
    std::ostringstream oss;
    oss << std::setprecision(17) << value;
    return oss.str();
}

void expect_parse_all_throws_at(const std::string& file_path,
                                Format format,
                                std::size_t expected_line,
                                std::string_view expected_reason_substr,
                                std::string default_symbol = "BTCUSDT") {
    const CsvTickParser parser(file_path, format, std::move(default_symbol));
    try {
        (void)parser.parse_all();
        FAIL() << "Expected std::runtime_error for " << file_path << " at line " << expected_line;
    } catch (const std::runtime_error& ex) {
        const std::string msg = ex.what();
        EXPECT_NE(msg.find(file_path), std::string::npos) << "msg=" << msg;
        EXPECT_NE(msg.find("line " + std::to_string(expected_line)), std::string::npos)
            << "msg=" << msg;
        if (!expected_reason_substr.empty()) {
            EXPECT_NE(msg.find(expected_reason_substr), std::string::npos) << "msg=" << msg;
        }
    }
}

// ============================================================================
// Valid Parsing Tests (STANDARD_QUANTX & BINANCE_AGG_TRADE)
// ============================================================================

TEST(CsvTickParserTest, ParsesValidStandardQuantxRowsAndAllBooleanSpellings) {
    constexpr std::array<std::pair<std::string_view, bool>, 8> kBoolCases{{
        {"1", true},
        {"true", true},
        {"True", true},
        {"TRUE", true},
        {"0", false},
        {"false", false},
        {"False", false},
        {"FALSE", false},
    }};

    for (const auto& [token, expected] : kBoolCases) {
        const std::string line =
            " 1700000000123 , BTCUSDT , 43210.50 , 0.125 , " + std::string(token) + " , 987654321 \r\n";
        const auto parsed = CsvTickParser::parse_line(line, Format::STANDARD_QUANTX);
        ASSERT_TRUE(parsed.has_value()) << "bool token=" << token;
        EXPECT_EQ(parsed->timestamp, 1700000000123ULL);
        EXPECT_EQ(parsed->symbol, "BTCUSDT");
        EXPECT_DOUBLE_EQ(parsed->price, 43210.50);
        EXPECT_DOUBLE_EQ(parsed->volume, 0.125);
        EXPECT_EQ(parsed->isBuyerMaker, expected);
        EXPECT_EQ(parsed->trade_id, 987654321ULL);
        expect_valid_tick_invariants(*parsed);
    }
}

TEST(CsvTickParserTest, PreservesValidScientificNotationZeroVolumeAndBoundaryUInt64) {
    const std::string line =
        "0,ETHUSDT,5e4,0.0,false,18446744073709551615";
    const auto parsed = CsvTickParser::parse_line(line, Format::STANDARD_QUANTX);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->timestamp, 0ULL);
    EXPECT_EQ(parsed->symbol, "ETHUSDT");
    EXPECT_DOUBLE_EQ(parsed->price, 50000.0);
    EXPECT_DOUBLE_EQ(parsed->volume, 0.0);
    EXPECT_FALSE(std::signbit(parsed->volume));
    EXPECT_FALSE(parsed->isBuyerMaker);
    EXPECT_EQ(parsed->trade_id, std::numeric_limits<std::uint64_t>::max());
}

TEST(CsvTickParserTest, ParsesValidBinanceFutures7ColumnRows) {
    const auto equal_ids = CsvTickParser::parse_line(
        "1001,62500.25,1.5e-2,500,500,1700000000000,false",
        Format::BINANCE_AGG_TRADE,
        "  BTCUSDT  ");
    ASSERT_TRUE(equal_ids.has_value());
    EXPECT_EQ(equal_ids->trade_id, 1001ULL);
    EXPECT_DOUBLE_EQ(equal_ids->price, 62500.25);
    EXPECT_DOUBLE_EQ(equal_ids->volume, 0.015);
    EXPECT_EQ(equal_ids->timestamp, 1700000000000ULL);
    EXPECT_FALSE(equal_ids->isBuyerMaker);
    EXPECT_EQ(equal_ids->symbol, "BTCUSDT");

    const auto range_ids = CsvTickParser::parse_line(
        "1002,62501.00,0.0,501,509,1700000000500,True\r\n",
        Format::BINANCE_AGG_TRADE,
        "ETHUSDT");
    ASSERT_TRUE(range_ids.has_value());
    EXPECT_EQ(range_ids->trade_id, 1002ULL);
    EXPECT_DOUBLE_EQ(range_ids->price, 62501.00);
    EXPECT_DOUBLE_EQ(range_ids->volume, 0.0);
    EXPECT_EQ(range_ids->timestamp, 1700000000500ULL);
    EXPECT_TRUE(range_ids->isBuyerMaker);
    EXPECT_EQ(range_ids->symbol, "ETHUSDT");
}

TEST(CsvTickParserTest, ParsesValidBinanceSpot8ColumnRowsWithBestMatch) {
    constexpr std::array<std::string_view, 8> kValidBestMatch{
        "1", "true", "True", "TRUE", "0", "false", "False", "FALSE"};

    for (const auto token : kValidBestMatch) {
        const std::string line =
            "2001,64000.5,0.75,10,15,1700000001000,True," + std::string(token);
        const auto parsed =
            CsvTickParser::parse_line(line, Format::BINANCE_AGG_TRADE, "BTCUSDT");
        ASSERT_TRUE(parsed.has_value()) << "is_best_match=" << token;
        EXPECT_EQ(parsed->trade_id, 2001ULL);
        EXPECT_DOUBLE_EQ(parsed->price, 64000.5);
        EXPECT_DOUBLE_EQ(parsed->volume, 0.75);
        EXPECT_EQ(parsed->timestamp, 1700000001000ULL);
        EXPECT_TRUE(parsed->isBuyerMaker);
        EXPECT_EQ(parsed->symbol, "BTCUSDT");
    }
}

// ============================================================================
// Negative-Zero Normalization & Numeric / Non-Finite Validation
// ============================================================================

TEST(CsvTickParserTest, NormalizesNegativeZeroVolumeToPositiveZero) {
    constexpr std::array<std::string_view, 4> kNegZeroTokens{"-0", "-0.0", "-0.000", "-0e0"};

    for (const auto token : kNegZeroTokens) {
        const std::string std_line =
            "1700000000000,BTCUSDT,50000.0," + std::string(token) + ",true,1";
        const auto std_parsed = CsvTickParser::parse_line(std_line, Format::STANDARD_QUANTX);
        ASSERT_TRUE(std_parsed.has_value()) << "token=" << token;
        EXPECT_DOUBLE_EQ(std_parsed->volume, 0.0);
        EXPECT_FALSE(std::signbit(std_parsed->volume)) << "token=" << token;

        const std::string bin_line =
            "1,50000.0," + std::string(token) + ",10,12,1700000000000,false";
        const auto bin_parsed =
            CsvTickParser::parse_line(bin_line, Format::BINANCE_AGG_TRADE, "BTCUSDT");
        ASSERT_TRUE(bin_parsed.has_value()) << "token=" << token;
        EXPECT_DOUBLE_EQ(bin_parsed->volume, 0.0);
        EXPECT_FALSE(std::signbit(bin_parsed->volume)) << "token=" << token;
    }
}

TEST(CsvTickParserTest, RejectsNonFiniteAndMalformedNumericValues) {
    constexpr std::array<std::string_view, 18> kBadDoubles{
        "nan", "NaN", "NAN", "-nan", "nan(123)",
        "inf", "Inf", "INF", "infinity", "Infinity", "-inf", "-infinity",
        "1e309", "+50000.0", "0x1p10", "50000.0abc", "abc", ""};

    for (const auto bad : kBadDoubles) {
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1700000000000,BTCUSDT," + std::string(bad) + ",1.0,true,1",
            Format::STANDARD_QUANTX).has_value())
            << "std price=" << bad;
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1700000000000,BTCUSDT,50000.0," + std::string(bad) + ",true,1",
            Format::STANDARD_QUANTX).has_value())
            << "std volume=" << bad;
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1," + std::string(bad) + ",1.0,10,12,1700000000000,true",
            Format::BINANCE_AGG_TRADE).has_value())
            << "bin price=" << bad;
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1,50000.0," + std::string(bad) + ",10,12,1700000000000,true",
            Format::BINANCE_AGG_TRADE).has_value())
            << "bin volume=" << bad;
    }

    // Domain bounds: price <= 0.0 (including -0.0), volume < 0.0.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,0.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,-0.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,-1.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,-0.0001,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,-1e-12,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());

    // Unsigned integer overflow, sign, and garbage.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "-1,BTCUSDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "18446744073709551616,BTCUSDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,12abc", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "+1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());
}

// ============================================================================
// Strict Boolean, Exact Field Count, Trade ID Range, and Symbol Validation
// ============================================================================

TEST(CsvTickParserTest, RejectsInvalidOrEmptyBooleans) {
    constexpr std::array<std::string_view, 12> kBadBools{
        "", "   ", "2", "-1", "yes", "no", "t", "f", "TRUEE", "maybe", "NaN", "false1"};

    for (const auto bad : kBadBools) {
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1700000000000,BTCUSDT,50000.0,1.0," + std::string(bad) + ",1",
            Format::STANDARD_QUANTX).has_value())
            << "std bool=" << bad;
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1,50000.0,1.0,10,12,1700000000000," + std::string(bad),
            Format::BINANCE_AGG_TRADE).has_value())
            << "bin is_buyer_maker=" << bad;
        EXPECT_FALSE(CsvTickParser::parse_line(
            "1,50000.0,1.0,10,12,1700000000000,true," + std::string(bad),
            Format::BINANCE_AGG_TRADE).has_value())
            << "bin is_best_match=" << bad;
    }
}

TEST(CsvTickParserTest, EnforcesExactFieldCountsAndRejectsOverflowingColumns) {
    // Blank / header lines.
    EXPECT_FALSE(CsvTickParser::parse_line("", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line("   \t \r\n", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "timestamp,symbol,price,volume,is_buyer_maker,trade_id",
        Format::STANDARD_QUANTX).has_value());

    // STANDARD_QUANTX requires strictly 6 fields.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1,", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1,extra", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1,a,b,c,d", Format::STANDARD_QUANTX).has_value());

    // BINANCE_AGG_TRADE requires strictly 7 (Futures) or 8 (Spot) fields.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true,", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true,true,", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true,true,extra", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true,true,a,b,c", Format::BINANCE_AGG_TRADE).has_value());
}

TEST(CsvTickParserTest, ValidatesBinanceTradeIdRange) {
    // Missing first/last trade IDs.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,,,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());
    // Non-numeric.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,abc,12,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,xyz,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());
    // Negative / overflow.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,-1,12,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,18446744073709551616,1700000000000,true",
        Format::BINANCE_AGG_TRADE).has_value());
    // Inverted range: first_trade_id > last_trade_id.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,20,10,1700000000000,true", Format::BINANCE_AGG_TRADE).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,18446744073709551615,18446744073709551614,1700000000000,true",
        Format::BINANCE_AGG_TRADE).has_value());
}

TEST(CsvTickParserTest, ValidatesSymbolDefaultSymbolAndFormatEnum) {
    // Empty / whitespace / embedded-NUL / control-char / internal-whitespace symbols.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,   \t ,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTC USDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTC\tUSDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTC\x07USDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTC\vUSDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTC\x7FUSDT,50000.0,1.0,true,1", Format::STANDARD_QUANTX).has_value());
    std::string nul_sym_line = "1700000000000,BTC";
    nul_sym_line.push_back('\0');
    nul_sym_line += "USDT,50000.0,1.0,true,1";
    EXPECT_FALSE(CsvTickParser::parse_line(nul_sym_line, Format::STANDARD_QUANTX).has_value());

    // Empty / whitespace / embedded-NUL / CR/LF / control-char / internal-whitespace default_symbol.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "  \t ").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "BTCUSDT\r\n").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "BTCUSDT\n").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "BTC USDT").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "BTC\tUSDT").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "BTC\x07USDT").has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true", Format::BINANCE_AGG_TRADE, "BTC\x7FUSDT").has_value());
    std::string nul_default_sym = "BTC";
    nul_default_sym.push_back('\0');
    nul_default_sym += "USDT";
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1,50000.0,1.0,10,12,1700000000000,true",
        Format::BINANCE_AGG_TRADE,
        nul_default_sym).has_value());

    // Invalid Format enum value.
    const auto invalid_format = static_cast<Format>(99);
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1", invalid_format).has_value());
}

TEST(CsvTickParserTest, RejectsEmbeddedCrLfInFieldsAndLines) {
    // Embedded CR/LF before commas must NOT be stripped by field trimming.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000\r,BTCUSDT\n,50000.0\r,1.0\n,true\r,1",
        Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT\r,50000.0,1.0,true,1",
        Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1\r,50000.0,1.0,10,12,1700000000000,true",
        Format::BINANCE_AGG_TRADE).has_value());

    // Duplicate line endings, leading newline, or trailing spaces after CRLF.
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1\r\r\n",
        Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1\n\n",
        Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "\n1700000000000,BTCUSDT,50000.0,1.0,true,1",
        Format::STANDARD_QUANTX).has_value());
    EXPECT_FALSE(CsvTickParser::parse_line(
        "1700000000000,BTCUSDT,50000.0,1.0,true,1\r\n  ",
        Format::STANDARD_QUANTX).has_value());
}

// ============================================================================
// File-Level parse_all() Tests
// ============================================================================

TEST(CsvTickParserTest, ParseAllSkipsHeaderAndBlankLinesForStandardQuantx) {
    const ScopedTempCsvFile file(
        "\n"
        "timestamp,symbol,price,volume,is_buyer_maker,trade_id\r\n"
        "   \t  \r\n"
        "1700000000000,BTCUSDT,50000.5,0.25,true,101\r\n"
        "\n"
        "1700000001000,BTCUSDT,50010.0,-0.0,0,102\n"
        "\n",
        "std_valid");

    const CsvTickParser parser(file.path(), Format::STANDARD_QUANTX);
    const auto ticks = parser.parse_all();
    ASSERT_EQ(ticks.size(), 2U);

    EXPECT_EQ(ticks[0].timestamp, 1700000000000ULL);
    EXPECT_EQ(ticks[0].symbol, "BTCUSDT");
    EXPECT_DOUBLE_EQ(ticks[0].price, 50000.5);
    EXPECT_DOUBLE_EQ(ticks[0].volume, 0.25);
    EXPECT_TRUE(ticks[0].isBuyerMaker);
    EXPECT_EQ(ticks[0].trade_id, 101ULL);

    EXPECT_EQ(ticks[1].timestamp, 1700000001000ULL);
    EXPECT_DOUBLE_EQ(ticks[1].price, 50010.0);
    EXPECT_DOUBLE_EQ(ticks[1].volume, 0.0);
    EXPECT_FALSE(std::signbit(ticks[1].volume));
    EXPECT_FALSE(ticks[1].isBuyerMaker);
    EXPECT_EQ(ticks[1].trade_id, 102ULL);
}

TEST(CsvTickParserTest, ParseAllSupportsBinanceFuturesAndSpotHeadersWithUtf8Bom) {
    // 7-column Futures header
    const ScopedTempCsvFile futures_file(
        "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker\n"
        "500,60000.0,0.5,10,12,1700000000000,false\n",
        "bin_futures");
    const auto futures_ticks =
        CsvTickParser(futures_file.path(), Format::BINANCE_AGG_TRADE, " BTCUSDT ").parse_all();
    ASSERT_EQ(futures_ticks.size(), 1U);
    EXPECT_EQ(futures_ticks[0].symbol, "BTCUSDT");
    EXPECT_EQ(futures_ticks[0].trade_id, 500ULL);
    EXPECT_FALSE(futures_ticks[0].isBuyerMaker);

    // 8-column Spot header with UTF-8 BOM + mixed 7/8-column valid rows
    const ScopedTempCsvFile spot_file(
        "\xEF\xBB\xBF"
        "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker,is_best_match\r\n"
        "501,60001.5,1.25,13,15,1700000001000,True,True\r\n"
        "\r\n"
        "502,60002.0,0.75,16,16,1700000002000,False\r\n",
        "bin_spot");
    const auto spot_ticks =
        CsvTickParser(spot_file.path(), Format::BINANCE_AGG_TRADE, "BTCUSDT").parse_all();
    ASSERT_EQ(spot_ticks.size(), 2U);
    EXPECT_EQ(spot_ticks[0].trade_id, 501ULL);
    EXPECT_TRUE(spot_ticks[0].isBuyerMaker);
    EXPECT_EQ(spot_ticks[1].trade_id, 502ULL);
    EXPECT_FALSE(spot_ticks[1].isBuyerMaker);
}

TEST(CsvTickParserTest, ParseAllHandlesHeaderlessUtf8BomHeaderOnlyAndEmptyFiles) {
    const ScopedTempCsvFile bom_headerless(
        "\xEF\xBB\xBF" "1700000000000,BTCUSDT,45000.0,1.0,true,1\n",
        "bom_headerless");
    const auto bom_ticks =
        CsvTickParser(bom_headerless.path(), Format::STANDARD_QUANTX).parse_all();
    ASSERT_EQ(bom_ticks.size(), 1U);
    EXPECT_EQ(bom_ticks[0].timestamp, 1700000000000ULL);

    const ScopedTempCsvFile header_only(
        "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n\n",
        "header_only");
    EXPECT_TRUE(CsvTickParser(header_only.path(), Format::STANDARD_QUANTX).parse_all().empty());

    const ScopedTempCsvFile empty_file("", "empty");
    EXPECT_TRUE(CsvTickParser(empty_file.path(), Format::STANDARD_QUANTX).parse_all().empty());
}

TEST(CsvTickParserTest, ParseAllThrowsOnMissingFileOrDirectory) {
    const std::string missing_path =
        (std::filesystem::temp_directory_path() / "quantxcore_definitely_missing_md02.csv").string();
    const CsvTickParser parser(missing_path, Format::STANDARD_QUANTX);
    try {
        (void)parser.parse_all();
        FAIL() << "Expected std::runtime_error for missing file";
    } catch (const std::runtime_error& ex) {
        EXPECT_NE(std::string(ex.what()).find(missing_path), std::string::npos);
    }

    const std::string dir_path = std::filesystem::temp_directory_path().string();
    const CsvTickParser dir_parser(dir_path, Format::STANDARD_QUANTX);
    try {
        (void)dir_parser.parse_all();
        FAIL() << "Expected std::runtime_error for directory path";
    } catch (const std::runtime_error& ex) {
        const std::string msg = ex.what();
        EXPECT_NE(msg.find(dir_path), std::string::npos) << "msg=" << msg;
        EXPECT_NE(msg.find("directory"), std::string::npos) << "msg=" << msg;
    }
}

TEST(CsvTickParserTest, ParseAllFailsExplicitlyWithFileLineAndReasonOnMalformedRows) {
    // Malformed data on line 1 (must NOT be misclassified as a header)
    {
        const ScopedTempCsvFile f("1700000000000,BTCUSDT,NaN,1.0,true,1\n", "bad_line1_nan");
        expect_parse_all_throws_at(f.path(), Format::STANDARD_QUANTX, 1, "price");
    }
    {
        const ScopedTempCsvFile f("bad_ts,BTCUSDT,50000.0,1.0,true,1\n", "bad_line1_ts");
        expect_parse_all_throws_at(f.path(), Format::STANDARD_QUANTX, 1, "timestamp");
    }
    // Malformed data after header + blank line -> exact 1-based line number (line 4)
    {
        const ScopedTempCsvFile f(
            "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n"
            "\n"
            "1700000000000,BTCUSDT,50000.0,1.0,true,1\n"
            "1700000001000,BTCUSDT,50001.0,1.0,maybe,2\n",
            "bad_line4_bool");
        expect_parse_all_throws_at(f.path(), Format::STANDARD_QUANTX, 4, "is_buyer_maker");
    }
    // Extra column on line 3
    {
        const ScopedTempCsvFile f(
            "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n"
            "1700000000000,BTCUSDT,50000.0,1.0,true,1\n"
            "1700000001000,BTCUSDT,50001.0,1.0,true,2,extra\n",
            "bad_line3_extra");
        expect_parse_all_throws_at(f.path(), Format::STANDARD_QUANTX, 3, "field count");
    }
    // Duplicate header mid-file on line 3
    {
        const ScopedTempCsvFile f(
            "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n"
            "1700000000000,BTCUSDT,50000.0,1.0,true,1\n"
            "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n",
            "dup_header");
        expect_parse_all_throws_at(f.path(), Format::STANDARD_QUANTX, 3, "timestamp");
    }
    // Wrong-format header on line 1 (Spot Binance header passed to STANDARD_QUANTX)
    {
        const ScopedTempCsvFile f(
            "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker,is_best_match\n"
            "1,50000.0,1.0,10,12,1700000000000,true,true\n",
            "wrong_fmt_hdr");
        expect_parse_all_throws_at(f.path(), Format::STANDARD_QUANTX, 1, "field count");
    }
    // Binance inverted trade IDs on line 3
    {
        const ScopedTempCsvFile f(
            "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker\n"
            "1,50000.0,1.0,10,12,1700000000000,true\n"
            "2,50001.0,1.0,25,20,1700000001000,false\n",
            "bin_inverted_ids");
        expect_parse_all_throws_at(
            f.path(), Format::BINANCE_AGG_TRADE, 3, "first_trade_id exceeds last_trade_id");
    }
    // Binance Spot invalid is_best_match on line 2
    {
        const ScopedTempCsvFile f(
            "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker,is_best_match\n"
            "1,50000.0,1.0,10,12,1700000000000,true,invalid_flag\n",
            "bin_bad_best_match");
        expect_parse_all_throws_at(f.path(), Format::BINANCE_AGG_TRADE, 2, "is_best_match");
    }
    // Empty default_symbol for BINANCE_AGG_TRADE on line 2
    {
        const ScopedTempCsvFile f(
            "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker\n"
            "1,50000.0,1.0,10,12,1700000000000,true\n",
            "bin_empty_default_sym");
        expect_parse_all_throws_at(
            f.path(), Format::BINANCE_AGG_TRADE, 2, "default_symbol", "   ");
    }
    // Embedded CR inside a data row on line 2
    {
        const ScopedTempCsvFile f(
            "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n"
            "1700000000000\r,BTCUSDT,50000.0,1.0,true,1\n",
            "embedded_cr_line2");
        expect_parse_all_throws_at(
            f.path(), Format::STANDARD_QUANTX, 2, "embedded CR/LF");
    }
}

// ============================================================================
// Property-Based Tests (Deterministic Seeded Generators, No External Deps)
// ============================================================================

TEST(CsvTickParserPropertyTest, RoundtripValidGeneratedStandardQuantxRows) {
    std::mt19937_64 rng(0x51A7C0DE20260001ULL);
    constexpr std::array<std::string_view, 4> kTrueTokens{"1", "true", "True", "TRUE"};
    constexpr std::array<std::string_view, 4> kFalseTokens{"0", "false", "False", "FALSE"};
    constexpr std::array<std::string_view, 4> kSymbols{"BTCUSDT", "ETHUSDT", "SOLUSDT", "BTC-USD"};

    std::uniform_int_distribution<std::uint64_t> u64_dist(0, std::numeric_limits<std::uint64_t>::max());
    std::uniform_real_distribution<double> exp_dist(-4.0, 6.0);
    std::uniform_int_distribution<int> zero_vol_dist(0, 7);
    std::uniform_int_distribution<int> bool_dist(0, 1);
    std::uniform_int_distribution<std::size_t> tok_dist(0, 3);
    constexpr std::array<std::string_view, 4> kPads{"", " ", "\t", " \t"};

    for (int i = 0; i < 250; ++i) {
        const std::uint64_t ts = (i == 0) ? 0ULL : u64_dist(rng);
        const std::uint64_t id = (i == 1) ? std::numeric_limits<std::uint64_t>::max() : u64_dist(rng);
        const std::string_view sym = kSymbols[tok_dist(rng)];
        const double price = std::pow(10.0, exp_dist(rng));
        const bool use_neg_zero = (i % 11 == 0);
        const double volume = (use_neg_zero || zero_vol_dist(rng) == 0) ? 0.0 : std::pow(10.0, exp_dist(rng));
        const bool is_maker = bool_dist(rng) == 1;
        const std::string_view bool_tok =
            is_maker ? kTrueTokens[tok_dist(rng)] : kFalseTokens[tok_dist(rng)];
        const std::string pad(kPads[tok_dist(rng)]);
        const std::string_view eol = (i % 2 == 0) ? "\r\n" : "";

        const std::string vol_str = use_neg_zero ? "-0.0" : format_double_precise(volume);
        const std::string line =
            pad + std::to_string(ts) + pad + "," +
            pad + std::string(sym) + pad + "," +
            pad + format_double_precise(price) + pad + "," +
            pad + vol_str + pad + "," +
            pad + std::string(bool_tok) + pad + "," +
            pad + std::to_string(id) + pad + std::string(eol);

        const auto parsed = CsvTickParser::parse_line(line, Format::STANDARD_QUANTX);
        ASSERT_TRUE(parsed.has_value()) << "iter=" << i << " line=" << line;
        EXPECT_EQ(parsed->timestamp, ts);
        EXPECT_EQ(parsed->symbol, sym);
        EXPECT_DOUBLE_EQ(parsed->price, price);
        EXPECT_DOUBLE_EQ(parsed->volume, volume);
        EXPECT_EQ(parsed->isBuyerMaker, is_maker);
        EXPECT_EQ(parsed->trade_id, id);
        expect_valid_tick_invariants(*parsed);

        // Verify idempotence after normalization (including -0.0 -> +0.0).
        const std::string canonical =
            std::to_string(parsed->timestamp) + "," +
            parsed->symbol + "," +
            format_double_precise(parsed->price) + "," +
            format_double_precise(parsed->volume) + "," +
            (parsed->isBuyerMaker ? "true" : "false") + "," +
            std::to_string(parsed->trade_id);
        const auto reparsed = CsvTickParser::parse_line(canonical, Format::STANDARD_QUANTX);
        ASSERT_TRUE(reparsed.has_value());
        EXPECT_EQ(reparsed->timestamp, parsed->timestamp);
        EXPECT_EQ(reparsed->symbol, parsed->symbol);
        EXPECT_DOUBLE_EQ(reparsed->price, parsed->price);
        EXPECT_DOUBLE_EQ(reparsed->volume, parsed->volume);
        EXPECT_FALSE(std::signbit(reparsed->volume));
        EXPECT_EQ(reparsed->isBuyerMaker, parsed->isBuyerMaker);
        EXPECT_EQ(reparsed->trade_id, parsed->trade_id);
    }
}

TEST(CsvTickParserPropertyTest, RoundtripValidGeneratedBinanceFuturesAndSpotRows) {
    std::mt19937_64 rng(0x51A7C0DE20260002ULL);
    constexpr std::array<std::string_view, 4> kTrueTokens{"1", "true", "True", "TRUE"};
    constexpr std::array<std::string_view, 4> kFalseTokens{"0", "false", "False", "FALSE"};
    constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kDefaultSymbols{{
        {"BTCUSDT", "BTCUSDT"},
        {"  ETHUSDT\t", "ETHUSDT"},
        {"\t BNBUSDT  ", "BNBUSDT"},
        {"SOL-USD", "SOL-USD"},
    }};

    std::uniform_int_distribution<std::uint64_t> u64_dist(0, std::numeric_limits<std::uint64_t>::max() - 1000ULL);
    std::uniform_int_distribution<std::uint64_t> span_dist(0, 1000ULL);
    std::uniform_real_distribution<double> exp_dist(-4.0, 6.0);
    std::uniform_int_distribution<int> bool_dist(0, 1);
    std::uniform_int_distribution<std::size_t> tok_dist(0, 3);
    std::uniform_int_distribution<std::size_t> sym_dist(0, kDefaultSymbols.size() - 1);

    for (int i = 0; i < 250; ++i) {
        const std::uint64_t agg_id = u64_dist(rng);
        const std::uint64_t first_id = u64_dist(rng);
        const std::uint64_t last_id = first_id + span_dist(rng);
        const std::uint64_t ts = u64_dist(rng);
        const double price = std::pow(10.0, exp_dist(rng));
        const double volume = (i % 9 == 0) ? 0.0 : std::pow(10.0, exp_dist(rng));
        const bool is_maker = bool_dist(rng) == 1;
        const bool is_spot_8col = (i % 2 == 1);
        const std::string_view maker_tok =
            is_maker ? kTrueTokens[tok_dist(rng)] : kFalseTokens[tok_dist(rng)];
        const auto [raw_default_sym, expected_sym] = kDefaultSymbols[sym_dist(rng)];

        std::string line =
            std::to_string(agg_id) + "," +
            format_double_precise(price) + "," +
            format_double_precise(volume) + "," +
            std::to_string(first_id) + "," +
            std::to_string(last_id) + "," +
            std::to_string(ts) + "," +
            std::string(maker_tok);
        if (is_spot_8col) {
            const bool best_match = bool_dist(rng) == 1;
            const std::string_view bm_tok =
                best_match ? kTrueTokens[tok_dist(rng)] : kFalseTokens[tok_dist(rng)];
            line += "," + std::string(bm_tok);
        }

        const auto parsed =
            CsvTickParser::parse_line(line, Format::BINANCE_AGG_TRADE, raw_default_sym);
        ASSERT_TRUE(parsed.has_value()) << "iter=" << i << " line=" << line;
        EXPECT_EQ(parsed->trade_id, agg_id);
        EXPECT_DOUBLE_EQ(parsed->price, price);
        EXPECT_DOUBLE_EQ(parsed->volume, volume);
        EXPECT_EQ(parsed->timestamp, ts);
        EXPECT_EQ(parsed->isBuyerMaker, is_maker);
        EXPECT_EQ(parsed->symbol, expected_sym);
        expect_valid_tick_invariants(*parsed);
    }
}

TEST(CsvTickParserPropertyTest, RejectsAllStructuredInvalidMutations) {
    std::mt19937_64 rng(0x51A7C0DE20260003ULL);
    constexpr std::array<std::string_view, 6> kNonFinite{
        "nan", "NaN", "-nan", "inf", "Infinity", "-inf"};
    constexpr std::array<std::string_view, 5> kBadBool{"", "2", "yes", "maybe", "TRUEE"};

    std::uniform_int_distribution<std::uint64_t> id_dist(1, 1'000'000ULL);
    std::uniform_real_distribution<double> price_dist(1.0, 100'000.0);

    for (int i = 0; i < 200; ++i) {
        const std::uint64_t ts = 1700000000000ULL + id_dist(rng);
        const std::uint64_t id = id_dist(rng);
        const std::uint64_t first_id = id_dist(rng) + 10ULL;
        const std::uint64_t last_id = first_id + 5ULL;
        const double price = price_dist(rng);
        const double volume = price_dist(rng) * 0.001;
        const std::string_view nf = kNonFinite[static_cast<std::size_t>(i) % kNonFinite.size()];
        const std::string_view bb = kBadBool[static_cast<std::size_t>(i) % kBadBool.size()];

        // Confirm unmutated base rows are valid before testing mutations.
        const std::string base_std =
            std::to_string(ts) + ",BTCUSDT," + format_double_precise(price) + "," +
            format_double_precise(volume) + ",true," + std::to_string(id);
        ASSERT_TRUE(CsvTickParser::parse_line(base_std, Format::STANDARD_QUANTX).has_value());

        const std::string base_bin =
            std::to_string(id) + "," + format_double_precise(price) + "," +
            format_double_precise(volume) + "," + std::to_string(first_id) + "," +
            std::to_string(last_id) + "," + std::to_string(ts) + ",true,true";
        ASSERT_TRUE(
            CsvTickParser::parse_line(base_bin, Format::BINANCE_AGG_TRADE, "BTCUSDT").has_value());

        // Mutate STANDARD_QUANTX in 8 distinct invalid ways.
        const std::array<std::string, 8> bad_std_rows{{
            std::to_string(ts) + ",BTCUSDT," + std::string(nf) + "," + format_double_precise(volume) + ",true," + std::to_string(id),
            std::to_string(ts) + ",BTCUSDT," + format_double_precise(price) + "," + std::string(nf) + ",true," + std::to_string(id),
            std::to_string(ts) + ",BTCUSDT," + format_double_precise(price) + ",-" + format_double_precise(volume) + ",true," + std::to_string(id),
            std::to_string(ts) + ",BTCUSDT," + format_double_precise(price) + "," + format_double_precise(volume) + "," + std::string(bb) + "," + std::to_string(id),
            std::to_string(ts) + ",," + format_double_precise(price) + "," + format_double_precise(volume) + ",true," + std::to_string(id),
            std::to_string(ts) + ",BTC USDT," + format_double_precise(price) + "," + format_double_precise(volume) + ",true," + std::to_string(id),
            std::to_string(ts) + ",BTCUSDT," + format_double_precise(price) + "," + format_double_precise(volume) + ",true," + std::to_string(id) + ",extra",
            std::to_string(ts) + ",BTCUSDT," + format_double_precise(price) + "," + format_double_precise(volume) + ",true",
        }};
        for (const auto& row : bad_std_rows) {
            EXPECT_FALSE(CsvTickParser::parse_line(row, Format::STANDARD_QUANTX).has_value())
                << "iter=" << i << " row=" << row;
        }

        // Mutate BINANCE_AGG_TRADE in 7 distinct invalid ways.
        const std::array<std::string, 7> bad_bin_rows{{
            std::to_string(id) + "," + std::string(nf) + "," + format_double_precise(volume) + "," + std::to_string(first_id) + "," + std::to_string(last_id) + "," + std::to_string(ts) + ",true",
            std::to_string(id) + "," + format_double_precise(price) + "," + std::string(nf) + "," + std::to_string(first_id) + "," + std::to_string(last_id) + "," + std::to_string(ts) + ",true",
            std::to_string(id) + "," + format_double_precise(price) + "," + format_double_precise(volume) + "," + std::to_string(last_id + 1) + "," + std::to_string(first_id) + "," + std::to_string(ts) + ",true",
            std::to_string(id) + "," + format_double_precise(price) + "," + format_double_precise(volume) + "," + std::to_string(first_id) + "," + std::to_string(last_id) + "," + std::to_string(ts) + "," + std::string(bb),
            std::to_string(id) + "," + format_double_precise(price) + "," + format_double_precise(volume) + "," + std::to_string(first_id) + "," + std::to_string(last_id) + "," + std::to_string(ts) + ",true," + std::string(bb),
            std::to_string(id) + "\r," + format_double_precise(price) + "," + format_double_precise(volume) + "," + std::to_string(first_id) + "," + std::to_string(last_id) + "," + std::to_string(ts) + ",true",
            std::to_string(id) + "," + format_double_precise(price) + "," + format_double_precise(volume) + "," + std::to_string(first_id) + "," + std::to_string(last_id) + "," + std::to_string(ts) + ",true,true,extra",
        }};
        for (const auto& row : bad_bin_rows) {
            EXPECT_FALSE(CsvTickParser::parse_line(row, Format::BINANCE_AGG_TRADE, "BTCUSDT").has_value())
                << "iter=" << i << " row=" << row;
        }
    }
}

TEST(CsvTickParserPropertyTest, ArbitraryFuzzedInputsPreserveAllPostConditions) {
    std::mt19937_64 rng(0x51A7C0DE20260004ULL);
    // Structure-aware per-column valid and adversarial pools so fuzzing exercises
    // single-field corruptions, multi-field corruptions, and valid edge-case rows.
    constexpr std::array<std::string_view, 4> kValidUint{"0", "10", "42", "1700000000000"};
    constexpr std::array<std::string_view, 4> kBadUint{"1700000000000\r", "-1", "abc", ""};
    constexpr std::array<std::string_view, 3> kValidSym{"BTCUSDT", " ETHUSDT\t", "SOL-USD"};
    constexpr std::array<std::string_view, 5> kBadSym{"BTC USDT", "BTC\x07USDT", "BTCUSDT\r", "", "   "};
    constexpr std::array<std::string_view, 4> kValidPrice{"1.0", "42.5", "5e4", "1e-3"};
    constexpr std::array<std::string_view, 6> kBadPrice{"0.0", "-0.0", "-1.0", "nan", "inf", "1e309"};
    constexpr std::array<std::string_view, 4> kValidVol{"0.0", "-0.0", "0.25", "1e-3"};
    constexpr std::array<std::string_view, 6> kBadVol{"-1e-6", "nan", "Infinity", "abc", "", "1.0\n"};
    constexpr std::array<std::string_view, 5> kValidBool{"1", "0", "true", "False", "TRUE"};
    constexpr std::array<std::string_view, 3> kBadBool{"maybe", "2", ""};
    constexpr std::array<std::string_view, 2> kValidDefSym{"BTCUSDT", "  ETHUSDT\t"};
    constexpr std::array<std::string_view, 3> kBadDefSym{"BTC USDT", "BTCUSDT\r\n", ""};

    auto pick_from = [&rng](const auto& pool) -> std::string_view {
        std::uniform_int_distribution<std::size_t> d(0, pool.size() - 1);
        return pool[d(rng)];
    };
    auto pick_maybe_bad = [&](const auto& valid_pool, const auto& bad_pool, int bad_pct) -> std::string_view {
        std::uniform_int_distribution<int> pct(0, 99);
        return (pct(rng) < bad_pct) ? pick_from(bad_pool) : pick_from(valid_pool);
    };
    std::uniform_int_distribution<int> shape_dist(0, 9);

    int std_accepted = 0;
    int std_rejected = 0;
    int bin_accepted = 0;
    int bin_rejected = 0;

    for (int i = 0; i < 1000; ++i) {
        // Vary corruption intensity across iterations (low, medium, high).
        const int bad_pct = (i % 3 == 0) ? 10 : ((i % 3 == 1) ? 25 : 50);

        // Structure-aware STANDARD_QUANTX candidate (valid-width, short, or extra-column).
        std::string std_line =
            std::string(pick_maybe_bad(kValidUint, kBadUint, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidSym, kBadSym, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidPrice, kBadPrice, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidVol, kBadVol, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidBool, kBadBool, bad_pct));
        const int std_shape = shape_dist(rng);
        if (std_shape >= 1) {
            std_line += "," + std::string(pick_maybe_bad(kValidUint, kBadUint, bad_pct));
        }
        if (std_shape == 9) {
            std_line += ",extra";
        }

        if (const auto t = CsvTickParser::parse_line(std_line, Format::STANDARD_QUANTX);
            t.has_value()) {
            ++std_accepted;
            expect_valid_tick_invariants(*t);
        } else {
            ++std_rejected;
        }

        // Structure-aware BINANCE_AGG_TRADE candidate (6, 7, 8, or 9 columns).
        std::string bin_line =
            std::string(pick_maybe_bad(kValidUint, kBadUint, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidPrice, kBadPrice, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidVol, kBadVol, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidUint, kBadUint, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidUint, kBadUint, bad_pct)) + "," +
            std::string(pick_maybe_bad(kValidUint, kBadUint, bad_pct));
        const int bin_shape = shape_dist(rng);
        if (bin_shape >= 1) {
            bin_line += "," + std::string(pick_maybe_bad(kValidBool, kBadBool, bad_pct));
        }
        if (bin_shape >= 5) {
            bin_line += "," + std::string(pick_maybe_bad(kValidBool, kBadBool, bad_pct));
        }
        if (bin_shape == 9) {
            bin_line += ",extra";
        }

        const std::string_view def_sym = pick_maybe_bad(kValidDefSym, kBadDefSym, bad_pct);
        if (const auto t = CsvTickParser::parse_line(bin_line, Format::BINANCE_AGG_TRADE, def_sym);
            t.has_value()) {
            ++bin_accepted;
            expect_valid_tick_invariants(*t);
        } else {
            ++bin_rejected;
        }
    }

    EXPECT_GT(std_accepted, 0);
    EXPECT_GT(std_rejected, 0);
    EXPECT_GT(bin_accepted, 0);
    EXPECT_GT(bin_rejected, 0);
}

TEST(CsvTickParserPropertyTest, ParseAllMatchesParseLineAndPinpointsInjectedBadLine) {
    std::mt19937_64 rng(0x51A7C0DE20260005ULL);
    std::uniform_real_distribution<double> price_dist(100.0, 90'000.0);
    std::uniform_real_distribution<double> vol_dist(0.0, 25.0);

    std::vector<std::string> valid_rows;
    valid_rows.reserve(10);
    std::vector<MarketTick> expected_ticks;
    expected_ticks.reserve(10);

    for (std::size_t i = 0; i < 10; ++i) {
        const std::string row =
            std::to_string(1700000000000ULL + i * 1000ULL) + ",BTCUSDT," +
            format_double_precise(price_dist(rng)) + "," +
            ((i % 3 == 0) ? "-0.0" : format_double_precise(vol_dist(rng))) + "," +
            ((i % 2 == 0) ? "true" : "false") + "," +
            std::to_string(1000ULL + i);
        const auto parsed = CsvTickParser::parse_line(row, Format::STANDARD_QUANTX);
        ASSERT_TRUE(parsed.has_value());
        valid_rows.push_back(row);
        expected_ticks.push_back(*parsed);
    }

    // Valid file equivalence with header and blank lines (STANDARD_QUANTX).
    {
        std::string contents = "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n\n";
        for (const auto& row : valid_rows) {
            contents += row + "\n";
        }
        const ScopedTempCsvFile file(contents, "prop_valid_all");
        const auto all = CsvTickParser(file.path(), Format::STANDARD_QUANTX).parse_all();
        ASSERT_EQ(all.size(), expected_ticks.size());
        for (std::size_t i = 0; i < all.size(); ++i) {
            EXPECT_EQ(all[i].timestamp, expected_ticks[i].timestamp);
            EXPECT_EQ(all[i].symbol, expected_ticks[i].symbol);
            EXPECT_DOUBLE_EQ(all[i].price, expected_ticks[i].price);
            EXPECT_DOUBLE_EQ(all[i].volume, expected_ticks[i].volume);
            EXPECT_FALSE(std::signbit(all[i].volume));
            EXPECT_EQ(all[i].isBuyerMaker, expected_ticks[i].isBuyerMaker);
            EXPECT_EQ(all[i].trade_id, expected_ticks[i].trade_id);
        }
    }

    // Inject a single bad row at multiple positions and assert exact 1-based line reporting.
    for (std::size_t inject_pos = 0; inject_pos <= valid_rows.size(); inject_pos += 3) {
        std::string contents = "timestamp,symbol,price,volume,is_buyer_maker,trade_id\n\n";
        std::size_t expected_bad_line = 3;  // line 1: header, line 2: blank
        for (std::size_t i = 0; i < valid_rows.size(); ++i) {
            if (i == inject_pos) {
                contents += "1700000099000,BTCUSDT,inf,1.0,true,9999\n";
                expected_bad_line = 3 + i;
            }
            contents += valid_rows[i] + "\n";
        }
        if (inject_pos == valid_rows.size()) {
            contents += "1700000099000,BTCUSDT,inf,1.0,true,9999\n";
            expected_bad_line = 3 + valid_rows.size();
        }

        const ScopedTempCsvFile file(contents, "prop_bad_inject");
        expect_parse_all_throws_at(file.path(), Format::STANDARD_QUANTX, expected_bad_line, "price");
    }

    // Valid file equivalence and bad-line injection for BINANCE_AGG_TRADE (7/8 cols).
    {
        std::string contents =
            "agg_trade_id,price,quantity,first_trade_id,last_trade_id,transact_time,is_buyer_maker,is_best_match\n"
            "\n";
        std::vector<MarketTick> bin_expected;
        for (std::size_t i = 0; i < 6; ++i) {
            const std::uint64_t first_id = 100ULL + i * 10ULL;
            const std::uint64_t last_id = first_id + (i % 3);
            std::string row =
                std::to_string(5000ULL + i) + "," +
                format_double_precise(price_dist(rng)) + "," +
                ((i % 2 == 0) ? "-0.0" : format_double_precise(vol_dist(rng))) + "," +
                std::to_string(first_id) + "," +
                std::to_string(last_id) + "," +
                std::to_string(1700000000000ULL + i * 500ULL) + "," +
                ((i % 2 == 0) ? "True" : "False");
            if (i % 2 == 0) {
                row += ",True";
            }
            const auto parsed = CsvTickParser::parse_line(row, Format::BINANCE_AGG_TRADE, " BTCUSDT ");
            ASSERT_TRUE(parsed.has_value());
            bin_expected.push_back(*parsed);
            contents += row + "\n";
        }
        const ScopedTempCsvFile valid_bin_file(contents, "prop_valid_bin");
        const auto parsed_all =
            CsvTickParser(valid_bin_file.path(), Format::BINANCE_AGG_TRADE, " BTCUSDT ").parse_all();
        ASSERT_EQ(parsed_all.size(), bin_expected.size());
        for (std::size_t i = 0; i < parsed_all.size(); ++i) {
            EXPECT_EQ(parsed_all[i].trade_id, bin_expected[i].trade_id);
            EXPECT_EQ(parsed_all[i].symbol, "BTCUSDT");
            EXPECT_DOUBLE_EQ(parsed_all[i].price, bin_expected[i].price);
            EXPECT_DOUBLE_EQ(parsed_all[i].volume, bin_expected[i].volume);
            EXPECT_FALSE(std::signbit(parsed_all[i].volume));
            EXPECT_EQ(parsed_all[i].timestamp, bin_expected[i].timestamp);
            EXPECT_EQ(parsed_all[i].isBuyerMaker, bin_expected[i].isBuyerMaker);
        }

        // Append an inverted trade-ID row on line 9 (1 header + 1 blank + 6 valid + 1 bad).
        contents += "5999,50000.0,1.0,200,199,1700000099000,true,true\n";
        const ScopedTempCsvFile bad_bin_file(contents, "prop_bad_bin");
        expect_parse_all_throws_at(
            bad_bin_file.path(),
            Format::BINANCE_AGG_TRADE,
            9,
            "first_trade_id exceeds last_trade_id",
            " BTCUSDT ");
    }
}

}  // namespace
}  // namespace QuantXCore::data
