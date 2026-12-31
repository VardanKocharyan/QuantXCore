#include <gtest/gtest.h>

#include "QuantXCore/data/BinanceEventParser.hpp"
#include "QuantXCore/data/OrderBook.hpp"
#include "QuantXCore/data/OrderBookSync.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using nlohmann::json;
using namespace QuantXCore::data;
using QuantXCore::config::MarketType;

namespace {

template <typename T>
concept HasProcessJsonPayload = requires(T& sync, const std::string& payload) {
    sync.process_json_payload(payload);
};

static_assert(!HasProcessJsonPayload<OrderBookSync>,
              "OrderBookSync must not expose raw JSON parsing");

constexpr std::int64_t kReceivedTimeMs = 1'700'000'000'500LL;
constexpr std::int64_t kEventTimeMs = 1'700'000'000'200LL;

bool is_printable_non_ws_ascii(std::string_view s) {
    if (s.empty()) {
        return false;
    }
    for (const char c : s) {
        const auto uc = static_cast<unsigned char>(c);
        if (uc <= 0x20U || uc >= 0x7FU) {
            return false;
        }
    }
    return true;
}

DepthEvent event(std::string symbol, std::uint64_t first, std::uint64_t final,
                 std::vector<PriceLevel> bids = {}, std::vector<PriceLevel> asks = {},
                 std::optional<std::uint64_t> previous = std::nullopt) {
    DepthEvent result;
    result.symbol = std::move(symbol);
    result.first_update_id = first;
    result.final_update_id = final;
    result.pu_update_id = previous;
    result.bids = std::move(bids);
    result.asks = std::move(asks);
    return result;
}

DepthSnapshot snapshot(std::uint64_t id = 100) {
    DepthSnapshot result;
    result.last_update_id = id;
    result.bids = {{100.0, 1.0}};
    result.asks = {{102.0, 2.0}};
    return result;
}

TEST(OrderBookSyncTest, InitialStateBuffersUntilSnapshotBridge) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105)), SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.last_applied_update_id(), 105u);
}

TEST(OrderBookSyncTest, SpotDiscardsStaleAndAcceptsBoundaryBridge) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 90, 100)), SyncResult::Buffered);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 95, 101, {{101.0, 4.0}})),
              SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 101u);
    EXPECT_EQ(book.get_best_bid()->price, 101.0);
}

TEST(OrderBookSyncTest, SpotFailedInitialBridgePreservesStateBufferAndBook) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 108)), SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotTooOld);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_EQ(sync.apply_snapshot(snapshot(105)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
}

TEST(OrderBookSyncTest, SpotSnapshotBridgeUsesSnapshotIdBoundary) {
    struct BridgeCase {
        std::uint64_t first;
        std::uint64_t final;
        SyncResult expected;
    };
    const std::vector<BridgeCase> cases{
        {100, 100, SyncResult::SnapshotAheadOfBuffer}, // stale: u == L
        {100, 101, SyncResult::Applied},               // U == L, u == L + 1
        {101, 101, SyncResult::Applied},               // U == L + 1, u == L + 1 (idle-connect)
        {101, 105, SyncResult::Applied},               // U == L + 1, u > L + 1 (idle-connect)
        {102, 102, SyncResult::SnapshotTooOld},        // U == L + 2 > L + 1
        {102, 105, SyncResult::SnapshotTooOld},        // U == L + 2 > L + 1
        {99, 100, SyncResult::SnapshotAheadOfBuffer},  // stale: u == L
        {99, 101, SyncResult::Applied}                 // overlap contains L and L + 1
    };

    for (const auto& test_case : cases) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(
                      event("BTCUSDT", test_case.first, test_case.final,
                            {{110.0, 3.0}})),
                  SyncResult::Buffered);

        const auto result = sync.apply_snapshot(snapshot(100));
        EXPECT_EQ(result, test_case.expected)
            << "event range [" << test_case.first << ", " << test_case.final << "]";
        if (test_case.expected == SyncResult::Applied) {
            EXPECT_EQ(sync.state(), SyncState::InSync);
            EXPECT_EQ(sync.last_applied_update_id(), test_case.final);
            EXPECT_EQ(book.get_best_bid()->price, 110.0);
        } else {
            EXPECT_EQ(sync.state(), SyncState::Buffering);
            EXPECT_FALSE(sync.is_in_sync());
            EXPECT_FALSE(book.get_best_bid().has_value());
        }
    }
}

TEST(OrderBookSyncTest, SpotRejectedLPlusTwoBridgeRetainsBufferedEvents) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 102, {{111.0, 4.0}})),
              SyncResult::Buffered);

    // With L=100, U=102 > L+1=101 so the snapshot is too old and buffer is retained.
    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotTooOld);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_FALSE(sync.is_in_sync());
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());

    // Appending a subsequent contiguous event [103,104] still leaves [102,102]
    // as the first non-stale event, so L=100 continues to return SnapshotTooOld.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 104, {{112.0, 5.0}})),
              SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotTooOld);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(book.bid_level_count(), 0u);

    // With L=101, the retained [102,102] bridges at the U == L + 1 boundary and
    // replays [103,104] contiguously.
    EXPECT_EQ(sync.apply_snapshot(snapshot(101)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.last_applied_update_id(), 104u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{112.0, 5.0}));
}

TEST(OrderBookSyncTest, SpotMaximumSnapshotIdDoesNotWrapBridgeArithmetic) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    const auto max_id = std::numeric_limits<std::uint64_t>::max();
    sync.process_depth_event(event("BTCUSDT", max_id, max_id));
    EXPECT_EQ(sync.apply_snapshot(snapshot(max_id)), SyncResult::SnapshotAheadOfBuffer);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_FALSE(book.get_best_bid().has_value());
}

TEST(OrderBookSyncTest, SpotGapAfterBridgeRequiresRecoveryAndPublishesNothing) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    sync.process_depth_event(event("BTCUSDT", 100, 102, {{110.0, 1.0}}));
    sync.process_depth_event(event("BTCUSDT", 105, 106, {{120.0, 1.0}}));

    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 200, 201)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
}

TEST(OrderBookSyncTest, SpotLiveOverlapStaleAndGapBehavior) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    sync.process_depth_event(event("BTCUSDT", 100, 105));
    ASSERT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);

    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 104, 105)), SyncResult::IgnoredStale);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 108, {{101.0, 3.0}})),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 108u);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 110, 112)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_FALSE(book.get_best_bid().has_value());
}

TEST(OrderBookSyncTest, FuturesUsesSnapshotIdBridgeAndPuContinuity) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {{101.0, 3.0}}, {}, 99)),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 104, {{102.0, 4.0}}, {}, 102)),
              SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 104u);

    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 106, {}, {{102.0, 0.0}}, 104)),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 106u);
    EXPECT_FALSE(book.get_best_ask().has_value());
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 107, 108, {}, {}, 105)),
              SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
}

TEST(OrderBookSyncTest, FuturesDiscardsBelowSnapshotAndRetainsEqualId) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 90, 99, {}, {}, 89)),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {{100.0, 5.0}}, {}, 99)),
              SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 100u);
    EXPECT_EQ(book.get_best_bid()->quantity, 1.0); // Snapshot already includes update 100.
}

TEST(OrderBookSyncTest, FuturesFailedBridgePreservesBufferStateAndVisibleBook) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 108, {}, {}, 104)),
              SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotTooOld);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_EQ(sync.apply_snapshot(snapshot(106)), SyncResult::Applied);
}

TEST(OrderBookSyncTest, FuturesPuMismatchDuringReplayRejectsCandidate) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {}, {}, 99)),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 105, {{120.0, 1.0}}, {}, 101)),
              SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());
}

TEST(OrderBookSyncTest, FuturesPuMismatchAboveOrBelowExpectedRequiresRecovery) {
    for (const auto wrong_previous : {99u, 101u}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 106, {}, {}, wrong_previous)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
    }
}

TEST(OrderBookSyncTest, FuturesNewerLiveEventRequiresPu) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {}, {}, 99)),
              SyncResult::Buffered);
    ASSERT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101)),
              SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::MissingPreviousUpdateId);
}

TEST(OrderBookSyncTest, InvalidSnapshotHasNoSideEffects) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    sync.process_depth_event(event("BTCUSDT", 100, 102));
    auto invalid = snapshot();
    invalid.asks[0].price = std::numeric_limits<double>::quiet_NaN();

    EXPECT_EQ(sync.apply_snapshot(invalid), SyncResult::InvalidSnapshot);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied); // Buffered event retained.
}

TEST(OrderBookSyncTest, WrongSymbolAndInvalidUpdateAreHandledExplicitly) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.process_depth_event(event("ETHUSDT", 1, 2)), SyncResult::IgnoredWrongSymbol);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 2, 1)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
}

TEST(OrderBookSyncTest, InvalidMatchingSymbolLevelsRequireRecovery) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.process_depth_event(
                  event("BTCUSDT", 1, 2, {{100.0, -1.0}})),
              SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
}

TEST(OrderBookSyncTest, BufferOverflowLatchesRecoveryUntilExplicitReset) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    for (std::uint64_t i = 1; i <= 5000; ++i) {
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", i, i)), SyncResult::Buffered);
    }
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 5001, 5001)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::BufferOverflow);

    // RecoveryRequired is latched until reset().
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::InvalidState);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::BufferOverflow);

    sync.reset();
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)), SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
}

TEST(OrderBookSyncTest, LiveOneSidedUpdatesAndSequenceCommit) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    sync.process_depth_event(event("BTCUSDT", 100, 101));
    ASSERT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 102, {{100.0, 4.0}})),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 102u);
    EXPECT_EQ(book.get_best_ask()->price, 102.0);
    EXPECT_EQ(book.get_best_bid()->quantity, 4.0);
}

