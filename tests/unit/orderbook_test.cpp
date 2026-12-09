#include "QuantXCore/data/OrderBook.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <stdexcept>
#include <thread>
#include <vector>

using QuantXCore::data::OrderBook;
using QuantXCore::data::OrderBookDelta;
using QuantXCore::data::PriceLevel;
using QuantXCore::data::Side;

namespace {

// ---------------------------------------------------------------------
// Empty book behavior
// ---------------------------------------------------------------------

TEST(OrderBookTest, EmptyBookHasNoBestBidOrAsk) {
    OrderBook book;
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_FALSE(book.get_best_ask().has_value());
}

TEST(OrderBookTest, EmptyBookHasNoSpreadOrMidOrMicroPrice) {
    OrderBook book;
    EXPECT_FALSE(book.get_spread().has_value());
    EXPECT_FALSE(book.get_mid_price().has_value());
    EXPECT_FALSE(book.get_micro_price().has_value());
}

TEST(OrderBookTest, EmptyBookImbalanceIsZero) {
    OrderBook book;
    EXPECT_DOUBLE_EQ(book.get_imbalance(), 0.0);
    EXPECT_DOUBLE_EQ(book.get_imbalance(5), 0.0);
}

TEST(OrderBookTest, EmptyBookDepthQueriesReturnEmptyVectors) {
    OrderBook book;
    EXPECT_TRUE(book.get_bids().empty());
    EXPECT_TRUE(book.get_asks().empty());
}

TEST(OrderBookTest, OneSidedBookHasNoSpreadMidOrMicroPrice) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);

    EXPECT_TRUE(book.get_best_bid().has_value());
    EXPECT_FALSE(book.get_best_ask().has_value());
    EXPECT_FALSE(book.get_spread().has_value());
    EXPECT_FALSE(book.get_mid_price().has_value());
    EXPECT_FALSE(book.get_micro_price().has_value());
}

// ---------------------------------------------------------------------
// Level insertion, update, sorting
// ---------------------------------------------------------------------

TEST(OrderBookTest, InsertSingleBidBecomesBestBid) {
    OrderBook book;
    book.update_level(Side::Buy, 99.5, 2.0);

    auto best = book.get_best_bid();
    ASSERT_TRUE(best.has_value());
    EXPECT_DOUBLE_EQ(best->price, 99.5);
    EXPECT_DOUBLE_EQ(best->quantity, 2.0);
}

TEST(OrderBookTest, InsertSingleAskBecomesBestAsk) {
    OrderBook book;
    book.update_level(Side::Sell, 101.0, 3.0);

    auto best = book.get_best_ask();
    ASSERT_TRUE(best.has_value());
    EXPECT_DOUBLE_EQ(best->price, 101.0);
    EXPECT_DOUBLE_EQ(best->quantity, 3.0);
}

TEST(OrderBookTest, BidsAreSortedDescending) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Buy, 102.0, 1.0);
    book.update_level(Side::Buy, 101.0, 1.0);

    auto bids = book.get_bids();
    ASSERT_EQ(bids.size(), 3u);
    EXPECT_DOUBLE_EQ(bids[0].price, 102.0);
    EXPECT_DOUBLE_EQ(bids[1].price, 101.0);
    EXPECT_DOUBLE_EQ(bids[2].price, 100.0);
}

TEST(OrderBookTest, AsksAreSortedAscending) {
    OrderBook book;
    book.update_level(Side::Sell, 105.0, 1.0);
    book.update_level(Side::Sell, 103.0, 1.0);
    book.update_level(Side::Sell, 104.0, 1.0);

    auto asks = book.get_asks();
    ASSERT_EQ(asks.size(), 3u);
    EXPECT_DOUBLE_EQ(asks[0].price, 103.0);
    EXPECT_DOUBLE_EQ(asks[1].price, 104.0);
    EXPECT_DOUBLE_EQ(asks[2].price, 105.0);
}

TEST(OrderBookTest, UpdatingExistingLevelOverwritesQuantity) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Buy, 100.0, 5.0);

    auto best = book.get_best_bid();
    ASSERT_TRUE(best.has_value());
    EXPECT_DOUBLE_EQ(best->price, 100.0);
    EXPECT_DOUBLE_EQ(best->quantity, 5.0);
    EXPECT_EQ(book.bid_level_count(), 1u);
}

// ---------------------------------------------------------------------
// Zero-quantity removal
// ---------------------------------------------------------------------

TEST(OrderBookTest, ZeroQuantityRemovesBidLevel) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    ASSERT_EQ(book.bid_level_count(), 1u);

    book.update_level(Side::Buy, 100.0, 0.0);
    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());
}

TEST(OrderBookTest, ZeroQuantityRemovesAskLevel) {
    OrderBook book;
    book.update_level(Side::Sell, 100.0, 1.0);
    ASSERT_EQ(book.ask_level_count(), 1u);

    book.update_level(Side::Sell, 100.0, 0.0);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_ask().has_value());
}

TEST(OrderBookTest, RemovingNonExistentLevelIsNoOp) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    // Removing a price that was never inserted should not throw or affect
    // existing levels.
    book.update_level(Side::Buy, 999.0, 0.0);
    EXPECT_EQ(book.bid_level_count(), 1u);
}

TEST(OrderBookTest, RejectsNegativeQuantityInUpdateLevel) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    EXPECT_THROW(book.update_level(Side::Buy, 100.0, -1.0), std::invalid_argument);
    EXPECT_EQ(book.bid_level_count(), 1u);
    ASSERT_TRUE(book.get_best_bid().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_bid()->price, 100.0);
    EXPECT_DOUBLE_EQ(book.get_best_bid()->quantity, 1.0);
}

TEST(OrderBookTest, RemovingOnlyBestLevelPromotesNextLevel) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Buy, 101.0, 1.0);

    book.update_level(Side::Buy, 101.0, 0.0);

    auto best = book.get_best_bid();
    ASSERT_TRUE(best.has_value());
    EXPECT_DOUBLE_EQ(best->price, 100.0);
}

// ---------------------------------------------------------------------
// clear()
// ---------------------------------------------------------------------

TEST(OrderBookTest, ClearResetsBookToEmpty) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 101.0, 1.0);

    book.clear();

    EXPECT_EQ(book.bid_level_count(), 0u);
    EXPECT_EQ(book.ask_level_count(), 0u);
    EXPECT_FALSE(book.get_best_bid().has_value());
    EXPECT_FALSE(book.get_best_ask().has_value());
}

// ---------------------------------------------------------------------
// Spread / mid-price
// ---------------------------------------------------------------------

TEST(OrderBookTest, SpreadIsAskMinusBid) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 100.5, 1.0);

    auto spread = book.get_spread();
    ASSERT_TRUE(spread.has_value());
    EXPECT_DOUBLE_EQ(*spread, 0.5);
}

