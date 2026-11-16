#include <gtest/gtest.h>

#include "QuantXCore/data/OrderBook.hpp"
#include "QuantXCore/data/OrderBookSync.hpp"

#include <limits>

using namespace QuantXCore::data;
using QuantXCore::config::MarketType;

namespace {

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
    book.update_level(Side::Buy, 77.0, 7.0);
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 108)), SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotNotBridged);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(book.get_best_bid()->price, 77.0);
    EXPECT_EQ(sync.apply_snapshot(snapshot(105)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
}

TEST(OrderBookSyncTest, SpotSnapshotBridgeUsesSnapshotIdBoundary) {
    struct BridgeCase {
        std::uint64_t first;
        std::uint64_t final;
        SyncResult expected;
    };
    const std::vector<BridgeCase> cases{
        {100, 100, SyncResult::SnapshotNotBridged}, // stale: u == L
        {100, 101, SyncResult::Applied},            // U == L, L < u
        {101, 101, SyncResult::SnapshotNotBridged}, // U == L + 1
        {99, 100, SyncResult::SnapshotNotBridged},  // stale: u == L
        {99, 101, SyncResult::Applied}              // overlap contains L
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

TEST(OrderBookSyncTest, SpotRejectedLPlusOneBridgeRetainsBufferedEvents) {
    OrderBook book;
    book.update_level(Side::Buy, 77.0, 7.0);
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101)), SyncResult::Buffered);

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotNotBridged);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_FALSE(sync.is_in_sync());
    EXPECT_EQ(book.get_best_bid()->price, 77.0);

    // With L=100, the original [101,101] event is encountered first and still
    // prevents the later event from bridging. With L=101 it is stale, allowing
    // the following [100,102] event to bridge.
    ASSERT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102, {{111.0, 4.0}})),
              SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotNotBridged);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_FALSE(sync.is_in_sync());
    EXPECT_EQ(book.get_best_bid()->price, 77.0);

    EXPECT_EQ(sync.apply_snapshot(snapshot(101)), SyncResult::Applied);
    EXPECT_EQ(sync.state(), SyncState::InSync);
    EXPECT_EQ(sync.last_applied_update_id(), 102u);
    EXPECT_EQ(book.get_best_bid()->price, 111.0);
}

TEST(OrderBookSyncTest, SpotMaximumSnapshotIdDoesNotWrapBridgeArithmetic) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    const auto max_id = std::numeric_limits<std::uint64_t>::max();
    sync.process_depth_event(event("BTCUSDT", max_id, max_id));
    EXPECT_EQ(sync.apply_snapshot(snapshot(max_id)), SyncResult::SnapshotNotBridged);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_FALSE(book.get_best_bid().has_value());
}

TEST(OrderBookSyncTest, SpotGapAfterBridgeRequiresRecoveryAndPublishesNothing) {
    OrderBook book;
    book.update_level(Side::Buy, 77.0, 7.0);
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    sync.process_depth_event(event("BTCUSDT", 100, 102, {{110.0, 1.0}}));
    sync.process_depth_event(event("BTCUSDT", 105, 106, {{120.0, 1.0}}));

    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 200, 201)), SyncResult::Buffered);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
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
    sync.process_depth_event(event("BTCUSDT", 100, 102, {{101.0, 3.0}}));
    sync.process_depth_event(event("BTCUSDT", 103, 104, {{102.0, 4.0}}, {}, 102));
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 104u);

    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 105, 106, {}, {{102.0, 0.0}}, 104)),
              SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 106u);
    EXPECT_FALSE(book.get_best_ask()->price == 102.0);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 107, 108, {}, {}, 105)),
              SyncResult::RecoveryRequired);
}

TEST(OrderBookSyncTest, FuturesDiscardsBelowSnapshotAndRetainsEqualId) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    sync.process_depth_event(event("BTCUSDT", 90, 99));
    sync.process_depth_event(event("BTCUSDT", 100, 100, {{100.0, 5.0}}));
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.last_applied_update_id(), 100u);
    EXPECT_EQ(book.get_best_bid()->quantity, 1.0); // Snapshot already includes update 100.
}

