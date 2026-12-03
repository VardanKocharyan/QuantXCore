#pragma once

#include <cstdint>

#include "QuantXCore/research/Types.hpp"

namespace QuantXCore::research::detail {

// Requires later >= earlier. The distance can span the entire signed range.
constexpr std::uint64_t elapsed_microseconds(Timestamp earlier, Timestamp later) noexcept {
    return static_cast<std::uint64_t>(later.time_since_epoch().count()) -
           static_cast<std::uint64_t>(earlier.time_since_epoch().count());
}

} // namespace QuantXCore::research::detail
