#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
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
    std::optional<std::int64_t> event_time_ms;        ///< Binance Futures "E", when present
    std::optional<std::int64_t> transaction_time_ms;  ///< Binance Futures "T", when present
    std::optional<std::int64_t> received_time_ms;     ///< Local Unix epoch ms on receipt
    std::string symbol;                               ///< Requested symbol, when populated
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
 * @brief Manages strict L2 order-book synchronization following the official Binance specification.
 *
 * Typed boundary:
 * - Consumes pre-parsed `DepthEvent` deltas and `DepthSnapshot` snapshots only; raw JSON
 *   parsing belongs in `BinanceEventParser`.
 *
 * Three-state machine and invariants:
 * - `SyncState::Buffering` (initial state and post-`reset()`):
 *   - Target `OrderBook` is empty, `last_applied_update_id() == 0`,
 *     `recovery_reason() == RecoveryReason::None`.
 *   - Buffered events have strictly increasing `final_update_id` values.
 *   - Structurally valid matching-symbol stale/duplicate/non-monotonic events
 *     (`final_update_id <= buffer_.back().final_update_id`) return
 *     `SyncResult::IgnoredStale` without consuming buffer capacity.
 *   - Up to `kMaxBufferSize` matching-symbol depth events are buffered; exceeding capacity
 *     latches `RecoveryRequired(RecoveryReason::BufferOverflow)`.
 * - `SyncState::InSync` (entered only when `apply_snapshot()` succeeds from `Buffering`):
 *   - Internal event buffer is empty, `recovery_reason() == RecoveryReason::None`,
 *     `last_applied_update_id()` equals the latest committed update ID, and the target
 *     `OrderBook` reflects the synchronized state.
 *   - Calling `apply_snapshot()` in `InSync` returns `SyncResult::InvalidState` without
 *     mutating state or the book.
 * - `SyncState::RecoveryRequired` (latched on fatal validation, overflow, or continuity failure):
 *   - Target `OrderBook` and buffer are cleared, `last_applied_update_id() == 0`, and
 *     `recovery_reason()` retains the original triggering `RecoveryReason`.
 *   - Matching-symbol `process_depth_event()` calls return `SyncResult::RecoveryRequired`
 *     without buffering or overwriting `recovery_reason()`; wrong-symbol events return
 *     `SyncResult::IgnoredWrongSymbol`; `apply_snapshot()` returns `SyncResult::InvalidState`.
 *   - Only an explicit `reset()` call transitions out of `RecoveryRequired` back to `Buffering`.
 *
 * Market-specific sequencing rules:
 * - Binance Spot (`config::MarketType::Spot`):
 *   - Snapshot bootstrap: drop buffered events with `u <= L`; the first surviving event must
 *     satisfy `U <= L + 1` and `u >= L + 1` (including the `U == L + 1` idle-connect boundary).
 *     Returns `SnapshotTooOld` if `U > L + 1`, or `SnapshotAheadOfBuffer` if the buffer is
 *     empty or all buffered events have `u <= L`.
 *   - Replay & live updates: ignore stale/duplicate events with `u <= last_id`; detect gaps
 *     where `U > last_id + 1` (overflow-safe) -> `RecoveryRequired(RecoveryReason::SequenceGap)`.
 * - Binance USDⓈ-M Futures (`config::MarketType::UsdMFutures`):
 *   - Every Futures depth event must provide `pu` (`MissingPreviousUpdateId` if absent) and
 *     satisfy `pu < U <= u` (`InvalidEvent` if violated), in both `Buffering` and `InSync`.
 *   - Snapshot bootstrap: drop buffered events with `u < L`; the first surviving event must
 *     satisfy `U <= L <= u` (strict: `U == L + 1` returns `SnapshotTooOld`). If `u == L`,
 *     the bridge delta is not re-applied because the snapshot already includes update `L`.
 *   - Replay (post-bridge) & live updates: ignore stale/duplicate events with `u <= last_id`;
 *     enforce `pu == previous u` (`PreviousUpdateIdMismatch` on mismatch), supporting
 *     non-contiguous `U/u` update IDs.
 *
 * Atomicity and thread safety:
 * - `apply_snapshot()` validates the entire replay sequence before publishing atomically via
 *   `OrderBook::replace_and_replay()`; failures publish nothing to the target book.
 * - While this instance manages `target_book`, it must be the book's sole logical writer;
 *   callers must not call mutators on `target_book` independently. Concurrent readers of
 *   `target_book` and of `OrderBookSync` diagnostic getters are thread-safe.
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