TEST(OrderBookTest, MidPriceIsAverageOfBestBidAndAsk) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 102.0, 1.0);

    auto mid = book.get_mid_price();
    ASSERT_TRUE(mid.has_value());
    EXPECT_DOUBLE_EQ(*mid, 101.0);
}

// ---------------------------------------------------------------------
// Micro-price
// ---------------------------------------------------------------------

TEST(OrderBookTest, MicroPriceWeightsTowardsLargerOppositeVolume) {
    OrderBook book;
    // Bid 100 @ qty 1, Ask 102 @ qty 3
    // Micro = (100 * 3 + 102 * 1) / (1 + 3) = (300 + 102) / 4 = 100.5
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 102.0, 3.0);

    auto micro = book.get_micro_price();
    ASSERT_TRUE(micro.has_value());
    EXPECT_DOUBLE_EQ(*micro, 100.5);
}

TEST(OrderBookTest, MicroPriceEqualsMidPriceWhenVolumesEqual) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 5.0);
    book.update_level(Side::Sell, 102.0, 5.0);

    auto micro = book.get_micro_price();
    auto mid = book.get_mid_price();
    ASSERT_TRUE(micro.has_value());
    ASSERT_TRUE(mid.has_value());
    EXPECT_DOUBLE_EQ(*micro, *mid);
}

// ---------------------------------------------------------------------
// Imbalance
// ---------------------------------------------------------------------

TEST(OrderBookTest, ImbalanceIsPositiveWhenBidsDominate) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 8.0);
    book.update_level(Side::Sell, 101.0, 2.0);

    // (8 - 2) / (8 + 2) = 0.6
    EXPECT_DOUBLE_EQ(book.get_imbalance(), 0.6);
}

TEST(OrderBookTest, ImbalanceIsNegativeWhenAsksDominate) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 101.0, 9.0);

    // (1 - 9) / (1 + 9) = -0.8
    EXPECT_DOUBLE_EQ(book.get_imbalance(), -0.8);
}

TEST(OrderBookTest, ImbalanceIsZeroWhenBalanced) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 5.0);
    book.update_level(Side::Sell, 101.0, 5.0);

    EXPECT_DOUBLE_EQ(book.get_imbalance(), 0.0);
}

TEST(OrderBookTest, ImbalanceRespectsDepthCutoff) {
    OrderBook book;
    // Top 2 bid levels: 10 + 10 = 20. Deep level (not counted at depth=2): 100.
    book.update_level(Side::Buy, 100.0, 10.0);
    book.update_level(Side::Buy, 99.0, 10.0);
    book.update_level(Side::Buy, 98.0, 100.0);

    book.update_level(Side::Sell, 101.0, 10.0);
    book.update_level(Side::Sell, 102.0, 10.0);

    // At depth=2: bid_vol=20, ask_vol=20 -> imbalance 0.
    EXPECT_DOUBLE_EQ(book.get_imbalance(2), 0.0);

    // At depth=5 (includes deep bid level): bid_vol=120, ask_vol=20
    // -> (120-20)/(140) = 100/140
    EXPECT_NEAR(book.get_imbalance(5), 100.0 / 140.0, 1e-12);
}

TEST(OrderBookTest, ImbalanceWithOnlyBidsIsOne) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 5.0);
    EXPECT_DOUBLE_EQ(book.get_imbalance(), 1.0);
}

TEST(OrderBookTest, ImbalanceWithOnlyAsksIsNegativeOne) {
    OrderBook book;
    book.update_level(Side::Sell, 100.0, 5.0);
    EXPECT_DOUBLE_EQ(book.get_imbalance(), -1.0);
}

// ---------------------------------------------------------------------
// Depth-limited get_bids / get_asks
// ---------------------------------------------------------------------

TEST(OrderBookTest, GetBidsRespectsRequestedDepth) {
    OrderBook book;
    for (double p = 100.0; p < 110.0; p += 1.0) {
        book.update_level(Side::Buy, p, 1.0);
    }
    ASSERT_EQ(book.bid_level_count(), 10u);

    auto top3 = book.get_bids(3);
    ASSERT_EQ(top3.size(), 3u);
    EXPECT_DOUBLE_EQ(top3[0].price, 109.0);
    EXPECT_DOUBLE_EQ(top3[1].price, 108.0);
    EXPECT_DOUBLE_EQ(top3[2].price, 107.0);
}

TEST(OrderBookTest, GetAsksRespectsRequestedDepth) {
    OrderBook book;
    for (double p = 100.0; p < 110.0; p += 1.0) {
        book.update_level(Side::Sell, p, 1.0);
    }
    ASSERT_EQ(book.ask_level_count(), 10u);

    auto top3 = book.get_asks(3);
    ASSERT_EQ(top3.size(), 3u);
    EXPECT_DOUBLE_EQ(top3[0].price, 100.0);
    EXPECT_DOUBLE_EQ(top3[1].price, 101.0);
    EXPECT_DOUBLE_EQ(top3[2].price, 102.0);
}

TEST(OrderBookTest, DepthGreaterThanAvailableLevelsReturnsAllLevels) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Buy, 99.0, 1.0);

    auto bids = book.get_bids(100);
    EXPECT_EQ(bids.size(), 2u);
}

TEST(OrderBookTest, ApplyDeltaAtomicallyHandlesBothSidesAndPreservesEmptySide) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 101.0, 2.0);

    book.apply_delta(OrderBookDelta{{{102.0, 3.0}}, {}});
    ASSERT_EQ(book.get_best_bid()->price, 102.0);
    ASSERT_EQ(book.get_best_ask()->price, 101.0);
    EXPECT_EQ(book.get_bids().size(), 2u);

    book.apply_delta(OrderBookDelta{{{102.0, 0.0}}, {{101.0, 4.0}}});
    EXPECT_EQ(book.get_best_bid()->price, 100.0);
    EXPECT_EQ(book.get_best_ask()->quantity, 4.0);
}

TEST(OrderBookTest, RejectsNegativeQuantityInBatchOperations) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 101.0, 2.0);

    EXPECT_THROW(book.apply_delta(OrderBookDelta{{{100.0, -0.5}}, {}}),
                 std::invalid_argument);
    EXPECT_EQ(book.get_bids(2), (std::vector<PriceLevel>{{100.0, 1.0}}));
    EXPECT_EQ(book.get_asks(2), (std::vector<PriceLevel>{{101.0, 2.0}}));

    EXPECT_THROW(book.replace_and_replay({{99.0, 1.0}}, {{102.0, -0.1}}, {}),
                 std::invalid_argument);
    EXPECT_EQ(book.get_bids(2), (std::vector<PriceLevel>{{100.0, 1.0}}));
    EXPECT_EQ(book.get_asks(2), (std::vector<PriceLevel>{{101.0, 2.0}}));
}

