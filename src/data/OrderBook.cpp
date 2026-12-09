#include "QuantXCore/data/OrderBook.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <numeric>
#include <shared_mutex>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace QuantXCore::data {

namespace {
using BidMap = std::map<double, double, std::greater<double>>;
using AskMap = std::map<double, double>;

void validate_side(Side side) {
    if (side != Side::Buy && side != Side::Sell) {
        throw std::invalid_argument("OrderBook side is invalid");
    }
}

void validate_level(double price, double quantity) {
    if (!std::isfinite(price) || price <= 0.0 ||
        !std::isfinite(quantity) || quantity < 0.0) {
        throw std::invalid_argument("OrderBook level has invalid price or quantity");
    }
}

void validate_levels(const std::vector<PriceLevel>& levels) {
    for (const auto& level : levels) {
        validate_level(level.price, level.quantity);
    }
}

template <typename Map>
void apply_levels(Map& levels, const std::vector<PriceLevel>& updates) {
    for (const auto& level : updates) {
        if (level.quantity == 0.0) {
            levels.erase(level.price);
        } else {
            levels.insert_or_assign(level.price, level.quantity);
        }
    }
}

template <typename Map>
void stage_delta_side(Map& staged, const std::vector<PriceLevel>& updates) {
    for (const auto& level : updates) {
        // Sequential last-write-wins; exact zero (+0.0 or -0.0) acts as an erase sentinel.
        staged.insert_or_assign(level.price, level.quantity);
    }
}

template <typename Map>
void commit_staged_side(Map& live, Map& staged) {
    using Alloc = typename Map::allocator_type;
    using Compare = typename Map::key_compare;
    using Node = typename Map::node_type;

    // Compile-time verification of C++20 [associative.reqmts] allocation-free,
    // non-throwing commit preconditions:
    // - extract(const_iterator) neither allocates nor throws.
    // - insert(node_type&&) never allocates; requires equal allocators
    //   (guaranteed unconditionally by is_always_equal) and non-throwing Compare.
    // - erase(const key_type&) never allocates; throws only if Compare throws.
    // - std::less<double> / std::greater<double> compare built-in doubles via
    //   < / >, which cannot throw.
    static_assert(std::is_same_v<typename Map::key_type, double>);
    static_assert(std::is_same_v<typename Map::mapped_type, double>);
    static_assert(std::is_same_v<Compare, std::less<double>> ||
                  std::is_same_v<Compare, std::greater<double>>);
    static_assert(std::is_same_v<Alloc, std::allocator<std::pair<const double, double>>>);
    static_assert(std::allocator_traits<Alloc>::is_always_equal::value);
    static_assert(std::is_nothrow_move_constructible_v<Node>);
    static_assert(std::is_nothrow_move_assignable_v<Node>);
    static_assert(std::is_nothrow_destructible_v<Node>);
    static_assert(std::is_nothrow_copy_assignable_v<typename Map::mapped_type>);
    static_assert(std::is_nothrow_swappable_v<Compare>);
    static_assert(std::is_nothrow_swappable_v<Map>);

    while (!staged.empty()) {
        auto node = staged.extract(staged.begin());
        if (node.mapped() == 0.0) {
            live.erase(node.key());
        } else {
            auto result = live.insert(std::move(node));
            if (!result.inserted) {
                result.position->second = result.node.mapped();
            }
        }
    }
}
} // namespace

void OrderBook::update_level(Side side, double price, double quantity) {
    validate_side(side);
    validate_level(price, quantity);

    std::unique_lock lock(mutex_);
    if (side == Side::Buy) {
        if (quantity == 0.0) {
            bids_.erase(price);
        } else {
            bids_.insert_or_assign(price, quantity);
        }
    } else {
        if (quantity == 0.0) {
            asks_.erase(price);
        } else {
            asks_.insert_or_assign(price, quantity);
        }
    }
    ++version_;
}

void OrderBook::apply_delta(const OrderBookDelta& delta) {
    validate_levels(delta.bids);
    validate_levels(delta.asks);

    BidMap staged_bids;
    AskMap staged_asks;
    stage_delta_side(staged_bids, delta.bids);
    stage_delta_side(staged_asks, delta.asks);

    std::unique_lock lock(mutex_);
    commit_staged_side(bids_, staged_bids);
    commit_staged_side(asks_, staged_asks);
    ++version_;
}

void OrderBook::replace_and_replay(
    const std::vector<PriceLevel>& snapshot_bids,
    const std::vector<PriceLevel>& snapshot_asks,
    const std::vector<OrderBookDelta>& replay_deltas) {
    validate_levels(snapshot_bids);
    validate_levels(snapshot_asks);
    for (const auto& delta : replay_deltas) {
        validate_levels(delta.bids);
        validate_levels(delta.asks);
    }

    BidMap prepared_bids;
    AskMap prepared_asks;
    apply_levels(prepared_bids, snapshot_bids);
    apply_levels(prepared_asks, snapshot_asks);
    for (const auto& delta : replay_deltas) {
        apply_levels(prepared_bids, delta.bids);
        apply_levels(prepared_asks, delta.asks);
    }

    {
        std::unique_lock lock(mutex_);
        bids_.swap(prepared_bids);
        asks_.swap(prepared_asks);
        ++version_;
    }
}

void OrderBook::clear() {
    BidMap displaced_bids;
    AskMap displaced_asks;
    {
        std::unique_lock lock(mutex_);
        bids_.swap(displaced_bids);
        asks_.swap(displaced_asks);
        ++version_;
    }
}

