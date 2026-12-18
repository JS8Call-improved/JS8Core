#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "js8core/js16_120/profile.hpp"

namespace js8core::js16_120 {

// CRC-32/ISO-HDLC (the reflected 0xEDB88320 polynomial with all-ones initial
// register and final XOR), equivalent to zlib.crc32().
std::uint32_t crc32(std::span<const std::uint8_t> data);

inline constexpr std::uint8_t kWireRevision = 2;

// Block check over the revision 2 domain: "BFS\x02" || M || seq (big-endian) ||
// payload. M is the profile tone count (16 or 32).
std::uint32_t block_crc(Profile const& profile, std::uint16_t seq,
                        std::span<const std::uint8_t> payload);

// The 108 on-air tone indices for one block, including the four pilots. The
// payload must be exactly profile.payload_bytes long; the CRC is appended
// internally. Data tones consume one or two payload/CRC bits each through the
// splitmix-style tree mapping.
std::vector<std::uint8_t> block_tones(Profile const& profile, std::uint16_t seq,
                                      std::span<const std::uint8_t> payload);

}  // namespace js8core::js16_120