TEST(OrderBookTest, ApplyDeltaInvalidInputLeavesBothSidesUnchanged) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 101.0, 2.0);

    EXPECT_THROW(book.apply_delta(OrderBookDelta{{{99.0, 3.0}}, {{0.0, 1.0}}}),
                 std::invalid_argument);
    EXPECT_EQ(book.get_bids(2), (std::vector<PriceLevel>{{100.0, 1.0}}));
    EXPECT_EQ(book.get_asks(2), (std::vector<PriceLevel>{{101.0, 2.0}}));
}

TEST(OrderBookTest, ReplaceAndReplayPublishesSnapshotAndAllDeltas) {
    OrderBook book;
    book.update_level(Side::Buy, 1.0, 1.0);

    book.replace_and_replay(
        {{100.0, 1.0}, {99.0, 2.0}}, {{102.0, 3.0}, {103.0, 4.0}},
        {OrderBookDelta{{{101.0, 5.0}}, {}},
         OrderBookDelta{{{99.0, 0.0}}, {{102.0, 0.0}}}});

    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{101.0, 5.0}, {100.0, 1.0}}));
    EXPECT_EQ(book.get_asks(5), (std::vector<PriceLevel>{{103.0, 4.0}}));
}

TEST(OrderBookTest, ReplaceAndReplayInvalidInputLeavesOldBookUnchanged) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 101.0, 2.0);

    EXPECT_THROW(book.replace_and_replay(
                     {{90.0, 1.0}}, {{91.0, 1.0}},
                     {OrderBookDelta{{}, {{std::numeric_limits<double>::quiet_NaN(), 2.0}}}}),
                 std::invalid_argument);
    EXPECT_EQ(book.get_bids(2), (std::vector<PriceLevel>{{100.0, 1.0}}));
    EXPECT_EQ(book.get_asks(2), (std::vector<PriceLevel>{{101.0, 2.0}}));
}

TEST(OrderBookTest, ReplaceAndReplayReadersSeeOnlyCompleteBooks) {
    OrderBook book;
    book.replace_and_replay({{100.0, 1.0}}, {{101.0, 1.0}}, {});
    std::atomic<bool> stop{false};
    std::atomic<bool> inconsistent{false};

    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed)) {
            const auto mid = book.get_mid_price();
            if (mid && *mid != 100.5 && *mid != 200.5) {
                inconsistent.store(true, std::memory_order_relaxed);
            }
        }
    });

    for (int i = 0; i < 1000; ++i) {
        if (i % 2 == 0) {
            book.replace_and_replay({{200.0, 1.0}}, {{201.0, 1.0}},
                                    {OrderBookDelta{{{200.0, 2.0}}, {}}});
        } else {
            book.replace_and_replay({{100.0, 1.0}}, {{101.0, 1.0}}, {});
        }
    }
    stop.store(true, std::memory_order_relaxed);
    reader.join();

    EXPECT_FALSE(inconsistent.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------------
// Concurrency smoke test
// ---------------------------------------------------------------------

TEST(OrderBookTest, ConcurrentReadsAndWritesDoNotCrashOrDeadlock) {
    OrderBook book;
    std::atomic<bool> stop{false};

    // Writer thread: continuously updates levels.
    std::thread writer([&]() {
        double price = 100.0;
        while (!stop.load(std::memory_order_relaxed)) {
            book.update_level(Side::Buy, price, 1.0);
            book.update_level(Side::Sell, price + 1.0, 1.0);
            price = (price >= 105.0) ? 100.0 : price + 1.0;
        }
    });

    // Reader threads: continuously query analytics.
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i) {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed)) {
                (void)book.get_best_bid();
                (void)book.get_best_ask();
                (void)book.get_spread();
                (void)book.get_mid_price();
                (void)book.get_micro_price();
                (void)book.get_imbalance(5);
                (void)book.get_bids(10);
                (void)book.get_asks(10);
            }
        });
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop.store(true, std::memory_order_relaxed);

    writer.join();
    for (auto& t : readers) {
        t.join();
    }

    // If we reach here without hanging or crashing, the shared_mutex-based
    // synchronization is behaving correctly under contention.
    SUCCEED();
}

// ---------------------------------------------------------------------
// MD-04: Input validation & exact-zero semantics
// ---------------------------------------------------------------------

TEST(OrderBookTest, UpdateLevelRejectsInvalidSidePriceAndQuantity) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 2.0);
    book.update_level(Side::Sell, 101.0, 3.0);

    const std::vector<PriceLevel> expected_bids{{100.0, 2.0}};
    const std::vector<PriceLevel> expected_asks{{101.0, 3.0}};

    for (const auto raw_side : std::array<std::uint8_t, 3>{2u, 42u, 255u}) {
        EXPECT_THROW(book.update_level(static_cast<Side>(raw_side), 100.0, 1.0),
                     std::invalid_argument);
        EXPECT_EQ(book.get_bids(5), expected_bids);
        EXPECT_EQ(book.get_asks(5), expected_asks);
    }

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const double denorm = std::numeric_limits<double>::denorm_min();

    const std::array<double, 6> bad_prices{0.0, -0.0, -1.0, qnan, inf, -inf};
    for (const double bad_price : bad_prices) {
        EXPECT_THROW(book.update_level(Side::Buy, bad_price, 1.0), std::invalid_argument);
        EXPECT_THROW(book.update_level(Side::Sell, bad_price, 0.0), std::invalid_argument);
        EXPECT_THROW(book.apply_delta(OrderBookDelta{{{bad_price, 0.0}}, {}}),
                     std::invalid_argument);
        EXPECT_THROW(book.replace_and_replay({{bad_price, 1.0}}, {}, {}),
                     std::invalid_argument);
        EXPECT_EQ(book.get_bids(5), expected_bids);
        EXPECT_EQ(book.get_asks(5), expected_asks);
    }

    const std::array<double, 6> bad_quantities{-denorm, -1e-12, -1.0, qnan, inf, -inf};
    for (const double bad_qty : bad_quantities) {
        EXPECT_THROW(book.update_level(Side::Buy, 100.0, bad_qty), std::invalid_argument);
        EXPECT_THROW(book.update_level(Side::Sell, 101.0, bad_qty), std::invalid_argument);
        EXPECT_THROW(book.apply_delta(OrderBookDelta{{}, {{101.0, bad_qty}}}),
                     std::invalid_argument);
        EXPECT_THROW(book.replace_and_replay({}, {{101.0, bad_qty}}, {}),
                     std::invalid_argument);
        EXPECT_EQ(book.get_bids(5), expected_bids);
        EXPECT_EQ(book.get_asks(5), expected_asks);
    }
}

