#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "js8next/detail/bigint.hpp"

namespace js8core::js8next::detail {

// The v6 model emits 62 alphabet symbols plus one escape symbol. The cumulative
// table therefore has 64 entries: cum[0] == 0, entries 1..62 are symbol
// boundaries, and cum[63] is the total mass including the escape.
inline constexpr std::size_t kCdfSize = 64;
using Cdf = std::array<std::uint32_t, kCdfSize>;

// 2^bits for bits <= 256.
inline U256 pow2(int bits) {
  U256 out;
  if (bits <= 0) return U256::from_u64(1);
  const int word = bits / 64;
  const int bit = bits % 64;
  if (word < 4) out.limb[static_cast<std::size_t>(word)] =
      1ULL << static_cast<unsigned>(bit);
  return out;
}

// Subdivide [lo, hi) for cumulative counts `cum` and symbol `j`.
inline void bounds(U256 const& lo, U256 const& hi, Cdf const& cum, int j,
                   U256& a, U256& b) {
  const U256 size = hi.sub(lo);
  const std::uint32_t total = cum[kCdfSize - 1];
  a = lo.add(size.mul(cum[static_cast<std::size_t>(j)]).div(total));
  b = lo.add(size.mul(cum[static_cast<std::size_t>(j) + 1]).div(total));
}

// First index in [0, 64) with cum[index] > q.
inline int upper_bound(Cdf const& cum, std::uint32_t q) {
  std::size_t lo = 0;
  std::size_t hi = kCdfSize;
  while (lo < hi) {
    const std::size_t mid = (lo + hi) / 2;
    if (cum[mid] <= q) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return static_cast<int>(lo);
}

// Largest q in [0, total] with q * denom <= numer.
inline std::uint32_t floor_quotient(U256 const& numer, U256 const& denom,
                                    std::uint32_t total) {
  std::uint32_t lo = 0;
  std::uint32_t hi = total;
  while (lo < hi) {
    const std::uint32_t mid = lo + (hi - lo + 1) / 2;
    if (denom.mul(mid) <= numer) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  return lo;
}

// Decode one symbol given the enclosing interval and update lo/hi to the
// selected child of [lo+1, hi-1). Mirrors the reference unpack() exactly.
inline int decode_symbol(U256 const& v, U256& lo, U256& hi, Cdf const& cum) {
  const std::uint32_t total = cum[kCdfSize - 1];
  const U256 inner_lo = lo.add_u64(1);
  const U256 inner_hi = hi.sub_u64(1);
  const U256 denom = inner_hi.sub(inner_lo);
  std::uint32_t q = 0;
  if (!denom.is_zero()) {
    const U256 numer = v.sub(lo).mul(total).sub_u64(1);
    q = floor_quotient(numer, denom, total);
    if (q >= total) q = total - 1;
  }
  const int j = upper_bound(cum, q) - 1;
  U256 a;
  U256 b;
  bounds(inner_lo, inner_hi, cum, j, a, b);
  lo = a;
  hi = b;
  return j;
}

}  // namespace js8core::js8next::detail
