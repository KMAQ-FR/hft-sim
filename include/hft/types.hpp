// Core value types. Prices are integer ticks (no floating point on the hot path).
// 1 tick = 0.01 currency units, so 10000 ticks = 100.00.
#pragma once
#include <cstdint>

namespace hft {

using Price   = int64_t;   // in ticks
using Qty     = int32_t;   // shares / lots
using OrderId = uint64_t;

enum class Side : uint8_t { Buy = 0, Sell = 1 };

inline constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }
inline constexpr int  sign(Side s)     { return s == Side::Buy ? +1 : -1; }

inline constexpr double kTickSize = 0.01;
inline constexpr Price  kNoPrice  = INT64_MIN;

inline constexpr size_t kCacheLine = 64;

} // namespace hft
