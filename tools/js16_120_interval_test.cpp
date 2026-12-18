#include <array>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "js16_120/detail/interval.hpp"

namespace {

using namespace js8core::js16_120::detail;

int failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAIL: %s\n", what);
    ++failures;
  }
}

Cdf make_uniform() {
  Cdf cum{};
  std::uint32_t value = 0;
  for (std::size_t j = 0; j < 63; ++j) {
    cum[j] = value;
    value += (j < 62) ? 15000 : 1400;  // escape is the last symbol
  }
  cum[63] = value;
  return cum;
}

void roundtrip(Cdf const& cum, std::vector<int> const& symbols, int bits) {
  U256 lo = U256::from_u64(0);
  U256 hi = pow2(bits);
  for (std::size_t i = 0; i < symbols.size(); ++i) {
    U256 a;
    U256 b;
    bounds(lo.add_u64(1), hi.sub_u64(1), cum, symbols[i], a, b);
    check(U256::from_u64(2) <= b.sub(a), "encoder interval >= 2");
    lo = a;
    hi = b;
  }

  // Big-endian codeword round-trip through the fixed-width representation.
  std::vector<std::uint8_t> bytes(static_cast<std::size_t>(bits / 8));
  lo.to_be(bytes.data(), bytes.size());
  U256 decoded_value = U256::from_be(bytes.data(), bytes.size());
  check(decoded_value == lo, "big-endian codeword round-trip");

  U256 dlo = U256::from_u64(0);
  U256 dhi = pow2(bits);
  std::vector<int> out;
  for (std::size_t guard = 0; guard < symbols.size() + 4; ++guard) {
    if (decoded_value == dlo) break;
    check(decoded_value != dhi.sub_u64(1), "codeword is not the more endpoint");
    out.push_back(decode_symbol(decoded_value, dlo, dhi, cum));
  }
  check(out == symbols, "interval round-trip symbols");
  if (out != symbols) {
    std::printf("  expected %zu symbols, got %zu\n", symbols.size(), out.size());
    for (std::size_t i = 0; i < out.size() && i < symbols.size(); ++i) {
      if (out[i] != symbols[i]) {
        std::printf("  first mismatch at %zu: %d != %d\n", i, out[i], symbols[i]);
        break;
      }
    }
  }
}

}  // namespace

int main() {
  const Cdf cum = make_uniform();
  roundtrip(cum, {0, 1, 2, 3, 4, 5, 6, 7}, 96);
  roundtrip(cum, {61, 60, 59, 62, 0, 0, 0}, 96);  // include escape
  roundtrip(cum, {30, 31, 32}, 112);

  // U256 arithmetic sanity.
  U256 big = pow2(112);
  check(big.mul(993400u).div(993400u) == big, "mul/div by total");
  check(U256::from_u64(1000).add_u64(24).sub_u64(24) == U256::from_u64(1000),
        "add/sub");
  check(U256::from_u64(5) < U256::from_u64(6), "compare");

  if (failures == 0) {
    std::printf("js16_120 interval OK\n");
    return 0;
  }
  std::printf("js16_120 interval: %d failures\n", failures);
  return 1;
}
