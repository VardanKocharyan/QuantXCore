#pragma once

#include <optional>

#include "QuantXCore/research/Types.hpp"

namespace QuantXCore::research::detail {

enum class SourceCompleteness {
    // Reject only declarations that contradict each other. Identification
    // fields may be absent, as in hand-built series and fits.
    Compatible,
    // Additionally require everything normalization needs to ingest a dataset.
    Complete,
};

// The single owner of the Spot and USDⓈ-M compatibility rules for a dataset
// declaration. Normalization checks Complete specs. Calibration and path
// generation check Compatible ones, so every stage rejects the same
// contradictory combinations with the same error code.
[[nodiscard]] std::optional<ResearchError> validate_source_spec(const SourceSpec& spec,
                                                                SourceCompleteness completeness);

// Pins normalization version 1, requires ordered measurement coverage, and
// applies the Compatible source rules.
[[nodiscard]] std::optional<ResearchError> validate_metadata(const DatasetMetadata& metadata);

} // namespace QuantXCore::research::detail
