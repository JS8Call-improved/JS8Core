#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace js8core::js16_120::detail {

// Minimal unsigned 256-bit integer for the source interval coder. The interval is
// at most 2^(8*k) with k <= 14 (112 bits); a 256-bit intermediate comfortably
// holds `size * cumulative_count` before division.
struct U256 {
  std::array<std::uint64_t, 4> limb{};  // least significant first

  static constexpr U256 from_u64(std::uint64_t value) {
    U256 out;
    out.limb[0] = value;
    return out;
  }

  bool is_zero() const {
    return limb[0] == 0 && limb[1] == 0 && limb[2] == 0 && limb[3] == 0;
  }

  std::uint64_t low64() const { return limb[0]; }

  // Big-endian byte span, up to 32 bytes.
  static U256 from_be(const std::uint8_t* data, std::size_t size) {
    U256 out;
    for (std::size_t i = 0; i < size; ++i) {
      out = out.mul(256);
      out = out.add(from_u64(data[i]));
    }
    return out;
  }

  U256 add(U256 const& other) const {
    U256 out;
    std::uint64_t carry = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const unsigned __int128 sum =
          static_cast<unsigned __int128>(limb[i]) + other.limb[i] + carry;
      out.limb[i] = static_cast<std::uint64_t>(sum);
      carry = static_cast<std::uint64_t>(sum >> 64);
    }
    return out;
  }

  // Requires *this >= other.
  U256 sub(U256 const& other) const {
    U256 out;
    std::uint64_t borrow = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const std::uint64_t a = limb[i];
      const std::uint64_t b = other.limb[i];
      const std::uint64_t diff = a - b;
      const std::uint64_t borrow_out = (a < b) ? 1u : 0u;
      const std::uint64_t result = diff - borrow;
      const std::uint64_t borrow2 = (diff < borrow) ? 1u : 0u;
      out.limb[i] = result;
      borrow = borrow_out | borrow2;
    }
    return out;
  }

  U256 add_u64(std::uint64_t value) const { return add(from_u64(value)); }
  U256 sub_u64(std::uint64_t value) const { return sub(from_u64(value)); }

  U256 mul(std::uint32_t factor) const {
    U256 out;
    unsigned __int128 carry = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const unsigned __int128 product =
          static_cast<unsigned __int128>(limb[i]) * factor + carry;
      out.limb[i] = static_cast<std::uint64_t>(product);
      carry = product >> 64;
    }
    return out;
  }

  // Divide by a small factor, returning the quotient.
  U256 div(std::uint32_t divisor, std::uint32_t* remainder = nullptr) const {
    U256 out;
    unsigned __int128 rem = 0;
    for (std::size_t i = 4; i-- > 0;) {
      const unsigned __int128 cur = (rem << 64) | limb[i];
      out.limb[i] = static_cast<std::uint64_t>(cur / divisor);
      rem = cur % divisor;
    }
    if (remainder) *remainder = static_cast<std::uint32_t>(rem);
    return out;
  }

  int compare(U256 const& other) const {
    for (std::size_t i = 4; i-- > 0;) {
      if (limb[i] != other.limb[i]) return limb[i] < other.limb[i] ? -1 : 1;
    }
    return 0;
  }

  bool operator==(U256 const& other) const { return compare(other) == 0; }
  bool operator!=(U256 const& other) const { return compare(other) != 0; }
  bool operator<(U256 const& other) const { return compare(other) < 0; }
  bool operator<=(U256 const& other) const { return compare(other) <= 0; }

  // Write the low `size` bytes in big-endian order.
  void to_be(std::uint8_t* out, std::size_t size) const {
    for (std::size_t i = 0; i < size; ++i) {
      const std::size_t byte_index = size - 1 - i;  // 0 = least significant
      const std::uint64_t word = limb[byte_index / 8];
      out[i] = static_cast<std::uint8_t>((word >> (8 * (byte_index % 8))) & 0xFFu);
    }
  }
};

}  // namespace js8core::js16_120::detail
