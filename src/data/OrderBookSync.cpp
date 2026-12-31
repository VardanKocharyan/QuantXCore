#include "QuantXCore/data/OrderBookSync.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace QuantXCore::data {

namespace {

[[nodiscard]] bool is_valid_symbol(std::string_view symbol) noexcept {
    if (symbol.empty()) {
        return false;
    }
    for (const char c : symbol) {
        const auto uc = static_cast<unsigned char>(c);
        // Require printable non-whitespace ASCII (0x21-0x7E); matches BinanceEventParser.
        if (uc <= 0x20U || uc >= 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool is_supported_market(config::MarketType market) noexcept {
    switch (market) {
        case config::MarketType::Spot:
        case config::MarketType::UsdMFutures:
            return true;
    }
    return false;
}

bool valid_price_levels(const std::vector<PriceLevel>& levels) noexcept {
    for (const auto& level : levels) {
        if (!std::isfinite(level.price) || level.price <= 0.0 ||
            !std::isfinite(level.quantity) || level.quantity < 0.0) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool spot_has_gap(std::uint64_t expected_prev_id,
                                          std::uint64_t first_update_id) noexcept {
    // True iff first_update_id > expected_prev_id + 1, without uint64_t wraparound.
    return expected_prev_id == std::numeric_limits<std::uint64_t>::max()
               ? true
               : first_update_id > expected_prev_id + 1;
}

OrderBookDelta to_delta(const DepthEvent& event) {
    return OrderBookDelta{event.bids, event.asks};
}

} // namespace

OrderBookSync::OrderBookSync(std::string symbol, config::MarketType market,
                             OrderBook& target_book)
    : symbol_(std::move(symbol)), market_(market), book_(target_book) {
    if (!is_valid_symbol(symbol_)) {
        throw std::invalid_argument(
            "OrderBookSync symbol must be non-empty printable ASCII without whitespace");
    }
    if (!is_supported_market(market_)) {
        throw std::invalid_argument("OrderBookSync market type is not supported");
    }
    if (book_.bid_level_count() != 0 || book_.ask_level_count() != 0) {
        throw std::invalid_argument("OrderBookSync requires an initially empty OrderBook");
    }
}

bool OrderBookSync::valid_levels(const std::vector<PriceLevel>& bids,
                                 const std::vector<PriceLevel>& asks) const noexcept {
    return valid_price_levels(bids) && valid_price_levels(asks);
}

SyncResult OrderBookSync::require_recovery(RecoveryReason reason) {
    book_.clear();
    buffer_.clear();
    last_applied_update_id_ = 0;
    state_ = SyncState::RecoveryRequired;
    recovery_reason_ = reason;
    return SyncResult::RecoveryRequired;
}

SyncResult OrderBookSync::process_depth_event(const DepthEvent& event) {
    std::lock_guard<std::mutex> lock(sync_mutex_);

    if (event.symbol != symbol_) {
        return SyncResult::IgnoredWrongSymbol;
    }
    if (state_ == SyncState::RecoveryRequired) {
        return SyncResult::RecoveryRequired;
    }
    if (event.event_type != "depthUpdate" ||
        event.first_update_id > event.final_update_id ||
        !valid_levels(event.bids, event.asks)) {
        return require_recovery(RecoveryReason::InvalidEvent);
    }
    if (market_ == config::MarketType::UsdMFutures) {
        if (!event.pu_update_id) {
            return require_recovery(RecoveryReason::MissingPreviousUpdateId);
        }
        if (*event.pu_update_id >= event.first_update_id) {
            return require_recovery(RecoveryReason::InvalidEvent);
        }
    }

    if (state_ == SyncState::Buffering) {
        if (!buffer_.empty() && event.final_update_id <= buffer_.back().final_update_id) {
            return SyncResult::IgnoredStale;
        }
        if (buffer_.size() >= kMaxBufferSize) {
            return require_recovery(RecoveryReason::BufferOverflow);
        }
        buffer_.push_back(event);
        return SyncResult::Buffered;
    }

    if (event.final_update_id <= last_applied_update_id_) {
        return SyncResult::IgnoredStale;
    }

    if (market_ == config::MarketType::Spot) {
        if (spot_has_gap(last_applied_update_id_, event.first_update_id)) {
            return require_recovery(RecoveryReason::SequenceGap);
        }
    } else if (*event.pu_update_id != last_applied_update_id_) {
        return require_recovery(RecoveryReason::PreviousUpdateIdMismatch);
    }

    book_.apply_delta(to_delta(event));
    last_applied_update_id_ = event.final_update_id;
    return SyncResult::Applied;
}

SyncResult OrderBookSync::apply_snapshot(const DepthSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(sync_mutex_);

    if (state_ != SyncState::Buffering) {
        return SyncResult::InvalidState;
    }
    if (!valid_levels(snapshot.bids, snapshot.asks)) {
        return SyncResult::InvalidSnapshot;
    }

    std::size_t bridge_index = buffer_.size();
    for (std::size_t i = 0; i < buffer_.size(); ++i) {
        const auto& event = buffer_[i];
        if (market_ == config::MarketType::Spot) {
            if (event.final_update_id <= snapshot.last_update_id) continue;
            // Spot bootstrap requires the first non-stale event (u > L, i.e., u >= L + 1)
            // to satisfy U <= L + 1, including the U == L + 1 idle-connect boundary.
            if (spot_has_gap(snapshot.last_update_id, event.first_update_id)) {
                return SyncResult::SnapshotTooOld;
            }
        } else {
            if (event.final_update_id < snapshot.last_update_id) continue;
            // USDⓈ-M Futures bootstrap requires the first non-stale event (u >= L)
            // to satisfy U <= L <= u.
            if (event.first_update_id > snapshot.last_update_id) {
                return SyncResult::SnapshotTooOld;
            }
        }
        bridge_index = i;
        break;
    }

    if (bridge_index == buffer_.size()) {
        return SyncResult::SnapshotAheadOfBuffer;
    }

    std::vector<OrderBookDelta> replay;
    replay.reserve(buffer_.size() - bridge_index);
    std::uint64_t validated_id = snapshot.last_update_id;
    for (std::size_t i = bridge_index; i < buffer_.size(); ++i) {
        const auto& event = buffer_[i];
        if (event.symbol != symbol_ || event.event_type != "depthUpdate" ||
            event.first_update_id > event.final_update_id ||
            !valid_levels(event.bids, event.asks)) {
            return require_recovery(RecoveryReason::InvalidEvent);
        }
        if (market_ == config::MarketType::UsdMFutures) {
            if (!event.pu_update_id) {
                return require_recovery(RecoveryReason::MissingPreviousUpdateId);
            }
            if (*event.pu_update_id >= event.first_update_id) {
                return require_recovery(RecoveryReason::InvalidEvent);
            }
        }

        if (event.final_update_id <= validated_id) continue;
        if (market_ == config::MarketType::Spot) {
            if (spot_has_gap(validated_id, event.first_update_id)) {
                return require_recovery(RecoveryReason::SequenceGap);
            }
        } else if (i != bridge_index && *event.pu_update_id != validated_id) {
            return require_recovery(RecoveryReason::PreviousUpdateIdMismatch);
        }

        replay.push_back(to_delta(event));
        validated_id = event.final_update_id;
    }

    book_.replace_and_replay(snapshot.bids, snapshot.asks, replay);
    last_applied_update_id_ = validated_id;
    buffer_.clear();
    state_ = SyncState::InSync;
    recovery_reason_ = RecoveryReason::None;
    return SyncResult::Applied;
}

void OrderBookSync::reset() {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    state_ = SyncState::Buffering;
    recovery_reason_ = RecoveryReason::None;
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

RecoveryReason OrderBookSync::recovery_reason() const noexcept {
    std::lock_guard<std::mutex> lock(sync_mutex_);
    return recovery_reason_;
}

} // namespace QuantXCore::data