TEST(OrderBookTest, ExactZeroAndNegativeZeroRemoveWhileSubEpsilonQuantitiesPersist) {
    const double denorm = std::numeric_limits<double>::denorm_min();
    OrderBook book;

    // Tiny positive quantities <= 1e-9 must be retained, not silently deleted.
    book.update_level(Side::Buy, 100.0, 1e-9);
    book.update_level(Side::Buy, 99.0, 1e-10);
    book.update_level(Side::Buy, 98.0, 1e-18);
    book.update_level(Side::Buy, 97.0, denorm);
    book.update_level(Side::Sell, 101.0, denorm);

    EXPECT_EQ(book.bid_level_count(), 4u);
    EXPECT_EQ(book.ask_level_count(), 1u);
    EXPECT_EQ(book.get_bids(4), (std::vector<PriceLevel>{
                                    {100.0, 1e-9},
                                    {99.0, 1e-10},
                                    {98.0, 1e-18},
                                    {97.0, denorm}}));
    EXPECT_EQ(book.get_asks(1), (std::vector<PriceLevel>{{101.0, denorm}}));

    // Both +0.0 and -0.0 delete levels in update_level().
    book.update_level(Side::Buy, 100.0, 0.0);
    book.update_level(Side::Buy, 99.0, -0.0);
    EXPECT_EQ(book.bid_level_count(), 2u);
    EXPECT_DOUBLE_EQ(book.get_best_bid()->price, 98.0);

    // Same exact-zero semantics in apply_delta().
    book.apply_delta(OrderBookDelta{{{98.0, -0.0}, {96.0, 1e-12}}, {{101.0, 0.0}}});
    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{97.0, denorm}, {96.0, 1e-12}}));
    EXPECT_EQ(book.ask_level_count(), 0u);

    // Same exact-zero semantics in replace_and_replay().
    book.replace_and_replay(
        {{100.0, 1e-12}, {99.0, denorm}, {98.0, -0.0}},
        {{102.0, 1e-15}, {103.0, 0.0}},
        {OrderBookDelta{{{100.0, -0.0}}, {{102.0, 1e-16}}}});
    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{99.0, denorm}}));
    EXPECT_EQ(book.get_asks(5), (std::vector<PriceLevel>{{102.0, 1e-16}}));
}

TEST(OrderBookTest, BatchOperationsEnforceLastWriteWinsAndRejectPoisonedDuplicates) {
    OrderBook book;
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Buy, 97.0, 6.0);
    book.update_level(Side::Sell, 102.0, 2.0);
    book.update_level(Side::Sell, 104.0, 5.0);

    // apply_delta: overwrite (1->2->4), live update->delete (97: 6->8->0, 104: 5->9->-0.0),
    // absent add->delete (99: 5->0, 103: 1->-0.0), delete->add (98: 0->3, 102: 0->7).
    book.apply_delta(OrderBookDelta{
        {{100.0, 2.0}, {100.0, 4.0},
         {97.0, 8.0}, {97.0, 0.0},
         {99.0, 5.0}, {99.0, 0.0},
         {98.0, 0.0}, {98.0, 3.0}},
        {{102.0, 0.0}, {102.0, 7.0},
         {104.0, 9.0}, {104.0, -0.0},
         {103.0, 1.0}, {103.0, -0.0}}});
    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{100.0, 4.0}, {98.0, 3.0}}));
    EXPECT_EQ(book.get_asks(5), (std::vector<PriceLevel>{{102.0, 7.0}}));

    // Poisoned earlier entry is NOT masked by a later valid duplicate at the same price.
    EXPECT_THROW(book.apply_delta(OrderBookDelta{{{100.0, -1.0}, {100.0, 9.0}}, {}}),
                 std::invalid_argument);
    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{100.0, 4.0}, {98.0, 3.0}}));
    EXPECT_EQ(book.get_asks(5), (std::vector<PriceLevel>{{102.0, 7.0}}));

    // replace_and_replay: valid last-write-wins across snapshot and deltas.
    book.replace_and_replay(
        {{100.0, 1.0}, {100.0, 2.0}, {99.0, 3.0}, {99.0, 0.0}},
        {{101.0, 4.0}, {101.0, 0.0}, {101.0, 5.0}},
        {OrderBookDelta{{{100.0, 6.0}, {100.0, 8.0}}, {{101.0, 9.0}}}});
    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{100.0, 8.0}}));
    EXPECT_EQ(book.get_asks(5), (std::vector<PriceLevel>{{101.0, 9.0}}));

    // Poisoned late replay entry leaves entire book unchanged.
    EXPECT_THROW(
        book.replace_and_replay(
            {{50.0, 1.0}},
            {{51.0, 1.0}},
            {OrderBookDelta{{{50.0, 2.0}}, {}},
             OrderBookDelta{{{50.0, -0.1}, {50.0, 3.0}}, {}}}),
        std::invalid_argument);
    EXPECT_EQ(book.get_bids(5), (std::vector<PriceLevel>{{100.0, 8.0}}));
    EXPECT_EQ(book.get_asks(5), (std::vector<PriceLevel>{{101.0, 9.0}}));
}

// ---------------------------------------------------------------------
// MD-04: Crossed and locked book semantics
// ---------------------------------------------------------------------

TEST(OrderBookTest, CrossedAndLockedBookSemanticsAndUncrossing) {
    OrderBook book;
    EXPECT_FALSE(book.is_crossed());

    // One-sided books are not crossed.
    book.update_level(Side::Buy, 105.0, 4.0);
    EXPECT_FALSE(book.is_crossed());
    book.clear();
    book.update_level(Side::Sell, 100.0, 2.0);
    EXPECT_FALSE(book.is_crossed());

    // Crossed book (best_bid > best_ask): stored faithfully, quote metrics nullopt, imbalance valid.
    book.update_level(Side::Buy, 105.0, 8.0);
    EXPECT_TRUE(book.is_crossed());
    ASSERT_TRUE(book.get_best_bid().has_value());
    ASSERT_TRUE(book.get_best_ask().has_value());
    EXPECT_DOUBLE_EQ(book.get_best_bid()->price, 105.0);
    EXPECT_DOUBLE_EQ(book.get_best_ask()->price, 100.0);
    EXPECT_FALSE(book.get_spread().has_value());
    EXPECT_FALSE(book.get_mid_price().has_value());
    EXPECT_FALSE(book.get_micro_price().has_value());
    EXPECT_DOUBLE_EQ(book.get_imbalance(), 0.6); // (8 - 2) / (8 + 2)

    // Locked book (best_bid == best_ask): not crossed, spread 0, mid/micro equal best_bid.
    book.update_level(Side::Buy, 105.0, 0.0);
    book.update_level(Side::Buy, 100.0, 1.0);
    book.update_level(Side::Sell, 100.0, 9.0);
    EXPECT_FALSE(book.is_crossed());
    ASSERT_TRUE(book.get_spread().has_value());
    ASSERT_TRUE(book.get_mid_price().has_value());
    ASSERT_TRUE(book.get_micro_price().has_value());
    EXPECT_DOUBLE_EQ(*book.get_spread(), 0.0);
    EXPECT_DOUBLE_EQ(*book.get_mid_price(), 100.0);
    EXPECT_DOUBLE_EQ(*book.get_micro_price(), 100.0);
    EXPECT_DOUBLE_EQ(book.get_imbalance(), -0.8);

    // Uncrossing restores positive spread and valid quote metrics.
    book.update_level(Side::Sell, 100.0, 0.0);
    book.update_level(Side::Sell, 102.0, 3.0);
    EXPECT_FALSE(book.is_crossed());
    EXPECT_DOUBLE_EQ(*book.get_spread(), 2.0);
    EXPECT_DOUBLE_EQ(*book.get_mid_price(), 101.0);
    EXPECT_DOUBLE_EQ(*book.get_micro_price(), 100.5);
}

