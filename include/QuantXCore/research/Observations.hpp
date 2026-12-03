#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include "QuantXCore/data/MarketEvent.hpp"
#include "QuantXCore/research/Types.hpp"

namespace QuantXCore::research {

struct TradePrice {
    double price{};  // USDT per BTC.
    std::optional<double> quantity{};  // BTC.
    std::optional<bool> is_buyer_maker{};
    std::optional<std::uint64_t> first_trade_id{};
    std::optional<std::uint64_t> last_trade_id{};

    bool operator==(const TradePrice&) const = default;
};

struct BestBidAsk {
    double bid{};
    double ask{};
    std::optional<double> bid_quantity{};
    std::optional<double> ask_quantity{};

    bool operator==(const BestBidAsk&) const = default;
};

struct FuturesMark {
    double price{};

    bool operator==(const FuturesMark&) const = default;
};

using ObservationValue = std::variant<TradePrice, BestBidAsk, FuturesMark>;

struct SourceObservation {
    std::string symbol;
    std::string stream;  // Identifier scope within the source dataset.
    ObservationValue value;
    // All populated source times use SourceSpec::timestamp_unit.
    std::optional<std::int64_t> trade_time{};
    std::optional<std::int64_t> event_time{};
    std::optional<std::int64_t> receive_time{};
    std::optional<std::uint64_t> source_id{};
};

struct Observation {
    Timestamp measurement_time{};
    Timestamp availability_time{};
    double price{};  // USDT per BTC, with the basis recorded in the dataset metadata.
    std::size_t source_ordinal{};
    std::string stream;
    ObservationValue source_value;
    std::optional<Timestamp> trade_time;
    std::optional<Timestamp> event_time;
    std::optional<Timestamp> receive_time;
    std::optional<std::uint64_t> source_id;
};

class ObservationSeries {
public:
    [[nodiscard]] const DatasetMetadata& metadata() const & noexcept { return metadata_; }
    const DatasetMetadata& metadata() const && = delete;

    [[nodiscard]] std::span<const Observation> observations() const & noexcept {
        return observations_;
    }
    std::span<const Observation> observations() const && = delete;

private:
    ObservationSeries(DatasetMetadata metadata, std::vector<Observation> observations);

    DatasetMetadata metadata_;
    std::vector<Observation> observations_;

    friend Result<ObservationSeries> normalize(std::span<const SourceObservation>,
                                               const SourceSpec&);
};

// Each input position is its source ordinal. The owned result is ordered by
// measurement time, then by source ordinal. Identical records with the same
// stream and ID retain the earliest recorded receipt. Ties and groups without
// a recorded receipt retain the earliest ordinal.
[[nodiscard]] Result<ObservationSeries> normalize(std::span<const SourceObservation> source,
                                                  const SourceSpec& source_spec);

// The repository's typed trade and book ticker events use Unix milliseconds.
// The caller supplies their market and environment through the source spec.
[[nodiscard]] Result<ObservationSeries> normalize(std::span<const data::MarketEvent> source,
                                                  const SourceSpec& source_spec);

struct PriceSample {
    Timestamp sample_time{};
    Observation observation;
};

struct PriceSeries {
    DatasetMetadata metadata;
    Duration max_age{};
    std::vector<PriceSample> samples;
};

// Use the latest available measurement at each strictly increasing grid time.
// Equal measurements prefer the higher source ordinal. Max age is inclusive
// and measured from the observation's measurement time.
[[nodiscard]] Result<PriceSeries> sample_asof(const ObservationSeries& series,
                                              std::span<const Timestamp> grid,
                                              Duration max_age);

} // namespace QuantXCore::research