std::optional<PriceLevel> OrderBook::best_bid_locked() const {
    if (bids_.empty()) {
        return std::nullopt;
    }
    const auto& [price, qty] = *bids_.begin();
    return PriceLevel{price, qty};
}

std::optional<PriceLevel> OrderBook::best_ask_locked() const {
    if (asks_.empty()) {
        return std::nullopt;
    }
    const auto& [price, qty] = *asks_.begin();
    return PriceLevel{price, qty};
}

bool OrderBook::is_crossed() const {
    std::shared_lock lock(mutex_);
    const auto bid = best_bid_locked();
    const auto ask = best_ask_locked();
    return bid.has_value() && ask.has_value() && bid->price > ask->price;
}

std::optional<PriceLevel> OrderBook::get_best_bid() const {
    std::shared_lock lock(mutex_);
    return best_bid_locked();
}

std::optional<PriceLevel> OrderBook::get_best_ask() const {
    std::shared_lock lock(mutex_);
    return best_ask_locked();
}

std::optional<double> OrderBook::get_spread() const {
    std::shared_lock lock(mutex_);
    const auto bid = best_bid_locked();
    const auto ask = best_ask_locked();
    if (!bid || !ask || bid->price > ask->price) {
        return std::nullopt;
    }
    return ask->price - bid->price;
}

std::optional<double> OrderBook::get_mid_price() const {
    std::shared_lock lock(mutex_);
    const auto bid = best_bid_locked();
    const auto ask = best_ask_locked();
    if (!bid || !ask || bid->price > ask->price) {
        return std::nullopt;
    }
    return std::midpoint(bid->price, ask->price);
}

std::optional<double> OrderBook::get_micro_price() const {
    std::shared_lock lock(mutex_);
    const auto bid = best_bid_locked();
    const auto ask = best_ask_locked();
    if (!bid || !ask || bid->price > ask->price) {
        return std::nullopt;
    }
    if (bid->price == ask->price) {
        return bid->price;
    }
    if (bid->quantity == ask->quantity) {
        return std::midpoint(bid->price, ask->price);
    }

    const double scale_max = std::max(bid->quantity, ask->quantity);
    if (scale_max <= 0.0) {
        return std::nullopt;
    }

    int exp = 0;
    (void)std::frexp(scale_max, &exp);
    const double scaled_bid_qty = std::ldexp(bid->quantity, -exp);
    const double scaled_ask_qty = std::ldexp(ask->quantity, -exp);
    const double denom = scaled_bid_qty + scaled_ask_qty;
    if (denom <= 0.0) {
        return std::nullopt;
    }

    const double spread = ask->price - bid->price;
    const double result = (scaled_bid_qty <= scaled_ask_qty)
        ? (bid->price + spread * (scaled_bid_qty / denom))
        : (ask->price - spread * (scaled_ask_qty / denom));
    return std::clamp(result, bid->price, ask->price);
}

double OrderBook::get_imbalance(std::size_t depth) const {
    std::shared_lock lock(mutex_);

    if (depth == 0 || (bids_.empty() && asks_.empty())) {
        return 0.0;
    }
    if (bids_.empty()) {
        return -1.0;
    }
    if (asks_.empty()) {
        return 1.0;
    }

    double max_qty = 0.0;
    std::size_t count = 0;
    for (auto it = bids_.begin(); it != bids_.end() && count < depth; ++it, ++count) {
        max_qty = std::max(max_qty, it->second);
    }

    count = 0;
    for (auto it = asks_.begin(); it != asks_.end() && count < depth; ++it, ++count) {
        max_qty = std::max(max_qty, it->second);
    }

    if (max_qty <= 0.0) {
        return 0.0;
    }

    int exp = 0;
    (void)std::frexp(max_qty, &exp);

    double scaled_bid = 0.0;
    count = 0;
    for (auto it = bids_.begin(); it != bids_.end() && count < depth; ++it, ++count) {
        scaled_bid += std::ldexp(it->second, -exp);
    }

    double scaled_ask = 0.0;
    count = 0;
    for (auto it = asks_.begin(); it != asks_.end() && count < depth; ++it, ++count) {
        scaled_ask += std::ldexp(it->second, -exp);
    }

    const double denom = scaled_bid + scaled_ask;
    if (denom <= 0.0) {
        return 0.0;
    }

    return std::clamp((scaled_bid - scaled_ask) / denom, -1.0, 1.0);
}

std::vector<PriceLevel> OrderBook::get_bids(std::size_t depth) const {
    std::shared_lock lock(mutex_);

    std::vector<PriceLevel> result;
    result.reserve(std::min(depth, bids_.size()));

    std::size_t count = 0;
    for (const auto& [price, qty] : bids_) {
        if (count >= depth) break;
        result.push_back(PriceLevel{price, qty});
        ++count;
    }
    return result;
}

std::vector<PriceLevel> OrderBook::get_asks(std::size_t depth) const {
    std::shared_lock lock(mutex_);

    std::vector<PriceLevel> result;
    result.reserve(std::min(depth, asks_.size()));

    std::size_t count = 0;
    for (const auto& [price, qty] : asks_) {
        if (count >= depth) break;
        result.push_back(PriceLevel{price, qty});
        ++count;
    }
    return result;
}

std::size_t OrderBook::bid_level_count() const {
    std::shared_lock lock(mutex_);
    return bids_.size();
}

std::size_t OrderBook::ask_level_count() const {
    std::shared_lock lock(mutex_);
    return asks_.size();
}

} // namespace QuantXCore::data