TEST(OrderBookSyncTest, DifferentSymbolsHaveIndependentBooksAndSequences) {
    OrderBook btc_book;
    OrderBook eth_book;
    OrderBookSync btc("BTCUSDT", MarketType::Spot, btc_book);
    OrderBookSync eth("ETHUSDT", MarketType::UsdMFutures, eth_book);
    btc.process_depth_event(event("BTCUSDT", 100, 101));
    eth.process_depth_event(event("ETHUSDT", 100, 100, {}, {}, 99));
    EXPECT_EQ(btc.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(eth.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(btc.process_depth_event(event("BTCUSDT", 102, 102)), SyncResult::Applied);
    EXPECT_EQ(eth.process_depth_event(event("ETHUSDT", 101, 101, {}, {}, 100)),
              SyncResult::Applied);
    EXPECT_EQ(btc.last_applied_update_id(), 102u);
    EXPECT_EQ(eth.last_applied_update_id(), 101u);
}

// ---------------------------------------------------------------------
// Constructor invariants
// ---------------------------------------------------------------------

TEST(OrderBookSyncTest, ConstructorRejectsInvalidSymbolsWithoutMutatingBook) {
    const std::vector<std::string> invalid_symbols{
        "",
        " ",
        " BTCUSDT",
        "BTCUSDT ",
        "BTC USDT",
        "BTC\tUSDT",
        "BTC\nUSDT",
        "BTC\rUSDT",
        std::string("BTC\0USDT", 8),
        std::string(1, '\x7F'),
        std::string("BTC\x80USDT"),
        std::string("BTC\xC3\xA9")
    };

    for (const auto& sym : invalid_symbols) {
        OrderBook empty_book;
        EXPECT_THROW(OrderBookSync(sym, MarketType::Spot, empty_book), std::invalid_argument);
        EXPECT_EQ(empty_book.bid_level_count(), 0u);
        EXPECT_EQ(empty_book.ask_level_count(), 0u);

        OrderBook populated_book;
        populated_book.update_level(Side::Buy, 100.0, 2.0);
        populated_book.update_level(Side::Sell, 101.0, 3.0);
        EXPECT_THROW(OrderBookSync(sym, MarketType::UsdMFutures, populated_book),
                     std::invalid_argument);
        ASSERT_EQ(populated_book.bid_level_count(), 1u);
        ASSERT_EQ(populated_book.ask_level_count(), 1u);
        EXPECT_EQ(*populated_book.get_best_bid(), (PriceLevel{100.0, 2.0}));
        EXPECT_EQ(*populated_book.get_best_ask(), (PriceLevel{101.0, 3.0}));
    }
}

TEST(OrderBookSyncTest, ConstructorAcceptsBoundaryPrintableAsciiSymbols) {
    for (const std::string& sym : {std::string("!"), std::string("~"), std::string("BTC-USDT_1")}) {
        OrderBook book;
        OrderBookSync sync(sym, MarketType::Spot, book);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_FALSE(sync.is_in_sync());
        EXPECT_EQ(sync.last_applied_update_id(), 0u);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);
    }
}

TEST(OrderBookSyncTest, ConstructorRejectsUnsupportedMarketTypeWithoutMutatingBook) {
    for (const int raw_market : {-1, 2, 99}) {
        const auto invalid_market = static_cast<MarketType>(raw_market);

        OrderBook empty_book;
        EXPECT_THROW(OrderBookSync("BTCUSDT", invalid_market, empty_book), std::invalid_argument);
        EXPECT_EQ(empty_book.bid_level_count(), 0u);
        EXPECT_EQ(empty_book.ask_level_count(), 0u);

        OrderBook populated_book;
        populated_book.update_level(Side::Buy, 99.5, 4.0);
        EXPECT_THROW(OrderBookSync("BTCUSDT", invalid_market, populated_book),
                     std::invalid_argument);
        ASSERT_EQ(populated_book.bid_level_count(), 1u);
        EXPECT_EQ(*populated_book.get_best_bid(), (PriceLevel{99.5, 4.0}));
    }
}

TEST(OrderBookSyncTest, ConstructorRejectsNonEmptyBookWithoutMutatingIt) {
    {
        OrderBook bids_only;
        bids_only.update_level(Side::Buy, 100.0, 1.5);
        EXPECT_THROW(OrderBookSync("BTCUSDT", MarketType::Spot, bids_only), std::invalid_argument);
        ASSERT_EQ(bids_only.bid_level_count(), 1u);
        EXPECT_EQ(bids_only.ask_level_count(), 0u);
        EXPECT_EQ(*bids_only.get_best_bid(), (PriceLevel{100.0, 1.5}));
    }
    {
        OrderBook asks_only;
        asks_only.update_level(Side::Sell, 102.0, 2.5);
        EXPECT_THROW(OrderBookSync("BTCUSDT", MarketType::UsdMFutures, asks_only),
                     std::invalid_argument);
        EXPECT_EQ(asks_only.bid_level_count(), 0u);
        ASSERT_EQ(asks_only.ask_level_count(), 1u);
        EXPECT_EQ(*asks_only.get_best_ask(), (PriceLevel{102.0, 2.5}));
    }
    {
        OrderBook both_sides;
        both_sides.update_level(Side::Buy, 100.0, 1.5);
        both_sides.update_level(Side::Sell, 102.0, 2.5);
        EXPECT_THROW(OrderBookSync("BTCUSDT", MarketType::Spot, both_sides), std::invalid_argument);
        ASSERT_EQ(both_sides.bid_level_count(), 1u);
        ASSERT_EQ(both_sides.ask_level_count(), 1u);
        EXPECT_EQ(*both_sides.get_best_bid(), (PriceLevel{100.0, 1.5}));
        EXPECT_EQ(*both_sides.get_best_ask(), (PriceLevel{102.0, 2.5}));
    }
}

TEST(OrderBookSyncTest, ConstructorAcceptsPreviouslyClearedOrEmptiedBook) {
    OrderBook cleared_book;
    cleared_book.update_level(Side::Buy, 100.0, 1.0);
    cleared_book.clear();
    EXPECT_NO_THROW((void)OrderBookSync("BTCUSDT", MarketType::Spot, cleared_book));

    OrderBook deleted_book;
    deleted_book.update_level(Side::Sell, 101.0, 1.0);
    deleted_book.update_level(Side::Sell, 101.0, 0.0);
    EXPECT_NO_THROW((void)OrderBookSync("BTCUSDT", MarketType::UsdMFutures, deleted_book));
}

// ---------------------------------------------------------------------
// Parser-to-OrderBookSync integration
// ---------------------------------------------------------------------

TEST(OrderBookSyncTest, ParserToOrderBookSyncIntegrationSpot) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);

    const json bridge_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs},
        {"s", "BTCUSDT"},
        {"U", 100},
        {"u", 102},
        {"b", json::array({json::array({"100.5", "3.0"})})},
        {"a", json::array({json::array({"102.0", "1.5"})})}
    };
    const json live_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs + 10},
        {"s", "BTCUSDT"},
        {"U", 103},
        {"u", 104},
        {"b", json::array({json::array({"100.5", "0"})})},
        {"a", json::array({json::array({"101.5", "2.5"})})}
    };
    const json wrong_symbol_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs + 20},
        {"s", "ETHUSDT"},
        {"U", 105},
        {"u", 106},
        {"b", json::array({json::array({"2000.0", "1.0"})})},
        {"a", json::array()}
    };
    const json malformed_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs + 30},
        {"s", "BTCUSDT"},
        {"U", 106},
        {"u", 105}, // invalid U > u rejected at parser boundary
        {"b", json::array()},
        {"a", json::array()}
    };

    const auto parsed_bridge = parse_binance_depth_update(bridge_payload, kReceivedTimeMs);
    ASSERT_TRUE(parsed_bridge.has_value());
    EXPECT_EQ(sync.process_depth_event(*parsed_bridge), SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.last_applied_update_id(), 102u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{100.5, 3.0}));
    EXPECT_EQ(*book.get_best_ask(), (PriceLevel{102.0, 1.5}));

    const auto parsed_live = parse_binance_depth_update(live_payload, kReceivedTimeMs + 10);
    ASSERT_TRUE(parsed_live.has_value());
    EXPECT_EQ(sync.process_depth_event(*parsed_live), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 104u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{100.0, 1.0}));
    EXPECT_EQ(*book.get_best_ask(), (PriceLevel{101.5, 2.5}));

    const auto parsed_wrong_sym =
        parse_binance_depth_update(wrong_symbol_payload, kReceivedTimeMs + 20);
    ASSERT_TRUE(parsed_wrong_sym.has_value());
    EXPECT_EQ(sync.process_depth_event(*parsed_wrong_sym), SyncResult::IgnoredWrongSymbol);
    EXPECT_EQ(sync.last_applied_update_id(), 104u);

    // Malformed payloads are rejected by BinanceEventParser before reaching OrderBookSync.
    EXPECT_FALSE(parse_binance_depth_update(malformed_payload, kReceivedTimeMs + 30).has_value());
    EXPECT_TRUE(sync.is_in_sync());
    EXPECT_EQ(sync.last_applied_update_id(), 104u);
}

TEST(OrderBookSyncTest, ParserToOrderBookSyncIntegrationUsdMFutures) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);

    const json bridge_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs},
        {"s", "BTCUSDT"},
        {"U", 100},
        {"u", 102},
        {"pu", 99},
        {"b", json::array({json::array({"101.0", "4.0"})})},
        {"a", json::array()}
    };
    const json live_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs + 10},
        {"s", "BTCUSDT"},
        {"U", 103},
        {"u", 105},
        {"pu", 102},
        {"b", json::array()},
        {"a", json::array({json::array({"102.0", "0"})})}
    };
    const json gap_payload{
        {"e", "depthUpdate"},
        {"E", kEventTimeMs + 20},
        {"s", "BTCUSDT"},
        {"U", 106},
        {"u", 107},
        {"pu", 104}, // mismatch: expected 105
        {"b", json::array({json::array({"101.5", "1.0"})})},
        {"a", json::array()}
    };

    const auto parsed_bridge = parse_binance_depth_update(bridge_payload, kReceivedTimeMs);
    ASSERT_TRUE(parsed_bridge.has_value());
    EXPECT_EQ(sync.process_depth_event(*parsed_bridge), SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.last_applied_update_id(), 102u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 4.0}));

    const auto parsed_live = parse_binance_depth_update(live_payload, kReceivedTimeMs + 10);
    ASSERT_TRUE(parsed_live.has_value());
    EXPECT_EQ(sync.process_depth_event(*parsed_live), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 105u);
    EXPECT_EQ(book.ask_level_count(), 0u);

    const auto parsed_gap = parse_binance_depth_update(gap_payload, kReceivedTimeMs + 20);
    ASSERT_TRUE(parsed_gap.has_value());
    EXPECT_EQ(sync.process_depth_event(*parsed_gap), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
}