TEST(OrderBookSyncTest, FuturesFailedBridgePreservesBufferStateAndVisibleBook) {
    OrderBook book;
    book.update_level(Side::Buy, 77.0, 7.0);
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    sync.process_depth_event(event("BTCUSDT", 105, 108));

    EXPECT_EQ(sync.apply_snapshot(snapshot(100)), SyncResult::SnapshotNotBridged);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(book.get_best_bid()->price, 77.0);
    EXPECT_EQ(sync.apply_snapshot(snapshot(106)), SyncResult::Applied);
}

TEST(OrderBookSyncTest, FuturesPuMismatchDuringReplayRejectsCandidate) {
    OrderBook book;
    book.update_level(Side::Buy, 77.0, 7.0);
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    sync.process_depth_event(event("BTCUSDT", 100, 102));
    sync.process_depth_event(event("BTCUSDT", 103, 105, {{120.0, 1.0}}, {}, 101));

    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::RecoveryRequired);
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_NE(book.get_best_bid() ? book.get_best_bid()->price : 0.0, 120.0);
}

TEST(OrderBookSyncTest, FuturesPuMismatchAboveOrBelowExpectedRequiresRecovery) {
    for (const auto wrong_previous : {99u, 101u}) {
        OrderBook book;
        OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
        sync.process_depth_event(event("BTCUSDT", 100, 100));
        ASSERT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 102, {}, {}, wrong_previous)),
                  SyncResult::RecoveryRequired);
        EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    }
}

TEST(OrderBookSyncTest, FuturesNewerLiveEventRequiresPu) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::UsdMFutures, book);
    sync.process_depth_event(event("BTCUSDT", 100, 100));
    ASSERT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 101, 101)),
              SyncResult::RecoveryRequired);
}

TEST(OrderBookSyncTest, InvalidSnapshotHasNoSideEffects) {
    OrderBook book;
    book.update_level(Side::Buy, 77.0, 7.0);
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    sync.process_depth_event(event("BTCUSDT", 100, 102));
    auto invalid = snapshot();
    invalid.asks[0].price = std::numeric_limits<double>::quiet_NaN();

    EXPECT_EQ(sync.apply_snapshot(invalid), SyncResult::InvalidSnapshot);
    EXPECT_EQ(sync.state(), SyncState::Buffering);
    EXPECT_EQ(sync.last_applied_update_id(), 0u);
    EXPECT_EQ(book.get_best_bid()->price, 77.0);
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

TEST(OrderBookSyncTest, BufferOverflowInvalidatesAndNextEventsAreBuffered) {
    OrderBook book;
    OrderBookSync sync("BTCUSDT", MarketType::Spot, book);
    for (std::size_t i = 0; i < 5000; ++i) {
        EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 1, 1)), SyncResult::Buffered);
    }
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 1, 1)), SyncResult::RecoveryRequired);
    EXPECT_EQ(sync.state(), SyncState::RecoveryRequired);
    EXPECT_EQ(sync.process_depth_event(event("BTCUSDT", 100, 102)), SyncResult::Buffered);
    EXPECT_EQ(sync.apply_snapshot(snapshot()), SyncResult::Applied);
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
    eth.process_depth_event(event("ETHUSDT", 100, 100));
    EXPECT_EQ(btc.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(eth.apply_snapshot(snapshot()), SyncResult::Applied);
    EXPECT_EQ(btc.process_depth_event(event("BTCUSDT", 102, 102)), SyncResult::Applied);
    EXPECT_EQ(eth.process_depth_event(event("ETHUSDT", 101, 101, {}, {}, 100)),
              SyncResult::Applied);
    EXPECT_EQ(btc.last_applied_update_id(), 102u);
    EXPECT_EQ(eth.last_applied_update_id(), 101u);
}

} // namespace
