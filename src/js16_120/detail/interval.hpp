#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "js16_120/detail/bigint.hpp"

namespace js8core::js16_120::detail {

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
  if (word < 4) {
    out.limb[static_cast<std::size_t>(word)] =
        1ULL << static_cast<unsigned>(bit);
  }
  return out;
}

// Subdivide [lo, hi) for cumulative counts `cum` and symbol `j`.
inline void bounds(U256 const& lo, U256 const& hi,
                   std::span<const std::uint32_t> cum, int j, U256& a,
                   U256& b) {
  const U256 size = hi.sub(lo);
  const std::uint32_t total = cum.back();
  a = lo.add(size.mul(cum[static_cast<std::size_t>(j)]).div(total));
  b = lo.add(size.mul(cum[static_cast<std::size_t>(j) + 1]).div(total));
}

// First index with cum[index] > q.
inline int upper_bound(std::span<const std::uint32_t> cum, std::uint32_t q) {
  std::size_t lo = 0;
  std::size_t hi = cum.size();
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

// Decode one symbol from codeword v within [a, b), updating a and b to the
// selected child interval. Mirrors the reference symbol() helper.
inline int decode_range(U256 const& v, U256& a, U256& b,
                        std::span<const std::uint32_t> cum) {
  const std::uint32_t total = cum.back();
  const U256 denom = b.sub(a);
  std::uint32_t q = 0;
  if (!denom.is_zero()) {
    const U256 numer = v.sub(a).add_u64(1).mul(total).sub_u64(1);
    q = floor_quotient(numer, denom, total);
    if (q >= total) q = total - 1;
  }
  const int j = upper_bound(cum, q) - 1;
  U256 na;
  U256 nb;
  bounds(a, b, cum, j, na, nb);
  a = na;
  b = nb;
  return j;
}

// Decode one alphabet symbol: the reference reserves lo and hi-1, so the
// subdivision runs over [lo+1, hi-1).
inline int decode_symbol(U256 const& v, U256& lo, U256& hi,
                         std::span<const std::uint32_t> cum) {
  U256 a = lo.add_u64(1);
  U256 b = hi.sub_u64(1);
  const int j = decode_range(v, a, b, cum);
  lo = a;
  hi = b;
  return j;
}

}  // namespace js8core::js16_120::detail