// ---------------------------------------------------------------------
// Property-Based Tests (Deterministic Seeded Generators)
// ---------------------------------------------------------------------

TEST(OrderBookSyncPropertyTest, ConstructorInvariantBiconditionalAndNoMutationOnReject) {
    std::mt19937_64 rng(0x0B57050120260001ULL);
    std::uniform_int_distribution<int> len_dist(0, 12);
    std::uniform_int_distribution<int> valid_char_dist(0x21, 0x7E);
    std::uniform_int_distribution<int> byte_dist(0, 255);
    std::uniform_int_distribution<int> mode_dist(0, 2);
    std::uniform_int_distribution<int> market_dist(-3, 5);
    std::uniform_int_distribution<int> levels_dist(0, 4);
    std::uniform_real_distribution<double> price_dist(1.0, 1000.0);
    std::uniform_real_distribution<double> qty_dist(0.01, 50.0);

    for (int trial = 0; trial < 400; ++trial) {
        std::string sym;
        const int sym_mode = mode_dist(rng);
        const int len = len_dist(rng);
        sym.reserve(static_cast<std::size_t>(len));
        if (sym_mode == 0) {
            // Purely valid ASCII candidate (possibly empty when len == 0).
            for (int i = 0; i < len; ++i) {
                sym.push_back(static_cast<char>(valid_char_dist(rng)));
            }
        } else if (sym_mode == 1) {
            // Valid base with one arbitrary byte injected (often invalid).
            const int non_empty_len = std::max(1, len);
            for (int i = 0; i < non_empty_len; ++i) {
                sym.push_back(static_cast<char>(valid_char_dist(rng)));
            }
            const auto pos = static_cast<std::size_t>(rng() % static_cast<std::uint64_t>(non_empty_len));
            sym[pos] = static_cast<char>(byte_dist(rng));
        } else {
            // Completely arbitrary bytes.
            for (int i = 0; i < len; ++i) {
                sym.push_back(static_cast<char>(byte_dist(rng)));
            }
        }

        const int raw_market = (trial % 3 == 0) ? market_dist(rng) : static_cast<int>(rng() % 2);
        const auto market = static_cast<MarketType>(raw_market);

        OrderBook book;
        const bool populate_book = (trial % 2 == 1);
        if (populate_book) {
            const int n_bids = levels_dist(rng);
            const int n_asks = levels_dist(rng);
            for (int i = 0; i < n_bids; ++i) {
                book.update_level(Side::Buy, price_dist(rng), qty_dist(rng));
            }
            for (int i = 0; i < n_asks; ++i) {
                book.update_level(Side::Sell, price_dist(rng), qty_dist(rng));
            }
        }

        const auto bids_before = book.get_bids(100);
        const auto asks_before = book.get_asks(100);
        const bool book_empty = (book.bid_level_count() == 0 && book.ask_level_count() == 0);
        const bool market_valid =
            (market == MarketType::Spot || market == MarketType::UsdMFutures);
        const bool expect_valid =
            is_printable_non_ws_ascii(sym) && market_valid && book_empty;

        if (expect_valid) {
            OrderBookSync sync(sym, market, book);
            EXPECT_EQ(sync.state(), SyncState::Buffering);
            EXPECT_FALSE(sync.is_in_sync());
            EXPECT_EQ(sync.last_applied_update_id(), 0u);
            EXPECT_EQ(book.bid_level_count(), 0u);
            EXPECT_EQ(book.ask_level_count(), 0u);
        } else {
            EXPECT_THROW(OrderBookSync(sym, market, book), std::invalid_argument)
                << "trial=" << trial << " raw_market=" << raw_market
                << " book_empty=" << book_empty;
            EXPECT_EQ(book.get_bids(100), bids_before);
            EXPECT_EQ(book.get_asks(100), asks_before);
            EXPECT_EQ(book.bid_level_count(), bids_before.size());
            EXPECT_EQ(book.ask_level_count(), asks_before.size());
        }
    }
}

TEST(OrderBookSyncPropertyTest, ParserAcceptedDepthEventSymbolsAreAcceptedByConstructor) {
    std::mt19937_64 rng(0x0B57050120260002ULL);
    std::uniform_int_distribution<int> len_dist(1, 16);
    std::uniform_int_distribution<int> char_dist(0x21, 0x7E);

    for (int trial = 0; trial < 150; ++trial) {
        const int len = len_dist(rng);
        std::string sym;
        sym.reserve(static_cast<std::size_t>(len));
        for (int i = 0; i < len; ++i) {
            sym.push_back(static_cast<char>(char_dist(rng)));
        }

        const json payload{
            {"e", "depthUpdate"},
            {"E", kEventTimeMs},
            {"s", sym},
            {"U", 10},
            {"u", 12},
            {"b", json::array({json::array({"100.0", "1.0"})})},
            {"a", json::array({json::array({"101.0", "2.0"})})}
        };

        const auto parsed = parse_binance_depth_update(payload, kReceivedTimeMs);
        ASSERT_TRUE(parsed.has_value());

        OrderBook book;
        OrderBookSync sync(parsed->symbol, MarketType::Spot, book);
        EXPECT_EQ(sync.process_depth_event(*parsed), SyncResult::Buffered);
    }
}

// ---------------------------------------------------------------------
// State machine, latched RecoveryRequired, RecoveryReason, and reset()
// ---------------------------------------------------------------------

TEST(OrderBookSyncTest, InitialStateHasNoRecoveryReason) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_FALSE(sync.is_in_sync());
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
}

TEST(OrderBookSyncTest, SnapshotAheadOfBufferWhenEmptyOrAllEventsStale) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);

        // Empty buffer.
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotAheadOfBuffer);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);

        // Only stale events relative to snapshot(100).
        const auto pu =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{89} : std::nullopt;
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 90, 99, {}, {}, pu)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotAheadOfBuffer);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);

        // Buffered event was preserved; an earlier matching snapshot still bridges.
        EXPECT_EQ(sync.apply_snapshot(snapshot(95)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.last_applied_update_id(), 99u);
    }
}

TEST(OrderBookSyncTest, ApplySnapshotReturnsInvalidStateWhileInSyncAndPreservesBook) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {{101.0, 5.0}})),
              SyncResult::Buffered);
    ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    ASSERT_EQ(sync.state(), SyncState::InSync);

    const auto bids_before = book.get_bids(10);
    const auto asks_before = book.get_asks(10);

    // Both valid and invalid snapshots are rejected with InvalidState while InSync.
    EXPECT_EQ(sync.apply_snapshot(snapshot(105)), SyncResult::InvalidState);
    auto invalid = snapshot(105);
    invalid.bids[0].price = -1.0;
    EXPECT_EQ(sync.apply_snapshot(invalid), SyncResult::InvalidState);

    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_TRUE(sync.is_in_sync());
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
    EXPECT_EQ(sync.last_applied_update_id(), 102u);
    EXPECT_EQ(book.get_bids(10), bids_before);
    EXPECT_EQ(book.get_asks(10), asks_before);
}

TEST(OrderBookSyncTest, RecoveryRequiredIsLatchedAndPreservesOriginalReason) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {{101.0, 2.0}})),
              SyncResult::Buffered);
    ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    ASSERT_EQ(book.bid_level_count(), 2u);

    // Trigger SequenceGap from InSync.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 106)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_FALSE(sync.is_in_sync());
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);

    // Valid matching-symbol event is rejected and not buffered.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 200, 202, {{100.0, 1.0}})),
              SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);

    // Invalid matching-symbol event does NOT overwrite the original RecoveryReason.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 205, 204)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);

    // Wrong-symbol event is ignored without altering RecoveryRequired or reason.
    EXPECT_EQ(sync.process_depth_event(event("ETHUSDT", 1, 2)), SyncResult::IgnoredWrongSymbol);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);

    // Valid and invalid snapshots both return InvalidState and preserve latched state.
    EXPECT_EQ(sync.apply_snapshot(snapshot(200)), SyncResult::InvalidState);
    auto invalid = snapshot(200);
    invalid.asks[0].quantity = -5.0;
    EXPECT_EQ(sync.apply_snapshot(invalid), SyncResult::InvalidState);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
}

TEST(OrderBookSyncTest, RecoveryReasonDistinguishesEveryFailureCause) {
    // 1. InvalidEvent (wrong event_type, reversed range, invalid levels) from Buffering & InSync.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        auto bad_type = event("BTCUSDT", 100, 101);
        bad_type.event_type = "aggTrade";
        EXPECT_EQ(sync.process_depth_event(bad_type), SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
    }
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 101)), SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 102, {{100.0, -1.0}})),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
        EXPECT_EQ(sync.last_applied_update_id(), 0u);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);
    }

    // 2. SequenceGap (Spot live and replay).
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 101)), SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 104)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
    }

    // 3. MissingPreviousUpdateId (Futures buffering and live).
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 101)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::MissingPreviousUpdateId);
    }
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 102)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::MissingPreviousUpdateId);
    }

    // 4. PreviousUpdateIdMismatch (Futures replay and live).
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 104, {}, {}, 101)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
    }
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 102, {}, {}, 99)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
    }
}