// ---------------------------------------------------------------------
// MD-04: Numeric safety at extremes and subnormals
// ---------------------------------------------------------------------

TEST(OrderBookTest, PriceAnalyticsAreSafeAtNumericExtremesAndSubnormals) {
    const double dmax = std::numeric_limits<double>::max();
    const double denorm = std::numeric_limits<double>::denorm_min();

    // Large prices where (ask + bid) overflows.
    {
        OrderBook book;
        book.update_level(Side::Buy, 1e308, 1.0);
        book.update_level(Side::Sell, 1.5e308, 1.0);
        const auto spread = book.get_spread();
        const auto mid = book.get_mid_price();
        const auto micro = book.get_micro_price();
        ASSERT_TRUE(spread && mid && micro);
        EXPECT_TRUE(std::isfinite(*spread) && std::isfinite(*mid) && std::isfinite(*micro));
        EXPECT_DOUBLE_EQ(*spread, 0.5e308);
        EXPECT_DOUBLE_EQ(*mid, 1.25e308);
        EXPECT_EQ(*micro, *mid);
    }

    // Locked at DBL_MAX with DBL_MAX quantities.
    {
        OrderBook book;
        book.update_level(Side::Buy, dmax, dmax);
        book.update_level(Side::Sell, dmax, dmax);
        EXPECT_DOUBLE_EQ(*book.get_spread(), 0.0);
        EXPECT_DOUBLE_EQ(*book.get_mid_price(), dmax);
        EXPECT_DOUBLE_EQ(*book.get_micro_price(), dmax);
    }

    // Widest possible valid price span [denorm_min, DBL_MAX].
    {
        OrderBook book;
        book.update_level(Side::Buy, denorm, 1.0);
        book.update_level(Side::Sell, dmax, 3.0);
        const auto spread = book.get_spread();
        const auto mid = book.get_mid_price();
        const auto micro = book.get_micro_price();
        ASSERT_TRUE(spread && mid && micro);
        EXPECT_TRUE(std::isfinite(*spread) && std::isfinite(*mid) && std::isfinite(*micro));
        EXPECT_GE(*micro, denorm);
        EXPECT_LE(*micro, dmax);
    }

    // Product price * qty overflow (1e200 * 1e200).
    {
        OrderBook book;
        book.update_level(Side::Buy, 1e200, 1e200);
        book.update_level(Side::Sell, 2e200, 1e200);
        EXPECT_DOUBLE_EQ(*book.get_micro_price(), 1.5e200);
        EXPECT_EQ(*book.get_micro_price(), *book.get_mid_price());
    }

    // Denominator overflow (1e308 + 1e308) with normal and tiny prices.
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, 1e308);
        book.update_level(Side::Sell, 102.0, 1e308);
        EXPECT_DOUBLE_EQ(*book.get_micro_price(), 101.0);
    }
    {
        OrderBook book;
        book.update_level(Side::Buy, 1e-10, 1e308);
        book.update_level(Side::Sell, 2e-10, 1e308);
        EXPECT_DOUBLE_EQ(*book.get_micro_price(), 1.5e-10);
    }

    // Product underflow (1e-200 * 1e-200).
    {
        OrderBook book;
        book.update_level(Side::Buy, 1e-200, 1e-200);
        book.update_level(Side::Sell, 2e-200, 1e-200);
        EXPECT_DOUBLE_EQ(*book.get_micro_price(), 1.5e-200);
    }

    // Subnormal quantities preserve exact weighting.
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, denorm);
        book.update_level(Side::Sell, 102.0, 3.0 * denorm);
        EXPECT_DOUBLE_EQ(*book.get_micro_price(), 100.5);
    }

    // Extreme quantity ratio underflow: finite and bounded in [bid, ask].
    {
        OrderBook book;
        book.update_level(Side::Buy, denorm, 1e-20);
        book.update_level(Side::Sell, dmax, dmax);
        const auto micro = book.get_micro_price();
        ASSERT_TRUE(micro.has_value());
        EXPECT_TRUE(std::isfinite(*micro));
        EXPECT_GE(*micro, denorm);
        EXPECT_LE(*micro, dmax);

        book.update_level(Side::Buy, denorm, dmax);
        book.update_level(Side::Sell, dmax, 1e-20);
        const auto swapped_micro = book.get_micro_price();
        ASSERT_TRUE(swapped_micro.has_value());
        EXPECT_TRUE(std::isfinite(*swapped_micro));
        EXPECT_GE(*swapped_micro, denorm);
        EXPECT_LE(*swapped_micro, dmax);
    }

    // Reflection symmetry across binary exponent boundary (63.0 vs 65.0) using overflow-safe midpoint.
    {
        OrderBook book1;
        book1.update_level(Side::Buy, 63.0, 1e12);
        book1.update_level(Side::Sell, 65.0, 1.0);

        OrderBook book2;
        book2.update_level(Side::Buy, 63.0, 1.0);
        book2.update_level(Side::Sell, 65.0, 1e12);

        const auto mid = book1.get_mid_price();
        const auto m1 = book1.get_micro_price();
        const auto m2 = book2.get_micro_price();
        ASSERT_TRUE(mid && m1 && m2);
        EXPECT_DOUBLE_EQ(std::midpoint(*m1, *m2), *mid);
    }
}

