#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace QuantXCore::data {

/**
 * @brief Side of an order book update / trade.
 *
 * NOTE: This does not currently exist in MarketTick.hpp (which only exposes
 * a boolean `isBuyerMaker`). Defined here as the canonical Side type for the
 * order book engine; consolidate into a shared Types.hpp if/when one exists.
 */
enum class Side : std::uint8_t {
    Buy,
    Sell
};

/**
 * @brief A single price/quantity level in the book.
 */
struct PriceLevel {
    double price{0.0};
    double quantity{0.0};

    bool operator==(const PriceLevel& other) const noexcept {
        return price == other.price && quantity == other.quantity;
    }
};

/** A neutral set of absolute bid and ask level updates. */
struct OrderBookDelta {
    std::vector<PriceLevel> bids;
    std::vector<PriceLevel> asks;
};

/**
 * @brief High-performance, thread-safe, in-memory limit order book.
 *
 * Bids are maintained in descending price order (best bid first).
 * Asks are maintained in ascending price order (best ask first).
 *
 * Storage semantics:
 * - Valid prices are finite and strictly positive (> 0.0).
 * - Valid quantities are finite and non-negative (>= 0.0). Exact zero (+0.0 or
 *   -0.0) deletes the price level; strictly positive quantities are stored.
 * - Crossed (best_bid > best_ask) and locked (best_bid == best_ask) states are
 *   allowed in storage; top-of-book quote analytics return std::nullopt when
 *   crossed and remain valid when locked.
 *
 * Thread safety and atomicity:
 * - Concurrent readers and concurrent writers are data-race-free,
 *   deadlock-free, and livelock-free via std::shared_mutex.
 * - Each individual method call is atomic at its lock acquisition point.
 *   Separate accessor calls (e.g. get_best_bid() followed by get_best_ask())
 *   acquire separate locks and are not atomic with respect to each other.
 * - OrderBook does not assign or reconcile logical sequence numbers across
 *   concurrent writers; sequenced pipelines (such as OrderBookSync) remain
 *   responsible for single-logical-writer ordering.
 */
class OrderBook {
public:
    OrderBook() = default;

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;

    /**
     * @brief Insert, update, or remove a single price level.
     *
     * Exact zero (+0.0 or -0.0) removes the level at `price` (no-op if absent).
     * Strictly positive finite quantities insert or overwrite the level.
     *
     * Throws std::invalid_argument if `side` is not Side::Buy/Side::Sell,
     * `price` is not finite or <= 0.0, or `quantity` is not finite or < 0.0.
     * Provides the Strong Exception Guarantee (state and version unchanged).
     */
    void update_level(Side side, double price, double quantity);

    /**
     * @brief Apply both sides atomically; empty sides are unchanged.
     *
     * Validates all entries before mutating live state and throws
     * std::invalid_argument on any invalid price or quantity. Duplicate prices
     * within a side vector follow sequential last-write-wins semantics.
     * Delta nodes are staged off-lock and committed under a single exclusive
     * lock via non-throwing, allocation-free operations. Provides the Strong
     * Exception Guarantee.
     */
    void apply_delta(const OrderBookDelta& delta);

    /**
     * @brief Atomically replace the book with a snapshot and validated replay.
     *
     * Validates all snapshot levels and replay deltas before allocating
     * replacement maps; throws std::invalid_argument on any invalid level.
     * Sequential last-write-wins applies within each side vector and across
     * replay deltas. Both sides are published atomically under the exclusive
     * lock, replacing whatever state exists at commit time; callers requiring
     * sequenced write ordering must coordinate externally. Provides the Strong
     * Exception Guarantee.
     */
    void replace_and_replay(
        const std::vector<PriceLevel>& snapshot_bids,
        const std::vector<PriceLevel>& snapshot_asks,
        const std::vector<OrderBookDelta>& replay_deltas);

    /**
     * @brief Atomically remove all bid and ask levels, resetting the book to empty.
     *
     * Provides the Strong Exception Guarantee.
     */
    void clear();

    /// True iff both sides are non-empty and best_bid > best_ask (atomic check).
    [[nodiscard]] bool is_crossed() const;

    [[nodiscard]] std::optional<PriceLevel> get_best_bid() const;
    [[nodiscard]] std::optional<PriceLevel> get_best_ask() const;

    /// Ask - Bid (>= 0.0). nullopt if either side is empty or the book is crossed.
    /// Returns 0.0 when locked (best_bid == best_ask).
    [[nodiscard]] std::optional<double> get_spread() const;

    /// Overflow-safe midpoint of best bid and best ask.
    /// nullopt if either side is empty or the book is crossed.
    [[nodiscard]] std::optional<double> get_mid_price() const;

    /**
     * @brief Overflow-safe volume-weighted top-of-book price.
     *
     * MicroPrice = (BidPrice * AskVolume + AskPrice * BidVolume)
     *              / (BidVolume + AskVolume)
     *
     * Computed using power-of-two quantity scaling and closer-endpoint
     * interpolation so results remain finite and bounded in [BidPrice, AskPrice]
     * for all valid finite inputs. Under extreme quantity ratios
     * (min_qty / max_qty < 2^-1021), the scaled smaller quantity enters
     * subnormal range; at or below 2^-1074 (specifically when
     * min_qty * 2^-exp <= 2^-1075 for exp from std::frexp(max_qty)), it
     * underflows to 0.0 and the result snaps to the dominant-volume endpoint
     * (<= 2^-1074 error relative to spread).
     *
     * Returns nullopt if either side is empty or the book is crossed.
     * Equals BidPrice when locked and equals get_mid_price() when top volumes
     * are equal.
     */
    [[nodiscard]] std::optional<double> get_micro_price() const;

    /**
     * @brief Overflow-safe volume imbalance across the top `depth` levels of each side.
     *
     * Imbalance = (BidVol - AskVol) / (BidVol + AskVol)
     *
     * Computed using power-of-two volume scaling; always finite in [-1.0, +1.0].
     * Returns 0.0 if the book is empty or depth == 0, +1.0 if bids-only, and
     * -1.0 if asks-only. Volume-only metric unaffected by price crossing;
     * callers requiring an uncrossed quote should check is_crossed().
     */
    [[nodiscard]] double get_imbalance(std::size_t depth = 5) const;

    [[nodiscard]] std::vector<PriceLevel> get_bids(std::size_t depth = 10) const;
    [[nodiscard]] std::vector<PriceLevel> get_asks(std::size_t depth = 10) const;

    /// Number of distinct bid price levels currently held.
    [[nodiscard]] std::size_t bid_level_count() const;

    /// Number of distinct ask price levels currently held.
    [[nodiscard]] std::size_t ask_level_count() const;

private:
    // Assumes caller already holds at least a shared lock on mutex_.
    [[nodiscard]] std::optional<PriceLevel> best_bid_locked() const;
    [[nodiscard]] std::optional<PriceLevel> best_ask_locked() const;

    mutable std::shared_mutex mutex_;
    // Private monotonic commit counter incremented exactly once under the
    // exclusive lock by every committed mutator and unchanged on any failure.
    std::uint64_t version_{0};

    // Descending: begin() is the highest (best) bid.
    std::map<double, double, std::greater<double>> bids_;
    // Ascending: begin() is the lowest (best) ask.
    std::map<double, double> asks_;
};

} // namespace QuantXCore::data