TEST(OrderBookSyncTest, ResetRestoresCleanBufferingFromAllStates) {
    // Reset from Buffering clears buffered events.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)), SyncResult::Buffered);
        sync.reset();
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(sync.last_applied_update_id(), 0u);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotAheadOfBuffer);
    }

    // Reset from InSync clears book, sequence ID, and allows clean re-sync.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)), SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        ASSERT_EQ(book.bid_level_count(), 1u);

        sync.reset();
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_FALSE(sync.is_in_sync());
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(sync.last_applied_update_id(), 0u);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);

        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 200, 205, {{105.0, 2.0}})),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(200)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.last_applied_update_id(), 205u);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{105.0, 2.0}));
    }

    // Reset from RecoveryRequired unlatches and is idempotent.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 102, {}, {}, 99)),
                  SyncResult::RecoveryRequired);
        ASSERT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);

        sync.reset();
        sync.reset(); // idempotent
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(sync.last_applied_update_id(), 0u);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);

        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 300, 301, {}, {}, 299)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(300)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(sync.last_applied_update_id(), 301u);
    }
}

// ---------------------------------------------------------------------
// Spot snapshot bootstrap and live sequencing (MD-05 Task 3)
// ---------------------------------------------------------------------

TEST(OrderBookSyncTest, SpotReplayHandlesStaleDuplicatesSingleUpdatesAndPacketBoundaries) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);

    // Stale events before snapshot L=100 (must be skipped, not applied).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 90, 95, {{50.0, 9.0}})),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 96, 100, {{55.0, 9.0}})),
              SyncResult::Buffered);

    // Idle-connect single-update bridge at U == u == L + 1 = 101.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101, {{101.0, 3.0}})),
              SyncResult::Buffered);
    // Exact duplicate of 101 (must be ignored during Buffering, not overwriting 101.0 -> 99.0).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101, {{101.0, 99.0}})),
              SyncResult::IgnoredStale);
    // Contiguous packet boundary U == prev + 1 = 102..104, deleting snapshot ask 102.0.
    ASSERT_EQ(sync.process_depth_event(
                  event("BTCUSDT", 102, 104, {}, {{102.0, 0.0}, {103.0, 4.0}})),
              SyncResult::Buffered);
    // Older stale event arriving after 104 (must be ignored during Buffering).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 103, {{101.0, 88.0}})),
              SyncResult::IgnoredStale);
    // Overlapping newer packet 103..106.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 106, {{101.5, 2.0}})),
              SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
    EXPECT_EQ(sync.last_applied_update_id(), 106u);

    // Stale levels 50.0 / 55.0 were never applied; duplicates did not overwrite 101.0.
    const auto bids = book.get_bids(10);
    ASSERT_EQ(bids.size(), 3u);
    EXPECT_EQ(bids[0], (PriceLevel{101.5, 2.0}));
    EXPECT_EQ(bids[1], (PriceLevel{101.0, 3.0}));
    EXPECT_EQ(bids[2], (PriceLevel{100.0, 1.0}));

    const auto asks = book.get_asks(10);
    ASSERT_EQ(asks.size(), 1u);
    EXPECT_EQ(asks[0], (PriceLevel{103.0, 4.0}));
}

TEST(OrderBookSyncTest, SpotLiveSequencingHandlesDuplicatesSingleUpdatesOverlapAndGaps) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);

    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101, {{100.5, 2.0}})),
              SyncResult::Buffered);
    ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    ASSERT_EQ(sync.last_applied_update_id(), 101u);

    // Exact duplicate and strictly older live events are ignored without mutating book.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101, {{100.5, 99.0}})),
              SyncResult::IgnoredStale);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 95, 100, {{100.5, 88.0}})),
              SyncResult::IgnoredStale);
    EXPECT_EQ(sync.last_applied_update_id(), 101u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{100.5, 2.0}));

    // Single-update live packet U == u == last + 1 = 102.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 102, {{101.0, 5.0}})),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 102u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 5.0}));

    // Overlapping live packet U == last (102) .. 105.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 105, {}, {{102.0, 7.0}})),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 105u);
    EXPECT_EQ(*book.get_best_ask(), (PriceLevel{102.0, 7.0}));

    // Gap U == last + 2 = 107 triggers RecoveryRequired(SequenceGap) and clears book.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 107, 108, {{101.5, 1.0}})),
              SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
}

TEST(OrderBookSyncTest, SpotZeroAndUint64MaxArithmeticIsOverflowAndUnderflowSafe) {
    constexpr auto kMax = std::numeric_limits<std::uint64_t>::max();

    // L = 0: [1, 1] bridges cleanly via U == L + 1; [2, 2] is SnapshotTooOld; [0, 0] is ahead.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 0, 0)), SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(0)), SyncResult::SnapshotAheadOfBuffer);

        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 1, 1, {{101.0, 1.0}})),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(0)), SyncResult::Applied);
        EXPECT_EQ(sync.last_applied_update_id(), 1u);
    }
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 2, 2)), SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(0)), SyncResult::SnapshotTooOld);
    }

    // L = UINT64_MAX - 1: [UINT64_MAX, UINT64_MAX] bridges at U == L + 1 without wraparound.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", kMax, kMax, {{101.0, 3.0}})),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(kMax - 1)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.last_applied_update_id(), kMax);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 3.0}));

        // At UINT64_MAX, any further event has u <= kMax and is IgnoredStale without wraparound.
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", kMax, kMax, {{101.0, 9.0}})),
                  SyncResult::IgnoredStale);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 3.0}));
    }

    // L = UINT64_MAX - 2: [UINT64_MAX, UINT64_MAX] has U == L + 2 -> SnapshotTooOld.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", kMax, kMax)), SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(kMax - 2)), SyncResult::SnapshotTooOld);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
    }
}

TEST(OrderBookSyncTest, SpotReplayValidatesEntireSequenceAtomicallyBeforeCommit) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);

    // First two post-bridge events are valid; third introduces a gap (106 > 104 + 1).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 102, {{101.0, 1.0}})),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 104, {{101.5, 2.0}})),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 106, 107, {{101.8, 3.0}})),
              SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.recovery_reason(), RecoveryReason::SequenceGap);
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    // Neither snapshot nor earlier valid replay deltas were published to OrderBook.
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
}

// ---------------------------------------------------------------------
// USDⓈ-M Futures sequencing (MD-05 Task 4)
// ---------------------------------------------------------------------

TEST(OrderBookSyncTest, FuturesSnapshotBootstrapEnforcesStrictULessEqLLessEqU) {
    struct BridgeCase {
        std::uint64_t pu;
        std::uint64_t first;
        std::uint64_t final;
        SyncResult expected;
        bool delta_replayed;
    };
    const std::vector<BridgeCase> cases{
        {89, 90, 99, SyncResult::SnapshotAheadOfBuffer, false},   // u < L: stale
        {95, 98, 100, SyncResult::Applied, false},                // U < L == u (snapshot includes L)
        {99, 100, 100, SyncResult::Applied, false},               // U == L == u (snapshot includes L)
        {99, 100, 101, SyncResult::Applied, true},                // U == L < u
        {95, 98, 105, SyncResult::Applied, true},                 // U < L < u
        {100, 101, 101, SyncResult::SnapshotTooOld, false},       // U == L + 1 rejected for Futures
        {100, 101, 105, SyncResult::SnapshotTooOld, false},       // U == L + 1 rejected for Futures
        {101, 102, 105, SyncResult::SnapshotTooOld, false}        // U > L + 1
    };

    for (const auto& tc : cases) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(
                      event("BTCUSDT", tc.first, tc.final, {{101.0, 5.0}}, {}, tc.pu)),
                  SyncResult::Buffered);

        const auto result = sync.apply_snapshot(snapshot(100));
        EXPECT_EQ(result, tc.expected)
            << "pu=" << tc.pu << " [" << tc.first << ", " << tc.final << "]";
        if (tc.expected == SyncResult::Applied) {
            EXPECT_EQ(sync.state(), SyncState::InSync);
            EXPECT_EQ(sync.last_applied_update_id(), tc.final);
            if (tc.delta_replayed) {
                EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 5.0}));
            } else {
                EXPECT_EQ(*book.get_best_bid(), (PriceLevel{100.0, 1.0}));
            }
        } else {
            EXPECT_EQ(sync.state(), SyncState::Buffering);
            EXPECT_EQ(book.bid_level_count(), 0u);
            EXPECT_EQ(book.ask_level_count(), 0u);
        }
    }
}

TEST(OrderBookSyncTest, FuturesRequiresPuAndStrictPuLessThanUInBufferingAndInSync) {
    // Missing pu in Buffering -> MissingPreviousUpdateId.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::MissingPreviousUpdateId);
    }

    // pu == U and pu > U in Buffering -> InvalidEvent.
    for (const std::uint64_t bad_pu : {100u, 101u}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {}, {}, bad_pu)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
    }

    // In InSync: even when u <= last_applied_update_id_, missing pu or pu >= U triggers recovery.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);

        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::MissingPreviousUpdateId);
        EXPECT_EQ(book.bid_level_count(), 0u);
    }
    for (const std::uint64_t bad_pu : {102u, 105u}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105, {}, {}, 99)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);

        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 104, {}, {}, bad_pu)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
        EXPECT_EQ(book.bid_level_count(), 0u);
    }
}

TEST(OrderBookSyncTest, FuturesSupportsNonContiguousUpdateIdsWithPuContinuity) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);

    // Bridge at u == L (100), followed by non-contiguous buffered events chained via pu == prev u.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 95, 100, {{100.0, 9.0}}, {}, 80)),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 150, 200, {{101.0, 3.0}}, {}, 100)),
              SyncResult::Buffered);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 500, 505, {}, {{102.0, 0.0}, {103.0, 4.0}}, 200)),
              SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.last_applied_update_id(), 505u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 3.0}));
    EXPECT_EQ(*book.get_best_ask(), (PriceLevel{103.0, 4.0}));

    // Live non-contiguous single-update and multi-update events with valid pu continuity.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 900, 900, {{101.5, 2.0}}, {}, 505)),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 900u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.5, 2.0}));

    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 1200, 1250, {}, {{102.5, 1.5}}, 900)),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 1250u);
    EXPECT_EQ(*book.get_best_ask(), (PriceLevel{102.5, 1.5}));
}