TEST(OrderBookTest, ImbalanceIsSafeAtNumericExtremesSubnormalsAndZeroDepth) {
    const double dmax = std::numeric_limits<double>::max();
    const double denorm = std::numeric_limits<double>::denorm_min();

    // Two bids @ 1e308 vs one ask @ 1e308 -> +1/3 (previously NaN).
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, 1e308);
        book.update_level(Side::Buy, 99.0, 1e308);
        book.update_level(Side::Sell, 101.0, 1e308);
        const double imb = book.get_imbalance(5);
        EXPECT_TRUE(std::isfinite(imb));
        EXPECT_DOUBLE_EQ(imb, 1.0 / 3.0);
        EXPECT_EQ(book.get_imbalance(0), 0.0);
    }

    // Two bids @ 1e308 vs two asks @ 1e308 -> 0.0 (previously NaN).
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, 1e308);
        book.update_level(Side::Buy, 99.0, 1e308);
        book.update_level(Side::Sell, 101.0, 1e308);
        book.update_level(Side::Sell, 102.0, 1e308);
        EXPECT_EQ(book.get_imbalance(5), 0.0);
    }

    // 1.5e308 vs 1.0e308 -> +0.2 (previously silent 0.0 due to denom overflow).
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, 1.5e308);
        book.update_level(Side::Sell, 101.0, 1.0e308);
        EXPECT_DOUBLE_EQ(book.get_imbalance(5), 0.2);
    }

    // Multi-level subnormals.
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, 2.0 * denorm);
        book.update_level(Side::Buy, 99.0, 4.0 * denorm);
        book.update_level(Side::Sell, 101.0, 2.0 * denorm);
        EXPECT_DOUBLE_EQ(book.get_imbalance(5), 0.5);
    }

    // DBL_MAX paired with tiny quantities stays finite and in [-1, 1].
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, dmax);
        book.update_level(Side::Buy, 99.0, 1e-20);
        book.update_level(Side::Sell, 101.0, denorm);
        const double imb = book.get_imbalance(5);
        EXPECT_TRUE(std::isfinite(imb));
        EXPECT_DOUBLE_EQ(imb, 1.0);
    }

    // Order-preserving side swap guarantees exact negation.
    {
        OrderBook book;
        book.update_level(Side::Buy, 100.0, 1.3);
        book.update_level(Side::Buy, 99.0, 7.7);
        book.update_level(Side::Sell, 101.0, 2.5);
        book.update_level(Side::Sell, 102.0, 0.4);

        OrderBook mirror;
        mirror.update_level(Side::Buy, 100.0, 2.5);
        mirror.update_level(Side::Buy, 99.0, 0.4);
        mirror.update_level(Side::Sell, 101.0, 1.3);
        mirror.update_level(Side::Sell, 102.0, 7.7);

        EXPECT_EQ(mirror.get_imbalance(5), -book.get_imbalance(5));
    }
}

// ---------------------------------------------------------------------
// MD-04: Atomic apply_delta visibility & concurrent writer progress
// ---------------------------------------------------------------------

