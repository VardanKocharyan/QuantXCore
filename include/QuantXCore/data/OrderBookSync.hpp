#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "QuantXCore/config/TradingConfig.hpp"
#include "QuantXCore/data/MarketEvent.hpp"
#include "QuantXCore/data/OrderBook.hpp"

namespace QuantXCore::data {

// Compatibility name retained for existing depth-sync callers.
using DepthLevel = PriceLevel;

/**
 * @brief Represents a full L2 OrderBook snapshot fetched from Binance REST API.
 */
struct DepthSnapshot {
    std::uint64_t last_update_id{0};
    std::vector<DepthLevel> bids;
    std::vector<DepthLevel> asks;
};

enum class SyncState {
    Buffering,
    InSync,
    RecoveryRequired
};

enum class RecoveryReason {
    None,
    InvalidEvent,
    BufferOverflow,
    SequenceGap,
    MissingPreviousUpdateId,
    PreviousUpdateIdMismatch
};

enum class SyncResult {
    Buffered,
    Applied,
    IgnoredStale,
    IgnoredWrongSymbol,
    InvalidState,
    InvalidSnapshot,
    SnapshotTooOld,
    SnapshotAheadOfBuffer,
    RecoveryRequired
};

/**
 * @brief Manages strict order-book state synchronization following the official Binance L2 specification.
 *
 * Binance Order Book Sync Protocol:
 * 1. Buffer incoming WebSocket depth update events.
 * 2. Apply a full REST snapshot (containing last_update_id).
 * Spot and USDⓈ-M Futures use separate snapshot bridge and continuity rules.
 * While this instance is responsible for synchronization, it must be the
 * target book's only writer; concurrent readers are allowed. Callers must not
 * invoke update_level(), clear(), or apply_delta() independently during this
 * lifetime, including snapshot application and recovery.
 */
class OrderBookSync {
public:
    /**
     * @brief Constructs a synchronizer bound to a single symbol, market, and empty book.
     *
     * Throws std::invalid_argument without mutating `target_book` if:
     * - `symbol` is empty or contains whitespace, control, or non-ASCII bytes,
     * - `market` is not a supported config::MarketType (Spot or UsdMFutures), or
     * - `target_book` is not initially empty.
     */
    OrderBookSync(std::string symbol, config::MarketType market, OrderBook& target_book);
    ~OrderBookSync() = default;

    OrderBookSync(const OrderBookSync&) = delete;
    OrderBookSync& operator=(const OrderBookSync&) = delete;

    /// Ingests a typed depth update event (e.g. parsed by BinanceEventParser).
    SyncResult process_depth_event(const DepthEvent& event);

    /// Applies a newly fetched REST snapshot to the internal state and syncs the book.
    SyncResult apply_snapshot(const DepthSnapshot& snapshot);

    /// Triggers a reset of sync state, clearing the target book, buffer, and recovery reason.
    /// This is the only operation that transitions out of RecoveryRequired back to Buffering.
    void reset();

    [[nodiscard]] SyncState state() const noexcept;
    [[nodiscard]] bool is_in_sync() const noexcept;
    [[nodiscard]] std::uint64_t last_applied_update_id() const noexcept;
    [[nodiscard]] RecoveryReason recovery_reason() const noexcept;

private:
    [[nodiscard]] bool valid_levels(const std::vector<PriceLevel>& bids,
                                    const std::vector<PriceLevel>& asks) const noexcept;
    [[nodiscard]] SyncResult require_recovery(RecoveryReason reason);

    std::string symbol_;
    config::MarketType market_;
    OrderBook& book_;

    mutable std::mutex sync_mutex_;
    SyncState state_{SyncState::Buffering};
    RecoveryReason recovery_reason_{RecoveryReason::None};
    std::uint64_t last_applied_update_id_{0};

    std::deque<DepthEvent> buffer_;
    static constexpr std::size_t kMaxBufferSize = 5000;
};

} // namespace QuantXCore::data