TEST(OrderBookSyncTest, FuturesHandlesStaleAndDuplicateEventsDuringReplayAndLive) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);

    // Pre-snapshot stale event (u < L).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 80, 95, {{50.0, 9.0}}, {}, 70)),
              SyncResult::Buffered);
    // Bridge event.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 105, {{101.0, 3.0}}, {}, 95)),
              SyncResult::Buffered);
    // Duplicate of bridge event (must be ignored during Buffering, not overwriting 101.0).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 105, {{101.0, 99.0}}, {}, 95)),
              SyncResult::IgnoredStale);
    // Older stale event arriving during Buffering (must be ignored).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 96, 97, {{51.0, 9.0}}, {}, 95)),
              SyncResult::IgnoredStale);
    // Valid next event chained to 105.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 120, 125, {{101.5, 4.0}}, {}, 105)),
              SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 125u);
    const auto bids = book.get_bids(10);
    ASSERT_EQ(bids.size(), 3u);
    EXPECT_EQ(bids[0], (PriceLevel{101.5, 4.0}));
    EXPECT_EQ(bids[1], (PriceLevel{101.0, 3.0}));
    EXPECT_EQ(bids[2], (PriceLevel{100.0, 1.0}));

    // Live duplicate and older stale event are ignored without mutating book or sequence.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 120, 125, {{101.5, 99.0}}, {}, 105)),
              SyncResult::IgnoredStale);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 110, {{101.5, 88.0}}, {}, 95)),
              SyncResult::IgnoredStale);
    EXPECT_EQ(sync.last_applied_update_id(), 125u);
    EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.5, 4.0}));

    // Live continuity resumes cleanly from 125.
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 140, 145, {{101.8, 1.0}}, {}, 125)),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 145u);
}

TEST(OrderBookSyncTest, FuturesReplayPuMismatchAboveOrBelowPublishesNothingAndLatches) {
    for (const std::uint64_t bad_pu : {109u, 111u}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 105, {{101.0, 2.0}}, {}, 95)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 108, 110, {{101.2, 3.0}}, {}, 105)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 120, 125, {{101.5, 4.0}}, {}, bad_pu)),
                  SyncResult::Buffered);

        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
        EXPECT_EQ(sync.last_applied_update_id(), 0u);
        EXPECT_EQ(book.bid_level_count(), 0u);
        EXPECT_EQ(book.ask_level_count(), 0u);
    }
}

// ---------------------------------------------------------------------
// Buffering monotonicity and stale/duplicate filtering (MD-05 Task 1)
// ---------------------------------------------------------------------

TEST(OrderBookSyncTest, BufferingIgnoresExactDuplicateWithDifferentPayloadAndKeepsOriginal) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);
        const auto pu =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{99} : std::nullopt;

        ASSERT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 100, 102, {{101.0, 3.0}}, {}, pu)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 100, 102, {{101.0, 99.0}}, {{102.5, 50.0}}, pu)),
                  SyncResult::IgnoredStale);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);

        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.last_applied_update_id(), 102u);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 3.0}));
        EXPECT_EQ(book.ask_level_count(), 1u);
        EXPECT_EQ(*book.get_best_ask(), (PriceLevel{102.0, 2.0}));
    }
}

TEST(OrderBookSyncTest, BufferingIgnoresOlderOutOfOrderEventsWithoutMutatingBuffer) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);
        const auto pu_main =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{99} : std::nullopt;
        const auto pu_old1 =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{89} : std::nullopt;
        const auto pu_old2 =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{97} : std::nullopt;

        ASSERT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 100, 105, {{101.0, 2.0}}, {}, pu_main)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 90, 95, {{101.5, 9.0}}, {}, pu_old1)),
                  SyncResult::IgnoredStale);
        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 98, 104, {{101.8, 9.0}}, {}, pu_old2)),
                  SyncResult::IgnoredStale);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);

        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.last_applied_update_id(), 105u);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 2.0}));
        EXPECT_EQ(book.bid_level_count(), 2u);
    }
}

TEST(OrderBookSyncTest, BufferingIgnoresEqualFinalUpdateIdWithDifferentFirstUpdateId) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);
        const auto pu_for = [&](std::uint64_t first) -> std::optional<std::uint64_t> {
            return (market == MarketType::UsdMFutures)
                       ? std::optional<std::uint64_t>{first - 1}
                       : std::nullopt;
        };

        ASSERT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 100, 105, {{101.0, 2.0}}, {}, pu_for(100))),
                  SyncResult::Buffered);
        // Smaller U, equal u.
        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 98, 105, {{101.0, 77.0}}, {}, pu_for(98))),
                  SyncResult::IgnoredStale);
        // Larger U, equal u.
        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 102, 105, {{101.0, 88.0}}, {}, pu_for(102))),
                  SyncResult::IgnoredStale);
        // Single-update U == u.
        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 105, 105, {{101.0, 99.0}}, {}, pu_for(105))),
                  SyncResult::IgnoredStale);

        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.last_applied_update_id(), 105u);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 2.0}));
    }
}

TEST(OrderBookSyncTest, BufferingStructuralValidationTakesPrecedenceOverStaleFiltering) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        const auto pu_for = [&](std::uint64_t first) -> std::optional<std::uint64_t> {
            return (market == MarketType::UsdMFutures)
                       ? std::optional<std::uint64_t>{first - 1}
                       : std::nullopt;
        };

        // 1. Negative quantity on stale event (u <= buffer_.back().u).
        {
            OrderBook book;
            OrderBookSync sync("BTCUSDT", market, book);
            ASSERT_EQ(sync.process_depth_event(
                          event("BTCUSDT", 100, 105, {}, {}, pu_for(100))),
                      SyncResult::Buffered);
            EXPECT_EQ(sync.process_depth_event(
                          event("BTCUSDT", 98, 102, {{100.0, -1.0}}, {}, pu_for(98))),
                      SyncResult::RecoveryRequired);
            EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
            EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
        }

        // 2. Reversed range (U > u) on stale event (u <= buffer_.back().u).
        {
            OrderBook book;
            OrderBookSync sync("BTCUSDT", market, book);
            ASSERT_EQ(sync.process_depth_event(
                          event("BTCUSDT", 100, 105, {}, {}, pu_for(100))),
                      SyncResult::Buffered);
            EXPECT_EQ(sync.process_depth_event(
                          event("BTCUSDT", 104, 102, {}, {}, pu_for(104))),
                      SyncResult::RecoveryRequired);
            EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
            EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
        }

        // 3. Wrong event_type on stale event (u <= buffer_.back().u).
        {
            OrderBook book;
            OrderBookSync sync("BTCUSDT", market, book);
            ASSERT_EQ(sync.process_depth_event(
                          event("BTCUSDT", 100, 105, {}, {}, pu_for(100))),
                      SyncResult::Buffered);
            auto bad_type = event("BTCUSDT", 100, 105, {}, {}, pu_for(100));
            bad_type.event_type = "aggTrade";
            EXPECT_EQ(sync.process_depth_event(bad_type), SyncResult::RecoveryRequired);
            EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
            EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
        }
    }
}

TEST(OrderBookSyncTest, BufferingFuturesPuValidationTakesPrecedenceOverStaleFiltering) {
    // Missing pu on stale event during Buffering -> MissingPreviousUpdateId.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105, {}, {}, 99)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 102)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::MissingPreviousUpdateId);
    }

    // pu == U and pu > U on stale event during Buffering -> InvalidEvent.
    for (const std::uint64_t bad_pu : {100u, 101u}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105, {}, {}, 99)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105, {}, {}, bad_pu)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::InvalidEvent);
    }
}

TEST(OrderBookSyncTest, BufferingAcceptsValidOverlappingEventsWithStrictlyIncreasingFinalUpdateId) {
    // Spot: overlapping events with strictly increasing u buffer and replay cleanly.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 103, {{101.0, 2.0}})),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 106, {{101.5, 3.0}})),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.last_applied_update_id(), 106u);
        const auto bids = book.get_bids(10);
        ASSERT_EQ(bids.size(), 3u);
        EXPECT_EQ(bids[0], (PriceLevel{101.5, 3.0}));
        EXPECT_EQ(bids[1], (PriceLevel{101.0, 2.0}));
        EXPECT_EQ(bids[2], (PriceLevel{100.0, 1.0}));
    }

    // Futures: overlapping pre-snapshot events buffer; later event bridges cleanly at L=102.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 95, 100, {{50.0, 1.0}}, {}, 94)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 105, {{101.0, 3.0}}, {}, 97)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(102)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.last_applied_update_id(), 105u);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 3.0}));
        EXPECT_EQ(book.bid_level_count(), 2u);
    }

    // Futures: overlapping post-bridge event buffers without pre-snapshot sequencing checks,
    // and replay enforces pu == previous u.
    {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 105, {{101.0, 2.0}}, {}, 97)),
                  SyncResult::Buffered);
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 103, 108, {{101.5, 3.0}}, {}, 102)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::PreviousUpdateIdMismatch);
        EXPECT_EQ(book.bid_level_count(), 0u);
    }
}

TEST(OrderBookSyncTest, BufferingStaleAndDuplicateEventsDoNotConsumeCapacityOrTriggerOverflow) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);
        const auto pu_for = [&](std::uint64_t first) -> std::optional<std::uint64_t> {
            return (market == MarketType::UsdMFutures)
                       ? std::optional<std::uint64_t>{first - 1}
                       : std::nullopt;
        };

        // Flood > 5,000 exact duplicates of a single buffered event: must never overflow.
        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 10, 10, {}, {}, pu_for(10))),
                  SyncResult::Buffered);
        for (int i = 0; i < 5500; ++i) {
            ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 10, 10, {}, {}, pu_for(10))),
                      SyncResult::IgnoredStale);
        }
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);

        // Fill remaining 4,999 buffer slots to reach full capacity (kMaxBufferSize == 5000).
        for (std::uint64_t id = 11; id <= 5009; ++id) {
            ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", id, id, {}, {}, pu_for(id))),
                      SyncResult::Buffered);
        }

        // At full capacity, duplicate and older stale events still return IgnoredStale.
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 5009, 5009, {}, {}, pu_for(5009))),
                  SyncResult::IgnoredStale);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 100, {}, {}, pu_for(100))),
                  SyncResult::IgnoredStale);
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);

        // The 5,001st strictly newer event triggers genuine BufferOverflow.
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 5010, 5010, {}, {}, pu_for(5010))),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::BufferOverflow);
    }
}

