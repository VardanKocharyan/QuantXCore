#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "QuantXCore/data/OrderBook.hpp"

namespace QuantXCore::data {

/**
 * Exchange timestamps are Unix epoch milliseconds. Receive timestamps, when
 * populated, are local Unix epoch milliseconds captured by the application;
 * they are kept separate from exchange-provided times.
 */
struct TradeEvent {
    std::string symbol;
    std::optional<std::int64_t> event_time_ms;
    std::optional<std::int64_t> trade_time_ms;
    std::optional<std::int64_t> received_time_ms;
    double price{0.0};
    double quantity{0.0};
    bool is_buyer_maker{false};
    std::optional<std::uint64_t> aggregate_trade_id;
    std::optional<std::uint64_t> first_trade_id;
    std::optional<std::uint64_t> last_trade_id;
};

/** Best bid and ask observation, distinct from an executed trade. */
struct BookTickerEvent {
    std::string symbol;
    std::optional<std::int64_t> event_time_ms;
    std::optional<std::int64_t> received_time_ms;
    double bid_price{0.0};
    double bid_quantity{0.0};
    double ask_price{0.0};
    double ask_quantity{0.0};
    std::optional<std::uint64_t> update_id;
};

/** One Binance L2 depth delta, with update IDs retained for synchronization. */
struct DepthEvent {
    std::string event_type{"depthUpdate"};
    std::optional<std::int64_t> event_time_ms;
    std::optional<std::int64_t> received_time_ms;
    std::string symbol;
    std::uint64_t first_update_id{0};  ///< Binance U
    std::uint64_t final_update_id{0};  ///< Binance u
    std::optional<std::uint64_t> pu_update_id;  ///< Binance pu, when provided
    std::vector<PriceLevel> bids;
    std::vector<PriceLevel> asks;
};

using MarketEvent = std::variant<TradeEvent, BookTickerEvent, DepthEvent>;

} // namespace QuantXCore::data
