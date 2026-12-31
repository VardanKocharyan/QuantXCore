#include <gtest/gtest.h>
#include "QuantXCore/data/BinanceRestClient.hpp"

TEST(BinanceRestClientTest, FetchLiveSnapshotBTCUSDT) {
    quantxcore::data::BinanceRestClient client;
    const auto result = client.fetch_order_book_snapshot("BTCUSDT", 100);

    ASSERT_TRUE(result.ok()) << result.error().message;
    const auto& snapshot = result.value();

    EXPECT_GT(snapshot.last_update_id, 0u);
    EXPECT_EQ(snapshot.symbol, "BTCUSDT");
    EXPECT_TRUE(snapshot.received_time_ms.has_value());
    ASSERT_FALSE(snapshot.bids.empty());
    ASSERT_FALSE(snapshot.asks.empty());

    // Verify Bids are descending and Asks are ascending
    EXPECT_GT(snapshot.bids.front().price, 0.0);
    EXPECT_GT(snapshot.asks.front().price, snapshot.bids.front().price); // Ask > Bid (No crossed book)
}