TEST(OrderBookSyncTest, ResetClearsBufferingMonotonicityHistory) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);
        const auto pu_high =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{499} : std::nullopt;
        const auto pu_low =
            (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{99} : std::nullopt;

        ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 500, 510, {}, {}, pu_high)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 105, {}, {}, pu_low)),
                  SyncResult::IgnoredStale);

        sync.reset();
        EXPECT_EQ(sync.state(), SyncState::Buffering);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);

        EXPECT_EQ(sync.process_depth_event(
                      event("BTCUSDT", 100, 105, {{101.0, 4.0}}, {}, pu_low)),
                  SyncResult::Buffered);
        EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::Applied);
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.last_applied_update_id(), 105u);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.0, 4.0}));
    }
}

// ---------------------------------------------------------------------
// Independent Reference L2 Oracle & Seeded Property-Based Tests (MD-05 Task 5)
// ---------------------------------------------------------------------

class ReferenceL2Book {
public:
    void clear() {
        bids_.clear();
        asks_.clear();
    }

    void apply_levels(const std::vector<PriceLevel>& bid_updates,
                      const std::vector<PriceLevel>& ask_updates) {
        for (const auto& lvl : bid_updates) {
            if (lvl.quantity == 0.0) {
                bids_.erase(lvl.price);
            } else {
                bids_[lvl.price] = lvl.quantity;
            }
        }
        for (const auto& lvl : ask_updates) {
            if (lvl.quantity == 0.0) {
                asks_.erase(lvl.price);
            } else {
                asks_[lvl.price] = lvl.quantity;
            }
        }
    }

    void replace_with_snapshot(const DepthSnapshot& snap) {
        clear();
        apply_levels(snap.bids, snap.asks);
    }

    void expect_matches(const OrderBook& actual, const std::string& ctx) const {
        ASSERT_EQ(actual.bid_level_count(), bids_.size()) << ctx;
        ASSERT_EQ(actual.ask_level_count(), asks_.size()) << ctx;

        std::vector<PriceLevel> expected_bids;
        expected_bids.reserve(bids_.size());
        for (const auto& [p, q] : bids_) {
            expected_bids.push_back(PriceLevel{p, q});
        }
        std::vector<PriceLevel> expected_asks;
        expected_asks.reserve(asks_.size());
        for (const auto& [p, q] : asks_) {
            expected_asks.push_back(PriceLevel{p, q});
        }

        EXPECT_EQ(actual.get_bids(bids_.size() + 1), expected_bids) << ctx;
        EXPECT_EQ(actual.get_asks(asks_.size() + 1), expected_asks) << ctx;

        if (expected_bids.empty()) {
            EXPECT_FALSE(actual.get_best_bid().has_value()) << ctx;
        } else {
            ASSERT_TRUE(actual.get_best_bid().has_value()) << ctx;
            EXPECT_EQ(*actual.get_best_bid(), expected_bids.front()) << ctx;
        }
        if (expected_asks.empty()) {
            EXPECT_FALSE(actual.get_best_ask().has_value()) << ctx;
        } else {
            ASSERT_TRUE(actual.get_best_ask().has_value()) << ctx;
            EXPECT_EQ(*actual.get_best_ask(), expected_asks.front()) << ctx;
        }
    }

private:
    std::map<double, double, std::greater<double>> bids_;
    std::map<double, double> asks_;
};

class ReferenceSyncOracle {
public:
    ReferenceSyncOracle(std::string symbol, MarketType market)
        : symbol_(std::move(symbol)), market_(market) {}

    SyncResult process_depth_event(const DepthEvent& ev) {
        if (ev.symbol != symbol_) {
            return SyncResult::IgnoredWrongSymbol;
        }
        if (state_ == SyncState::RecoveryRequired) {
            return SyncResult::RecoveryRequired;
        }
        if (ev.event_type != "depthUpdate" ||
            ev.first_update_id > ev.final_update_id ||
            !levels_valid(ev.bids) || !levels_valid(ev.asks)) {
            return enter_recovery(RecoveryReason::InvalidEvent);
        }
        if (market_ == MarketType::UsdMFutures) {
            if (!ev.pu_update_id.has_value()) {
                return enter_recovery(RecoveryReason::MissingPreviousUpdateId);
            }
            if (*ev.pu_update_id >= ev.first_update_id) {
                return enter_recovery(RecoveryReason::InvalidEvent);
            }
        }

        if (state_ == SyncState::Buffering) {
            if (!buffer_.empty() && ev.final_update_id <= buffer_.back().final_update_id) {
                return SyncResult::IgnoredStale;
            }
            if (buffer_.size() >= 5000u) {
                return enter_recovery(RecoveryReason::BufferOverflow);
            }
            buffer_.push_back(ev);
            return SyncResult::Buffered;
        }

        if (ev.final_update_id <= last_id_) {
            return SyncResult::IgnoredStale;
        }
        if (market_ == MarketType::Spot) {
            if (last_id_ == std::numeric_limits<std::uint64_t>::max() ||
                ev.first_update_id > last_id_ + 1) {
                return enter_recovery(RecoveryReason::SequenceGap);
            }
        } else if (*ev.pu_update_id != last_id_) {
            return enter_recovery(RecoveryReason::PreviousUpdateIdMismatch);
        }

        book_.apply_levels(ev.bids, ev.asks);
        last_id_ = ev.final_update_id;
        return SyncResult::Applied;
    }

    SyncResult apply_snapshot(const DepthSnapshot& snap) {
        if (state_ != SyncState::Buffering) {
            return SyncResult::InvalidState;
        }
        if (!levels_valid(snap.bids) || !levels_valid(snap.asks)) {
            return SyncResult::InvalidSnapshot;
        }

        std::size_t bridge = buffer_.size();
        for (std::size_t i = 0; i < buffer_.size(); ++i) {
            const auto& ev = buffer_[i];
            if (market_ == MarketType::Spot) {
                if (ev.final_update_id <= snap.last_update_id) continue;
                if (snap.last_update_id == std::numeric_limits<std::uint64_t>::max() ||
                    ev.first_update_id > snap.last_update_id + 1) {
                    return SyncResult::SnapshotTooOld;
                }
            } else {
                if (ev.final_update_id < snap.last_update_id) continue;
                if (ev.first_update_id > snap.last_update_id) {
                    return SyncResult::SnapshotTooOld;
                }
            }
            bridge = i;
            break;
        }

        if (bridge == buffer_.size()) {
            return SyncResult::SnapshotAheadOfBuffer;
        }

        ReferenceL2Book candidate;
        candidate.replace_with_snapshot(snap);
        std::uint64_t cursor = snap.last_update_id;
        for (std::size_t i = bridge; i < buffer_.size(); ++i) {
            const auto& ev = buffer_[i];
            if (ev.final_update_id <= cursor) continue;
            if (market_ == MarketType::Spot) {
                if (cursor == std::numeric_limits<std::uint64_t>::max() ||
                    ev.first_update_id > cursor + 1) {
                    return enter_recovery(RecoveryReason::SequenceGap);
                }
            } else if (i != bridge && *ev.pu_update_id != cursor) {
                return enter_recovery(RecoveryReason::PreviousUpdateIdMismatch);
            }
            candidate.apply_levels(ev.bids, ev.asks);
            cursor = ev.final_update_id;
        }

        book_ = std::move(candidate);
        last_id_ = cursor;
        buffer_.clear();
        state_ = SyncState::InSync;
        reason_ = RecoveryReason::None;
        return SyncResult::Applied;
    }

    void reset() {
        state_ = SyncState::Buffering;
        reason_ = RecoveryReason::None;
        last_id_ = 0;
        buffer_.clear();
        book_.clear();
    }

    void verify(const OrderBookSync& sync, const OrderBook& book, const std::string& ctx) const {
        EXPECT_EQ(sync.state(), state_) << ctx;
        EXPECT_EQ(sync.is_in_sync(), state_ == SyncState::InSync) << ctx;
        EXPECT_EQ(sync.recovery_reason(), reason_) << ctx;
        EXPECT_EQ(sync.last_applied_update_id(), last_id_) << ctx;
        for (std::size_t i = 1; i < buffer_.size(); ++i) {
            EXPECT_GT(buffer_[i].final_update_id, buffer_[i - 1].final_update_id) << ctx;
        }
        book_.expect_matches(book, ctx);
    }

    SyncState state() const { return state_; }

private:
    static bool levels_valid(const std::vector<PriceLevel>& levels) {
        for (const auto& lvl : levels) {
            if (!std::isfinite(lvl.price) || lvl.price <= 0.0 ||
                !std::isfinite(lvl.quantity) || lvl.quantity < 0.0) {
                return false;
            }
        }
        return true;
    }

    SyncResult enter_recovery(RecoveryReason reason) {
        book_.clear();
        buffer_.clear();
        last_id_ = 0;
        state_ = SyncState::RecoveryRequired;
        reason_ = reason;
        return SyncResult::RecoveryRequired;
    }

    std::string symbol_;
    MarketType market_;
    SyncState state_{SyncState::Buffering};
    RecoveryReason reason_{RecoveryReason::None};
    std::uint64_t last_id_{0};
    std::deque<DepthEvent> buffer_;
    ReferenceL2Book book_;
};

std::vector<PriceLevel> random_levels(std::mt19937_64& rng, double base_price,
                                      bool allow_delete) {
    std::uniform_int_distribution<int> count_dist(0, 4);
    std::uniform_int_distribution<int> tick_dist(0, 12);
    std::uniform_int_distribution<int> qty_dist(1, 50);
    std::uniform_int_distribution<int> del_dist(0, 3);

    const int n = count_dist(rng);
    std::vector<PriceLevel> out;
    out.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const double price = base_price + 0.5 * static_cast<double>(tick_dist(rng));
        const double qty =
            (allow_delete && del_dist(rng) == 0) ? 0.0 : 0.25 * static_cast<double>(qty_dist(rng));
        out.push_back(PriceLevel{price, qty});
    }
    return out;
}

