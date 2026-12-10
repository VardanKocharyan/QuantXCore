#include <gtest/gtest.h>

#include "QuantXCore/data/BinanceEventParser.hpp"
#include "QuantXCore/data/OrderBook.hpp"
#include "QuantXCore/data/OrderBookSync.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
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
    for (std::size_t i = 0; i < 5000; ++i) {
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 1, 1)), SyncResult::Buffered);
    }
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 1, 1)), SyncResult::RecoveryRequired);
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
    // Exact duplicate of 101 (must be ignored, not overwriting 101.0 -> 99.0).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101, {{101.0, 99.0}})),
              SyncResult::Buffered);
    // Contiguous packet boundary U == prev + 1 = 102..104, deleting snapshot ask 102.0.
    ASSERT_EQ(sync.process_depth_event(
                  event("BTCUSDT", 102, 104, {}, {{102.0, 0.0}, {103.0, 4.0}})),
              SyncResult::Buffered);
    // Older stale event arriving after 104 (must be ignored).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 102, 103, {{101.0, 88.0}})),
              SyncResult::Buffered);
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
    // Duplicate of bridge event (must be skipped, not overwriting 101.0).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 98, 105, {{101.0, 99.0}}, {}, 95)),
              SyncResult::Buffered);
    // Older stale event arriving during replay (must be skipped).
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 96, 97, {{51.0, 9.0}}, {}, 95)),
              SyncResult::Buffered);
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

} // namespace
