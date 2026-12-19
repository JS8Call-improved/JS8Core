#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "js8core/js16_120/profile.hpp"

namespace js8core::js16_120 {

// One CRC-checked list decoder per block, over the 104 tree-coded data slots.
//
// Feed one row of natural-log tone likelihoods per data slot, in ascending
// tone order and without pilot rows. The decoder keeps the best `list_size`
// paths and never consumes the CRC before the payload is complete, so it can
// also produce a speculative text preview during reception.
class BeamDecoder {
 public:
  // Throws std::invalid_argument for an invalid sequence or list size.
  BeamDecoder(Profile const& profile, std::uint16_t seq, int list_size);
  ~BeamDecoder();

  BeamDecoder(BeamDecoder&&) noexcept;
  BeamDecoder& operator=(BeamDecoder&&) noexcept;
  BeamDecoder(BeamDecoder const&) = delete;
  BeamDecoder& operator=(BeamDecoder const&) = delete;

  // Advance one data slot. Returns false when all 104 slots are consumed or
  // the row does not have exactly profile.tones finite entries.
  bool step(std::span<const double> likelihoods);

  // Payload of the current best path plus the number of leading bits shared by
  // paths within `epsilon` of the survivor weight. Returns -1 before any step.
  int draft(std::vector<std::uint8_t>& payload, double epsilon = 1e-4) const;

  // Up to four highest-scoring prefixes, with undecoded payload bits zeroed.
  std::vector<std::vector<std::uint8_t>> strongest_payloads() const;

  // After all 104 slots, true when a surviving path matches the block CRC-32.
  bool check(std::vector<std::uint8_t>& payload) const;

  int slots() const;

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

// JS32 120 deep list search over a full 104 x 32 likelihood block. Returns
// the best payload whose full codeword has sufficient tone evidence,
// otherwise null. The search scores the CRC tones for each retained payload.
// Throws std::invalid_argument for a non-JS32 120 profile,
// width outside [1, 524288], or a likelihood block of the wrong shape.
std::optional<std::vector<std::uint8_t>> js32_120_list(
    Profile const& profile, std::uint16_t seq, int width,
    std::span<const double> likelihoods);

}  // namespace js8core::js16_120