DepthSnapshot random_snapshot(std::mt19937_64& rng, std::uint64_t last_id) {
    DepthSnapshot snap;
    snap.last_update_id = last_id;
    snap.bids = random_levels(rng, 100.0, false);
    snap.asks = random_levels(rng, 108.0, false);
    return snap;
}

TEST(OrderBookSyncPropertyTest, SpotOracleRandomizedStreamsAndFailures) {
    std::mt19937_64 rng(0x0B57050520260001ULL);
    std::uniform_int_distribution<int> action_dist(0, 99);
    std::uniform_int_distribution<std::uint64_t> span_dist(0, 5);
    std::uniform_int_distribution<std::uint64_t> gap_dist(2, 6);
    std::uniform_int_distribution<int> snap_mode_dist(0, 4);

    int applied_snapshots = 0;
    int applied_live = 0;
    int ignored_stale = 0;
    int ignored_wrong_sym = 0;
    int invalid_state = 0;
    int invalid_snapshot = 0;
    int snapshot_too_old = 0;
    int snapshot_ahead = 0;
    int seq_gaps = 0;
    int invalid_events = 0;

    for (int ep = 0; ep < 60; ++ep) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
        ReferenceSyncOracle oracle("BTCUSDT", MarketType::Spot);

        std::uint64_t stream_id = 1000u + static_cast<std::uint64_t>(ep) * 500u;
        std::vector<DepthEvent> sent_history;

        for (int step = 0; step < 50; ++step) {
            const std::string ctx = "spot ep=" + std::to_string(ep) + " step=" + std::to_string(step);
            const int roll = action_dist(rng);

            if (oracle.state() == SyncState::RecoveryRequired && roll < 35) {
                sync.reset();
                oracle.reset();
                sent_history.clear();
                oracle.verify(sync, book, ctx + " reset");
                continue;
            }

            if (roll < 42) {
                // Valid contiguous or overlapping next Spot event.
                const bool overlap = (!sent_history.empty() && (rng() % 4 == 0));
                const std::uint64_t first = overlap ? stream_id : (stream_id + 1);
                const std::uint64_t final = first + span_dist(rng);
                auto ev = event("BTCUSDT", first, final, random_levels(rng, 100.0, true),
                                random_levels(rng, 108.0, true));
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::Applied) ++applied_live;
                if (expected_res == SyncResult::Buffered || expected_res == SyncResult::Applied) {
                    sent_history.push_back(ev);
                    stream_id = final;
                }
            } else if (roll < 52 && !sent_history.empty()) {
                // Duplicate or older stale event.
                const auto& prev = sent_history[rng() % sent_history.size()];
                const auto actual_res = sync.process_depth_event(prev);
                const auto expected_res = oracle.process_depth_event(prev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::IgnoredStale) ++ignored_stale;
            } else if (roll < 58) {
                // Wrong-symbol event.
                auto ev = event("ETHUSDT", stream_id + 1, stream_id + 2, {{2000.0, 1.0}});
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::IgnoredWrongSymbol) ++ignored_wrong_sym;
            } else if (roll < 66) {
                // Dropped packet -> Spot gap (U >= stream_id + 2).
                const std::uint64_t first = stream_id + gap_dist(rng);
                const std::uint64_t final = first + span_dist(rng);
                auto ev = event("BTCUSDT", first, final, random_levels(rng, 100.0, true),
                                random_levels(rng, 108.0, true));
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::SequenceGap) {
                    ++seq_gaps;
                }
                if (expected_res == SyncResult::Buffered) {
                    sent_history.push_back(ev);
                    stream_id = final;
                }
            } else if (roll < 72) {
                // Invalid matching-symbol event (reversed range, wrong type, or invalid level).
                auto ev = event("BTCUSDT", stream_id + 1, stream_id + 2);
                const int kind = static_cast<int>(rng() % 3);
                if (kind == 0) {
                    ev.first_update_id = stream_id + 5;
                    ev.final_update_id = stream_id + 2;
                } else if (kind == 1) {
                    ev.event_type = "aggTrade";
                } else {
                    ev.bids.push_back(PriceLevel{100.0, -0.5});
                }
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::InvalidEvent) {
                    ++invalid_events;
                }
            } else if (roll < 95) {
                // Apply snapshot targeting different boundary regimes.
                std::uint64_t snap_id = stream_id;
                const int sm = snap_mode_dist(rng);
                if (sent_history.empty() || sm == 0) {
                    snap_id = stream_id + 5; // Ahead of buffer
                } else if (sm == 1) {
                    // Too old (U > L + 1)
                    const auto first_u = sent_history.front().first_update_id;
                    snap_id = (first_u >= 2) ? (first_u - 2) : 0;
                } else if (sm == 2) {
                    // Idle-connect boundary U == L + 1
                    const auto first_u = sent_history.front().first_update_id;
                    snap_id = (first_u >= 1) ? (first_u - 1) : 0;
                } else if (sm == 3) {
                    // Overlap inside earliest buffered event
                    snap_id = sent_history.front().first_update_id;
                } else {
                    // Invalid snapshot levels
                    auto bad_snap = random_snapshot(rng, stream_id);
                    bad_snap.asks.push_back(
                        PriceLevel{std::numeric_limits<double>::quiet_NaN(), 1.0});
                    const auto actual_res = sync.apply_snapshot(bad_snap);
                    const auto expected_res = oracle.apply_snapshot(bad_snap);
                    EXPECT_EQ(actual_res, expected_res) << ctx;
                    if (expected_res == SyncResult::InvalidSnapshot) ++invalid_snapshot;
                    if (expected_res == SyncResult::InvalidState) ++invalid_state;
                    oracle.verify(sync, book, ctx);
                    continue;
                }

                auto snap = random_snapshot(rng, snap_id);
                const auto actual_res = sync.apply_snapshot(snap);
                const auto expected_res = oracle.apply_snapshot(snap);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::Applied) ++applied_snapshots;
                if (expected_res == SyncResult::InvalidState) ++invalid_state;
                if (expected_res == SyncResult::SnapshotTooOld) ++snapshot_too_old;
                if (expected_res == SyncResult::SnapshotAheadOfBuffer) ++snapshot_ahead;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::SequenceGap) {
                    ++seq_gaps;
                }
            } else {
                sync.reset();
                oracle.reset();
                sent_history.clear();
            }

            oracle.verify(sync, book, ctx);
        }
    }

    EXPECT_GT(applied_snapshots, 0);
    EXPECT_GT(applied_live, 0);
    EXPECT_GT(ignored_stale, 0);
    EXPECT_GT(ignored_wrong_sym, 0);
    EXPECT_GT(invalid_state, 0);
    EXPECT_GT(invalid_snapshot, 0);
    EXPECT_GT(snapshot_too_old, 0);
    EXPECT_GT(snapshot_ahead, 0);
    EXPECT_GT(seq_gaps, 0);
    EXPECT_GT(invalid_events, 0);
}