TEST(OrderBookTest, ApplyDeltaPublishesBothSidesAtomicallyToReaders) {
    OrderBook book;
    book.apply_delta(OrderBookDelta{{{100.0, 2.0}}, {{101.0, 2.0}}});

    std::atomic<bool> reader_ready{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> inconsistent{false};
    std::atomic<std::uint64_t> read_count{0};

    std::thread reader([&] {
        reader_ready.store(true, std::memory_order_release);
        while (!stop.load(std::memory_order_relaxed)) {
            if (book.is_crossed()) {
                inconsistent.store(true, std::memory_order_relaxed);
            }
            const auto spread = book.get_spread();
            const auto mid = book.get_mid_price();
            const auto micro = book.get_micro_price();
            if (!spread || !mid || !micro ||
                *spread != 1.0 ||
                (*mid != 100.5 && *mid != 200.5) ||
                (*micro != 100.5 && *micro != 200.5)) {
                inconsistent.store(true, std::memory_order_relaxed);
            }
            read_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    while (!reader_ready.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    for (int i = 0; i < 2000; ++i) {
        if (i % 2 == 0) {
            book.apply_delta(OrderBookDelta{
                {{100.0, 0.0}, {200.0, 2.0}},
                {{101.0, 0.0}, {201.0, 2.0}}});
        } else {
            book.apply_delta(OrderBookDelta{
                {{200.0, 0.0}, {100.0, 2.0}},
                {{201.0, 0.0}, {101.0, 2.0}}});
        }
    }

    stop.store(true, std::memory_order_relaxed);
    reader.join();
    EXPECT_GT(read_count.load(std::memory_order_relaxed), 0u);
    EXPECT_FALSE(inconsistent.load(std::memory_order_relaxed));
}

TEST(OrderBookTest, ConcurrentWritersMakeProgressWithoutStarvation) {
    OrderBook book;
    std::atomic<int> ready_threads{0};
    std::atomic<bool> go{false};
    std::atomic<bool> done{false};
    std::atomic<std::uint64_t> single_updates{0};
    std::atomic<std::uint64_t> read_count{0};
    std::atomic<bool> invariant_violation{false};

    std::thread single_writer([&] {
        ready_threads.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        double p = 100.0;
        while (!done.load(std::memory_order_relaxed)) {
            book.update_level(Side::Buy, p, 1.0);
            book.update_level(Side::Sell, p + 10.0, 2.0);
            p = (p >= 105.0) ? 100.0 : p + 1.0;
            single_updates.fetch_add(1, std::memory_order_relaxed);
        }
    });

    std::thread reader([&] {
        ready_threads.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!done.load(std::memory_order_relaxed)) {
            const auto spread = book.get_spread();
            if (spread && (!std::isfinite(*spread) || *spread < 0.0)) {
                invariant_violation.store(true, std::memory_order_relaxed);
            }
            const auto mid = book.get_mid_price();
            if (mid && !std::isfinite(*mid)) {
                invariant_violation.store(true, std::memory_order_relaxed);
            }
            const auto micro = book.get_micro_price();
            if (micro && !std::isfinite(*micro)) {
                invariant_violation.store(true, std::memory_order_relaxed);
            }
            const double imb = book.get_imbalance(5);
            if (!std::isfinite(imb) || imb < -1.0 || imb > 1.0) {
                invariant_violation.store(true, std::memory_order_relaxed);
            }
            const auto bids = book.get_bids(10);
            for (std::size_t i = 0; i < bids.size(); ++i) {
                if (!std::isfinite(bids[i].price) || bids[i].price <= 0.0 ||
                    !std::isfinite(bids[i].quantity) || bids[i].quantity <= 0.0 ||
                    (i > 0 && !(bids[i - 1].price > bids[i].price))) {
                    invariant_violation.store(true, std::memory_order_relaxed);
                }
            }
            const auto asks = book.get_asks(10);
            for (std::size_t i = 0; i < asks.size(); ++i) {
                if (!std::isfinite(asks[i].price) || asks[i].price <= 0.0 ||
                    !std::isfinite(asks[i].quantity) || asks[i].quantity <= 0.0 ||
                    (i > 0 && !(asks[i - 1].price < asks[i].price))) {
                    invariant_violation.store(true, std::memory_order_relaxed);
                }
            }
            read_count.fetch_add(1, std::memory_order_relaxed);
        }
    });

    while (ready_threads.load(std::memory_order_acquire) < 2) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);

    constexpr std::uint64_t kBatchCommits = 2000;
    std::uint64_t batch_commits = 0;
    for (std::uint64_t i = 0; i < kBatchCommits; ++i) {
        book.apply_delta(OrderBookDelta{
            {{95.0 + static_cast<double>(i % 5), (i % 3 == 0) ? 0.0 : 3.0}},
            {{120.0 + static_cast<double>(i % 5), (i % 4 == 0) ? 0.0 : 4.0}}});
        ++batch_commits;
    }

    done.store(true, std::memory_order_relaxed);
    single_writer.join();
    reader.join();

    EXPECT_EQ(batch_commits, kBatchCommits);
    EXPECT_GT(single_updates.load(std::memory_order_relaxed), 0u);
    EXPECT_GT(read_count.load(std::memory_order_relaxed), 0u);
    EXPECT_FALSE(invariant_violation.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------------
// MD-04: Deterministic property-based tests
// ---------------------------------------------------------------------

TEST(OrderBookPropertyTest, StatefulModelOracleAndStrongExceptionSafety) {
    std::mt19937_64 rng(0x0B00C00420260001ULL);
    OrderBook book;
    std::map<double, double, std::greater<double>> ref_bids;
    std::map<double, double> ref_asks;

    std::uniform_int_distribution<int> op_dist(0, 9);
    std::uniform_int_distribution<int> price_tick_dist(1, 20);
    std::uniform_int_distribution<int> zero_coin(0, 4);
    std::uniform_real_distribution<double> qty_dist(1e-12, 1e6);
    std::uniform_int_distribution<std::size_t> batch_len_dist(0, 6);

    const auto random_price = [&]() -> double {
        return 100.0 + 0.5 * static_cast<double>(price_tick_dist(rng));
    };
    const auto random_qty = [&]() -> double {
        const int draw = zero_coin(rng);
        if (draw == 0) return 0.0;
        if (draw == 1) return -0.0;
        return qty_dist(rng);
    };
    const auto apply_ref = [](auto& ref_map, double price, double qty) {
        if (qty == 0.0) {
            ref_map.erase(price);
        } else {
            ref_map.insert_or_assign(price, qty);
        }
    };

    const auto assert_matches_oracle = [&]() {
        EXPECT_EQ(book.bid_level_count(), ref_bids.size());
        EXPECT_EQ(book.ask_level_count(), ref_asks.size());

        std::vector<PriceLevel> expected_bids;
        for (const auto& [p, q] : ref_bids) expected_bids.push_back(PriceLevel{p, q});
        std::vector<PriceLevel> expected_asks;
        for (const auto& [p, q] : ref_asks) expected_asks.push_back(PriceLevel{p, q});

        EXPECT_EQ(book.get_bids(100), expected_bids);
        EXPECT_EQ(book.get_asks(100), expected_asks);

        if (ref_bids.empty()) {
            EXPECT_FALSE(book.get_best_bid().has_value());
        } else {
            ASSERT_TRUE(book.get_best_bid().has_value());
            EXPECT_EQ(*book.get_best_bid(), expected_bids.front());
        }
        if (ref_asks.empty()) {
            EXPECT_FALSE(book.get_best_ask().has_value());
        } else {
            ASSERT_TRUE(book.get_best_ask().has_value());
            EXPECT_EQ(*book.get_best_ask(), expected_asks.front());
        }

        const bool expected_crossed = !ref_bids.empty() && !ref_asks.empty() &&
                                      ref_bids.begin()->first > ref_asks.begin()->first;
        EXPECT_EQ(book.is_crossed(), expected_crossed);

        if (ref_bids.empty() || ref_asks.empty() || expected_crossed) {
            EXPECT_FALSE(book.get_spread().has_value());
            EXPECT_FALSE(book.get_mid_price().has_value());
            EXPECT_FALSE(book.get_micro_price().has_value());
        } else {
            const double bp = ref_bids.begin()->first;
            const double bq = ref_bids.begin()->second;
            const double ap = ref_asks.begin()->first;
            const double aq = ref_asks.begin()->second;

            const auto spread = book.get_spread();
            const auto mid = book.get_mid_price();
            const auto micro = book.get_micro_price();
            ASSERT_TRUE(spread && mid && micro);

            EXPECT_DOUBLE_EQ(*spread, ap - bp);
            EXPECT_DOUBLE_EQ(*mid, (bp + ap) / 2.0);

            // Non-tautological textbook formula oracle in safe mid-range.
            const long double ref_micro =
                (static_cast<long double>(bp) * static_cast<long double>(aq) +
                 static_cast<long double>(ap) * static_cast<long double>(bq)) /
                (static_cast<long double>(bq) + static_cast<long double>(aq));
            EXPECT_NEAR(*micro, static_cast<double>(ref_micro),
                        1e-12 * std::abs(static_cast<double>(ref_micro)));
            EXPECT_GE(*micro, bp);
            EXPECT_LE(*micro, ap);
        }

        for (const std::size_t d : std::array<std::size_t, 4>{0u, 1u, 5u, 25u}) {
            long double bvol = 0.0L;
            std::size_t n = 0;
            for (const auto& [p, q] : ref_bids) {
                if (n >= d) break;
                bvol += static_cast<long double>(q);
                ++n;
            }
            long double avol = 0.0L;
            n = 0;
            for (const auto& [p, q] : ref_asks) {
                if (n >= d) break;
                avol += static_cast<long double>(q);
                ++n;
            }
            const double ref_imb = (bvol + avol == 0.0L)
                ? 0.0
                : static_cast<double>((bvol - avol) / (bvol + avol));
            const double imb = book.get_imbalance(d);
            EXPECT_TRUE(std::isfinite(imb));
            EXPECT_GE(imb, -1.0);
            EXPECT_LE(imb, 1.0);
            EXPECT_NEAR(imb, ref_imb, 1e-12);
        }
    };

    const std::array<PriceLevel, 5> bad_levels{
        PriceLevel{0.0, 1.0},
        PriceLevel{-5.0, 1.0},
        PriceLevel{std::numeric_limits<double>::quiet_NaN(), 1.0},
        PriceLevel{100.0, -0.5},
        PriceLevel{100.0, std::numeric_limits<double>::infinity()},
    };

    for (int iter = 0; iter < 500; ++iter) {
        SCOPED_TRACE(iter);
        const int op = op_dist(rng);

        if (op <= 3) {
            const Side side = (op % 2 == 0) ? Side::Buy : Side::Sell;
            const double p = random_price();
            const double q = random_qty();
            book.update_level(side, p, q);
            if (side == Side::Buy) {
                apply_ref(ref_bids, p, q);
            } else {
                apply_ref(ref_asks, p, q);
            }
        } else if (op <= 6) {
            OrderBookDelta delta;
            const std::size_t nb = batch_len_dist(rng);
            const std::size_t na = batch_len_dist(rng);
            for (std::size_t i = 0; i < nb; ++i) {
                delta.bids.push_back(PriceLevel{random_price(), random_qty()});
            }
            for (std::size_t i = 0; i < na; ++i) {
                delta.asks.push_back(PriceLevel{random_price(), random_qty()});
            }
            book.apply_delta(delta);
            for (const auto& lv : delta.bids) apply_ref(ref_bids, lv.price, lv.quantity);
            for (const auto& lv : delta.asks) apply_ref(ref_asks, lv.price, lv.quantity);
        } else if (op == 7) {
            std::vector<PriceLevel> sb;
            std::vector<PriceLevel> sa;
            std::vector<OrderBookDelta> replays;
            const std::size_t nb = batch_len_dist(rng);
            const std::size_t na = batch_len_dist(rng);
            for (std::size_t i = 0; i < nb; ++i) sb.push_back({random_price(), random_qty()});
            for (std::size_t i = 0; i < na; ++i) sa.push_back({random_price(), random_qty()});
            const std::size_t nr = batch_len_dist(rng) % 3;
            for (std::size_t r = 0; r < nr; ++r) {
                OrderBookDelta d;
                d.bids.push_back({random_price(), random_qty()});
                d.asks.push_back({random_price(), random_qty()});
                replays.push_back(std::move(d));
            }
            book.replace_and_replay(sb, sa, replays);
            ref_bids.clear();
            ref_asks.clear();
            for (const auto& lv : sb) apply_ref(ref_bids, lv.price, lv.quantity);
            for (const auto& lv : sa) apply_ref(ref_asks, lv.price, lv.quantity);
            for (const auto& d : replays) {
                for (const auto& lv : d.bids) apply_ref(ref_bids, lv.price, lv.quantity);
                for (const auto& lv : d.asks) apply_ref(ref_asks, lv.price, lv.quantity);
            }
        } else if (op == 8) {
            book.clear();
            ref_bids.clear();
            ref_asks.clear();
        } else {
            // Interleaved invalid mutation must throw and leave live state untouched.
            const PriceLevel bad = bad_levels[static_cast<std::size_t>(iter) % bad_levels.size()];
            switch (iter % 4) {
                case 0:
                    EXPECT_THROW(book.update_level(static_cast<Side>(9), 100.0, 1.0),
                                 std::invalid_argument);
                    break;
                case 1:
                    EXPECT_THROW(book.update_level(Side::Buy, bad.price, bad.quantity),
                                 std::invalid_argument);
                    break;
                case 2:
                    EXPECT_THROW(
                        book.apply_delta(OrderBookDelta{
                            {{random_price(), random_qty()}, bad},
                            {{random_price(), random_qty()}}}),
                        std::invalid_argument);
                    break;
                default:
                    EXPECT_THROW(
                        book.replace_and_replay(
                            {{random_price(), random_qty()}},
                            {{random_price(), random_qty()}},
                            {OrderBookDelta{{}, {bad}}}),
                        std::invalid_argument);
                    break;
            }
        }

        assert_matches_oracle();
    }
}

TEST(OrderBookPropertyTest, ExtremeExponentAnalyticsInvariants) {
    std::mt19937_64 rng(0x0B00C00420260002ULL);
    std::uniform_real_distribution<double> mant_dist(0.5, 1.0);
    std::uniform_int_distribution<int> exp_dist(-1073, 1024);
    std::uniform_int_distribution<std::size_t> count_dist(0, 6);

    const auto random_extreme_positive = [&]() -> double {
        const int e = exp_dist(rng);
        double v = std::ldexp(mant_dist(rng), e);
        if (!std::isfinite(v)) {
            v = std::numeric_limits<double>::max();
        } else if (v <= 0.0) {
            v = std::numeric_limits<double>::denorm_min();
        }
        return v;
    };

    for (int iter = 0; iter < 500; ++iter) {
        SCOPED_TRACE(iter);
        OrderBook book;
        const std::size_t nb = count_dist(rng);
        const std::size_t na = count_dist(rng);

        for (std::size_t i = 0; i < nb; ++i) {
            book.update_level(Side::Buy, random_extreme_positive(), random_extreme_positive());
        }
        for (std::size_t i = 0; i < na; ++i) {
            book.update_level(Side::Sell, random_extreme_positive(), random_extreme_positive());
        }

        const auto best_bid = book.get_best_bid();
        const auto best_ask = book.get_best_ask();
        const bool crossed = best_bid && best_ask && best_bid->price > best_ask->price;
        EXPECT_EQ(book.is_crossed(), crossed);

        const auto spread = book.get_spread();
        const auto mid = book.get_mid_price();
        const auto micro = book.get_micro_price();

        if (!best_bid || !best_ask || crossed) {
            EXPECT_FALSE(spread.has_value());
            EXPECT_FALSE(mid.has_value());
            EXPECT_FALSE(micro.has_value());
        } else {
            ASSERT_TRUE(spread && mid && micro);
            EXPECT_TRUE(std::isfinite(*spread));
            EXPECT_TRUE(std::isfinite(*mid));
            EXPECT_TRUE(std::isfinite(*micro));
            EXPECT_GE(*spread, 0.0);
            EXPECT_GE(*mid, best_bid->price);
            EXPECT_LE(*mid, best_ask->price);
            EXPECT_GE(*micro, best_bid->price);
            EXPECT_LE(*micro, best_ask->price);
            if (best_bid->price == best_ask->price) {
                EXPECT_EQ(*spread, 0.0);
                EXPECT_EQ(*mid, best_bid->price);
                EXPECT_EQ(*micro, best_bid->price);
            }
            if (best_bid->quantity == best_ask->quantity) {
                EXPECT_EQ(*micro, *mid);
            }
        }

        // Order-preserving mirror book guarantees exact imbalance antisymmetry.
        const auto bids = book.get_bids(10);
        const auto asks = book.get_asks(10);
        OrderBook mirror;
        for (std::size_t i = 0; i < asks.size(); ++i) {
            mirror.update_level(Side::Buy, 1000.0 - static_cast<double>(i), asks[i].quantity);
        }
        for (std::size_t i = 0; i < bids.size(); ++i) {
            mirror.update_level(Side::Sell, 2000.0 + static_cast<double>(i), bids[i].quantity);
        }

        for (const std::size_t d : std::array<std::size_t, 4>{0u, 1u, 3u, 10u}) {
            const double imb = book.get_imbalance(d);
            const double mirror_imb = mirror.get_imbalance(d);
            EXPECT_TRUE(std::isfinite(imb));
            EXPECT_GE(imb, -1.0);
            EXPECT_LE(imb, 1.0);
            if (d == 0u || (bids.empty() && asks.empty())) {
                EXPECT_EQ(imb, 0.0);
            } else if (bids.empty()) {
                EXPECT_EQ(imb, -1.0);
            } else if (asks.empty()) {
                EXPECT_EQ(imb, 1.0);
            }
            EXPECT_EQ(mirror_imb, -imb);
        }
    }
}

} // namespace
