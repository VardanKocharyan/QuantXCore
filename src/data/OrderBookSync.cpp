#include "QuantXCore/data/OrderBookSync.hpp"

#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <utility>

namespace QuantXCore::data {

using json = nlohmann::json;

namespace {

bool valid_price_levels(const std::vector<PriceLevel>& levels) noexcept {
    for (const auto& level : levels) {
        if (!std::isfinite(level.price) || level.price <= 0.0 ||
            !std::isfinite(level.quantity) || level.quantity < 0.0) {
            return false;
        }
    }
    return true;
}

OrderBookDelta to_delta(const DepthEvent& event) {
    return OrderBookDelta{event.bids, event.asks};
}

} // namespace

OrderBookSync::OrderBookSync(std::string symbol, config::MarketType market,
                             OrderBook& target_book)
    : symbol_(std::move(symbol)), market_(market), book_(target_book) {}

bool OrderBookSync::valid_levels(const std::vector<PriceLevel>& bids,
                                 const std::vector<PriceLevel>& asks) const noexcept {
    return valid_price_levels(bids) && valid_price_levels(asks);
}

SyncResult OrderBookSync::require_recovery() {
    book_.clear();
    buffer_.clear();
    last_applied_update_id_ = 0;
    state_ = SyncState::RecoveryRequired;
    return SyncResult::RecoveryRequired;
}

SyncResult OrderBookSync::process_depth_event(const DepthEvent& event) {
    std::lock_guard<std::mutex> lock(sync_mutex_);

    if (event.symbol != symbol_) {
        return SyncResult::IgnoredWrongSymbol;
    }
    if (event.event_type != "depthUpdate" ||
        event.first_update_id > event.final_update_id ||
        !valid_levels(event.bids, event.asks)) {
        return require_recovery();
    }

    if (state_ != SyncState::InSync) {
        if (buffer_.size() >= kMaxBufferSize) {
            return require_recovery();
        }
        buffer_.push_back(event);
        return SyncResult::Buffered;
    }

    if (event.final_update_id <= last_applied_update_id_) {
        return SyncResult::IgnoredStale;
    }

    if (market_ == config::MarketType::Spot) {
        if (last_applied_update_id_ == std::numeric_limits<std::uint64_t>::max() ||
            event.first_update_id > last_applied_update_id_ + 1) {
            return require_recovery();
        }
    } else {
        if (!event.pu_update_id || *event.pu_update_id != last_applied_update_id_) {
            return require_recovery();
        }
    }

    book_.apply_delta(to_delta(event));
    last_applied_update_id_ = event.final_update_id;
    return SyncResult::Applied;
}

bool OrderBookSync::process_json_payload(const std::string& json_str) {
    try {
        auto j = json::parse(json_str);
        if (j.contains("data")) j = j.at("data");
        if (!j.is_object() || !j.contains("e") || j.at("e") != "depthUpdate") {
            return false;
        }

        DepthEvent event;
        event.event_type = j.at("e").get<std::string>();
        if (j.contains("E")) event.event_time_ms = j.at("E").get<std::int64_t>();
        event.symbol = j.at("s").get<std::string>();
        event.first_update_id = j.at("U").get<std::uint64_t>();
        event.final_update_id = j.at("u").get<std::uint64_t>();
        if (j.contains("pu")) event.pu_update_id = j.at("pu").get<std::uint64_t>();

        const auto read_side = [](const json& side, std::vector<PriceLevel>& out) {
            for (const auto& item : side) {
                out.push_back({std::stod(item.at(0).get<std::string>()),
                               std::stod(item.at(1).get<std::string>())});
            }
        };
        read_side(j.at("b"), event.bids);
        read_side(j.at("a"), event.asks);
        (void)process_depth_event(event);
        return true;
    } catch (...) {
        return false;
    }
}

SyncResult OrderBookSync::apply_snapshot(const DepthSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(sync_mutex_);

    if (!valid_levels(snapshot.bids, snapshot.asks)) {
        return SyncResult::InvalidSnapshot;
    }

    std::size_t bridge_index = buffer_.size();
    for (std::size_t i = 0; i < buffer_.size(); ++i) {
        const auto& event = buffer_[i];
        if (market_ == config::MarketType::Spot) {
            if (event.final_update_id <= snapshot.last_update_id) continue;
            if (snapshot.last_update_id == std::numeric_limits<std::uint64_t>::max()) {
                return SyncResult::SnapshotNotBridged;
            }
            const auto expected = snapshot.last_update_id + 1;
            if (event.first_update_id > expected || event.final_update_id < expected) {
                return SyncResult::SnapshotNotBridged;
            }
        } else {
            if (event.final_update_id < snapshot.last_update_id) continue;
            if (event.first_update_id > snapshot.last_update_id ||
                event.final_update_id < snapshot.last_update_id) {
                return SyncResult::SnapshotNotBridged;
            }
        }
        bridge_index = i;
        break;
    }

    if (bridge_index == buffer_.size()) {
        return SyncResult::SnapshotNotBridged;
    }

    std::vector<OrderBookDelta> replay;
    replay.reserve(buffer_.size() - bridge_index);
    std::uint64_t validated_id = snapshot.last_update_id;
    for (std::size_t i = bridge_index; i < buffer_.size(); ++i) {
        const auto& event = buffer_[i];
        if (event.symbol != symbol_ || event.event_type != "depthUpdate" ||
            event.first_update_id > event.final_update_id ||
            !valid_levels(event.bids, event.asks)) {
            return require_recovery();
        }

        if (event.final_update_id <= validated_id) continue;
        if (market_ == config::MarketType::Spot) {
            if (validated_id == std::numeric_limits<std::uint64_t>::max() ||
                event.first_update_id > validated_id + 1) {
                return require_recovery();
            }
        } else if (i != bridge_index &&
                   (!event.pu_update_id || *event.pu_update_id != validated_id)) {
            return require_recovery();
        }

        replay.push_back(to_delta(event));
        validated_id = event.final_update_id;
    }

    book_.replace_and_replay(snapshot.bids, snapshot.asks, replay);
    last_applied_update_id_ = validated_id;
    buffer_.clear();
    state_ = SyncState::InSync;
    return SyncResult::Applied;
}

void OrderBookSync::reset() {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    state_ = SyncState::Buffering;
    last_applied_update_id_ = 0;
    buffer_.clear();
    book_.clear();
}

SyncState OrderBookSync::state() const noexcept {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    return state_;
}

bool OrderBookSync::is_in_sync() const noexcept {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    return state_ == SyncState::InSync;
}

std::uint64_t OrderBookSync::last_applied_update_id() const noexcept {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    return last_applied_update_id_;
}

} // namespace QuantXCore::data
