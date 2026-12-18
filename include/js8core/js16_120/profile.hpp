#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

// JS16 120 and JS32 120 — independent modes of the ByteFSK OTA/1 modem,
// complementary to JS8.
//
// This implementation follows the ByteFSK OTA/1 air interface: a turn carries
// one UTF-8 message in one of two profiles (JS16 120 or JS32 120), starting
// at an arbitrary time with a mode-specific preamble. It shares no on-air
// framing with the JS8 JSC/varicode layer.
namespace js8core::js16_120 {

// Profiles are wire identities, not user submodes. A turn is JS16 120 or
// JS32 120 only.
enum class Mode { Js16_120, Js32_120 };

inline constexpr int kPreambleSymbols = 24;
inline constexpr int kBlockSymbols = 108;
inline constexpr int kDataSymbols = 104;
inline constexpr std::array<int, 4> kPilotSlots = {8, 37, 65, 98};

// All normative constants for one OTA/1 profile.
struct Profile {
  Mode mode;
  std::string_view name;
  int tones = 0;          // M
  int payload_bytes = 0;  // k
  std::array<int, kPreambleSymbols> preamble{};
  std::array<int, 4> pilots{};

  // Symbols per second: R = 120 / M.
  constexpr double baud() const { return 120.0 / static_cast<double>(tones); }

  // Samples per symbol at `sample_rate`; exact when rate is divisible by 15.
  constexpr int symbol_samples(int sample_rate) const {
    return sample_rate * tones / 120;
  }

  // Audio frequency of tone 0 for a nominal audio center.
  constexpr double base(double center_hz) const {
    return center_hz - baud() * static_cast<double>(tones - 1) / 2.0;
  }

  // Audio frequency of one tone index.
  constexpr double tone_hz(double center_hz, int tone) const {
    return base(center_hz) + static_cast<double>(tone) * baud();
  }

  // Air time for a turn of `blocks` full blocks, excluding audio padding.
  constexpr double turn_seconds(int blocks) const {
    return static_cast<double>(kPreambleSymbols + kBlockSymbols * blocks) /
           baud();
  }

  // Sample count for a turn of `blocks` full blocks.
  constexpr std::size_t turn_samples(int blocks, int sample_rate) const {
    return static_cast<std::size_t>(kPreambleSymbols + kBlockSymbols * blocks) *
           static_cast<std::size_t>(symbol_samples(sample_rate));
  }

  // Total channel-coded bits: payload plus CRC-32.
  constexpr int block_bits() const { return 8 * (payload_bytes + 4); }

  // Per-data-symbol input width for the tree mapping.
  constexpr int width(int i) const {
    const int bits = block_bits();
    return (i + 1) * bits / kDataSymbols - i * bits / kDataSymbols;
  }
};

inline constexpr Profile kJs16_120{
    Mode::Js16_120,
    "js16-120",
    16,
    12,
    {11, 0, 9, 5, 4, 0, 10, 4, 13, 13, 9, 9, 13, 8, 3, 7,
     5, 0, 15, 2, 11, 14, 14, 0},
    {8, 12, 9, 15},
};

inline constexpr Profile kJs32_120{
    Mode::Js32_120,
    "js32-120",
    32,
    14,
    {23, 26, 20, 20, 10, 5, 20, 8, 15, 8, 20, 20, 7, 20, 9, 0,
     27, 19, 31, 28, 11, 7, 28, 26},
    {22, 19, 1, 5},
};

constexpr Profile const& profile(Mode mode) {
  return mode == Mode::Js32_120 ? kJs32_120 : kJs16_120;
}

constexpr Profile const& profile_of(std::string_view name) {
  return (name == "js32-120" || name == "slow") ? kJs32_120 : kJs16_120;
}

// OTA/1 wire profile names ("normal" and "slow") remain accepted as aliases
// for the reference vectors and older callers.
inline std::optional<Mode> mode_from_name(std::string_view name) {
  if (name == "js16-120" || name == "normal") return Mode::Js16_120;
  if (name == "js32-120" || name == "slow") return Mode::Js32_120;
  return std::nullopt;
}

// The 108-slot grid for one block: -1 marks a tree-coded data slot, a
// non-negative value marks the fixed pilot tone.
constexpr std::array<int, kBlockSymbols> make_grid(Profile const& p) {
  std::array<int, kBlockSymbols> grid{};
  grid.fill(-1);
  for (std::size_t i = 0; i < kPilotSlots.size(); ++i) {
    grid[static_cast<std::size_t>(kPilotSlots[i])] = p.pilots[i];
  }
  return grid;
}

}  // namespace js8core::js16_120