TEST(OrderBookSyncPropertyTest, FuturesOracleRandomizedStreamsAndFailures) {
    std::mt19937_64 rng(0x0B57050520260002ULL);
    std::uniform_int_distribution<int> action_dist(0, 99);
    std::uniform_int_distribution<std::uint64_t> jump_dist(1, 20);
    std::uniform_int_distribution<std::uint64_t> span_dist(0, 8);
    std::uniform_int_distribution<int> snap_mode_dist(0, 4);

    int applied_snapshots = 0;
    int applied_live = 0;
    int ignored_stale = 0;
    int ignored_wrong_sym = 0;
    int invalid_state = 0;
    int invalid_snapshot = 0;
    int snapshot_too_old = 0;
    int snapshot_ahead = 0;
    int pu_mismatches = 0;
    int missing_pu = 0;
    int invalid_events = 0;

    for (int ep = 0; ep < 60; ++ep) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        ReferenceSyncOracle oracle("BTCUSDT", MarketType::UsdMFutures);

        std::uint64_t prev_u = 1000u + static_cast<std::uint64_t>(ep) * 2000u;
        std::vector<DepthEvent> sent_history;

        for (int step = 0; step < 50; ++step) {
            const std::string ctx =
                "futures ep=" + std::to_string(ep) + " step=" + std::to_string(step);
            const int roll = action_dist(rng);

            if (oracle.state() == SyncState::RecoveryRequired && roll < 35) {
                sync.reset();
                oracle.reset();
                sent_history.clear();
                oracle.verify(sync, book, ctx + " reset");
                continue;
            }

            if (roll < 44) {
                // Valid non-contiguous Futures event chained via pu == prev_u.
                const std::uint64_t first = prev_u + jump_dist(rng);
                const std::uint64_t final = first + span_dist(rng);
                auto ev = event("BTCUSDT", first, final, random_levels(rng, 100.0, true),
                                random_levels(rng, 108.0, true), prev_u);
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::Applied) ++applied_live;
                if (expected_res == SyncResult::Buffered || expected_res == SyncResult::Applied) {
                    sent_history.push_back(ev);
                    prev_u = final;
                }
            } else if (roll < 52 && !sent_history.empty()) {
                // Duplicate or older stale Futures event (with valid pu < U).
                const auto& prev = sent_history[rng() % sent_history.size()];
                const auto actual_res = sync.process_depth_event(prev);
                const auto expected_res = oracle.process_depth_event(prev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::IgnoredStale) ++ignored_stale;
            } else if (roll < 57) {
                // Wrong-symbol event.
                auto ev = event("ETHUSDT", prev_u + 1, prev_u + 2, {{2000.0, 1.0}}, {}, prev_u);
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::IgnoredWrongSymbol) ++ignored_wrong_sym;
            } else if (roll < 64) {
                // Dropped packet / pu mismatch (still valid pu < U <= u).
                const std::uint64_t first = prev_u + 5 + jump_dist(rng);
                const std::uint64_t final = first + span_dist(rng);
                const std::uint64_t bad_pu = (rng() % 2 == 0) ? (prev_u - 1) : (prev_u + 1);
                auto ev = event("BTCUSDT", first, final, random_levels(rng, 100.0, true),
                                random_levels(rng, 108.0, true), bad_pu);
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::PreviousUpdateIdMismatch) {
                    ++pu_mismatches;
                }
                if (expected_res == SyncResult::Buffered) {
                    sent_history.push_back(ev);
                    prev_u = final;
                }
            } else if (roll < 69) {
                // Missing pu.
                const std::uint64_t first = prev_u + 1;
                const std::uint64_t final = first + span_dist(rng);
                auto ev = event("BTCUSDT", first, final);
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::MissingPreviousUpdateId) {
                    ++missing_pu;
                }
            } else if (roll < 74) {
                // Invalid event (pu >= U or U > u or negative qty).
                const std::uint64_t first = prev_u + 2;
                const std::uint64_t final = first + 2;
                auto ev = event("BTCUSDT", first, final, {}, {}, prev_u);
                const int kind = static_cast<int>(rng() % 3);
                if (kind == 0) {
                    ev.pu_update_id = first; // pu == U violates pu < U
                } else if (kind == 1) {
                    ev.pu_update_id = first + 1; // pu > U violates pu < U
                } else {
                    ev.asks.push_back(PriceLevel{-10.0, 1.0});
                }
                const auto actual_res = sync.process_depth_event(ev);
                const auto expected_res = oracle.process_depth_event(ev);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::InvalidEvent) {
                    ++invalid_events;
                }
            } else if (roll < 95) {
                // Apply snapshot targeting strict Futures boundaries.
                std::uint64_t snap_id = prev_u;
                const int sm = snap_mode_dist(rng);
                if (sent_history.empty() || sm == 0) {
                    snap_id = prev_u + 5; // Ahead of buffer (u < L)
                } else if (sm == 1) {
                    // SnapshotTooOld including U == L + 1
                    const auto first_u = sent_history.front().first_update_id;
                    snap_id = first_u - 1;
                } else if (sm == 2) {
                    // Exact upper bridge U <= L == u
                    snap_id = sent_history.front().final_update_id;
                } else if (sm == 3) {
                    // Strict lower bridge U == L <= u
                    snap_id = sent_history.front().first_update_id;
                } else {
                    auto bad_snap = random_snapshot(rng, prev_u);
                    bad_snap.bids.push_back(PriceLevel{100.0, -1.0});
                    const auto actual_res = sync.apply_snapshot(bad_snap);
                    const auto expected_res = oracle.apply_snapshot(bad_snap);
                    EXPECT_EQ(actual_res, expected_res) << ctx;
                    if (expected_res == SyncResult::InvalidSnapshot) ++invalid_snapshot;
                    if (expected_res == SyncResult::InvalidState) ++invalid_state;
                    oracle.verify(sync, book, ctx);
                    continue;
                }

                auto snap = random_snapshot(rng, snap_id);
                const auto actual_res = sync.apply_snapshot(snap);
                const auto expected_res = oracle.apply_snapshot(snap);
                EXPECT_EQ(actual_res, expected_res) << ctx;
                if (expected_res == SyncResult::Applied) ++applied_snapshots;
                if (expected_res == SyncResult::InvalidState) ++invalid_state;
                if (expected_res == SyncResult::SnapshotTooOld) ++snapshot_too_old;
                if (expected_res == SyncResult::SnapshotAheadOfBuffer) ++snapshot_ahead;
                if (expected_res == SyncResult::RecoveryRequired &&
                    sync.recovery_reason() == RecoveryReason::PreviousUpdateIdMismatch) {
                    ++pu_mismatches;
                }
            } else {
                sync.reset();
                oracle.reset();
                sent_history.clear();
            }

            oracle.verify(sync, book, ctx);
        }
    }

    EXPECT_GT(applied_snapshots, 0);
    EXPECT_GT(applied_live, 0);
    EXPECT_GT(ignored_stale, 0);
    EXPECT_GT(ignored_wrong_sym, 0);
    EXPECT_GT(invalid_state, 0);
    EXPECT_GT(invalid_snapshot, 0);
    EXPECT_GT(snapshot_too_old, 0);
    EXPECT_GT(snapshot_ahead, 0);
    EXPECT_GT(pu_mismatches, 0);
    EXPECT_GT(missing_pu, 0);
    EXPECT_GT(invalid_events, 0);
}

// ---------------------------------------------------------------------
// Concurrency Stress Coverage (MD-05 Task 5)
// ---------------------------------------------------------------------

TEST(OrderBookSyncConcurrencyTest, ConcurrentReadersAndDiagnosticsDuringTransitions) {
    for (const auto market : {MarketType::Spot, MarketType::UsdMFutures}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", market, book);

        std::atomic<bool> stop{false};
        std::atomic<std::uint64_t> reader_iterations{0};
        std::atomic<bool> invariant_violation{false};

        constexpr int kReaderThreads = 4;
        std::vector<std::thread> readers;
        readers.reserve(kReaderThreads);
        for (int t = 0; t < kReaderThreads; ++t) {
            readers.emplace_back([&]() {
                while (!stop.load(std::memory_order_acquire)) {
                    const auto st = sync.state();
                    const bool in_sync = sync.is_in_sync();
                    const auto last_id = sync.last_applied_update_id();
                    const auto reason = sync.recovery_reason();
                    (void)in_sync;
                    (void)last_id;

                    const bool valid_state =
                        (st == SyncState::Buffering || st == SyncState::InSync ||
                         st == SyncState::RecoveryRequired);
                    const bool valid_reason =
                        (reason == RecoveryReason::None ||
                         reason == RecoveryReason::InvalidEvent ||
                         reason == RecoveryReason::BufferOverflow ||
                         reason == RecoveryReason::SequenceGap ||
                         reason == RecoveryReason::MissingPreviousUpdateId ||
                         reason == RecoveryReason::PreviousUpdateIdMismatch);
                    if (!valid_state || !valid_reason) {
                        invariant_violation.store(true, std::memory_order_relaxed);
                    }

                    const auto bids = book.get_bids(5);
                    const auto asks = book.get_asks(5);
                    for (std::size_t i = 0; i < bids.size(); ++i) {
                        if (!std::isfinite(bids[i].price) || bids[i].price <= 0.0 ||
                            !std::isfinite(bids[i].quantity) || bids[i].quantity <= 0.0 ||
                            (i > 0 && bids[i - 1].price <= bids[i].price)) {
                            invariant_violation.store(true, std::memory_order_relaxed);
                        }
                    }
                    for (std::size_t i = 0; i < asks.size(); ++i) {
                        if (!std::isfinite(asks[i].price) || asks[i].price <= 0.0 ||
                            !std::isfinite(asks[i].quantity) || asks[i].quantity <= 0.0 ||
                            (i > 0 && asks[i - 1].price >= asks[i].price)) {
                            invariant_violation.store(true, std::memory_order_relaxed);
                        }
                    }
                    (void)book.get_best_bid();
                    (void)book.get_best_ask();
                    (void)book.get_spread();
                    (void)book.get_mid_price();
                    (void)book.get_imbalance(5);
                    (void)book.bid_level_count();
                    (void)book.ask_level_count();

                    reader_iterations.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }

        constexpr int kCycles = 80;
        for (int c = 0; c < kCycles; ++c) {
            const std::uint64_t base = 1000u + static_cast<std::uint64_t>(c) * 100u;
            const auto pu0 =
                (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{base - 1} : std::nullopt;
            const auto pu1 =
                (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{base + 2} : std::nullopt;
            const auto pu2 =
                (market == MarketType::UsdMFutures) ? std::optional<std::uint64_t>{base + 4} : std::nullopt;

            ASSERT_EQ(sync.apply_snapshot(snapshot(base)), SyncResult::SnapshotAheadOfBuffer);
            ASSERT_EQ(sync.process_depth_event(
                          event("BTCUSDT", base, base + 2, {{101.0, 2.0}}, {}, pu0)),
                      SyncResult::Buffered);
            ASSERT_EQ(sync.apply_snapshot(snapshot(base - 2)), SyncResult::SnapshotTooOld);
            ASSERT_EQ(sync.apply_snapshot(snapshot(base)), SyncResult::Applied);
            ASSERT_EQ(sync.apply_snapshot(snapshot(base + 1)), SyncResult::InvalidState);

            ASSERT_EQ(sync.process_depth_event(
                          event("BTCUSDT", base + 3, base + 4, {{101.5, 3.0}}, {{102.0, 1.5}}, pu1)),
                      SyncResult::Applied);
            ASSERT_EQ(sync.process_depth_event(
                          event("BTCUSDT", base + 5, base + 6, {{101.0, 0.0}}, {}, pu2)),
                      SyncResult::Applied);

            if (c + 1 < kCycles) {
                // Trigger RecoveryRequired, verify latched ops, then reset for next cycle.
                if (market == MarketType::Spot) {
                    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", base + 10, base + 11)),
                              SyncResult::RecoveryRequired);
                } else {
                    ASSERT_EQ(sync.process_depth_event(
                                  event("BTCUSDT", base + 10, base + 11, {}, {}, base + 5)),
                              SyncResult::RecoveryRequired);
                }
                ASSERT_EQ(sync.apply_snapshot(snapshot(base + 10)), SyncResult::InvalidState);
                sync.reset();
            }
        }

        stop.store(true, std::memory_order_release);
        for (auto& reader : readers) {
            reader.join();
        }

        EXPECT_FALSE(invariant_violation.load(std::memory_order_acquire));
        EXPECT_GT(reader_iterations.load(std::memory_order_acquire), 0u);

        const std::uint64_t final_base = 1000u + static_cast<std::uint64_t>(kCycles - 1) * 100u;
        EXPECT_EQ(sync.state(), SyncState::InSync);
        EXPECT_EQ(sync.recovery_reason(), RecoveryReason::None);
        EXPECT_EQ(sync.last_applied_update_id(), final_base + 6);
        EXPECT_EQ(*book.get_best_bid(), (PriceLevel{101.5, 3.0}));
        EXPECT_EQ(*book.get_best_ask(), (PriceLevel{102.0, 1.5}));
    }
}

} // namespace
