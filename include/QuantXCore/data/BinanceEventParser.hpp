#pragma once

#include <cstdint>
#include <optional>

#include <nlohmann/json.hpp>

#include "QuantXCore/data/MarketEvent.hpp"

namespace QuantXCore::data {

[[nodiscard]] std::optional<TradeEvent> parse_binance_agg_trade(
    const nlohmann::json& data,
    std::int64_t received_time_ms);

[[nodiscard]] std::optional<BookTickerEvent> parse_binance_book_ticker(
    const nlohmann::json& data,
    std::int64_t received_time_ms);

[[nodiscard]] std::optional<DepthEvent> parse_binance_depth_update(
    const nlohmann::json& data,
    std::int64_t received_time_ms);

} // namespace QuantXCore::data
