#pragma once

#include <array>
#include <complex>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "js8core/js16_120/frontend.hpp"
#include "js8core/js16_120/profile.hpp"

namespace js8core::js16_120 {

// Causal phase tracking for one transmission. Every call to step() consumes
// three timing taps for one slot, starting with the 24 preamble symbols. The
// bank keeps one phase hypothesis per timing, frequency drift and drift rate;
// decisions from completed blocks inform tracking but never the other way
// round.
class Track {
 public:
  Track(Profile const& profile, Lock const& lock);
  ~Track();

  Track(Track&&) noexcept;
  Track& operator=(Track&&) noexcept;
  Track(Track const&) = delete;
  Track& operator=(Track const&) = delete;

  // `samples` holds three symbol-length timing taps (-1, 0, +1) and `slot` is
  // the absolute slot index. Returns one row of natural-log tone likelihoods.
  std::vector<double> step(std::span<const std::complex<double>> samples,
                           int slot);

  // Refit phase, frequency and drift over the observed slots, returning the
  // 104 x tones data-slot likelihoods of the current block.
  std::vector<double> replay();

  // A constrained constant-drift alternative used when the main fit fails.
  std::vector<double> alternative();

  // Advance the bank to the next block. `encoded` may hold the 104 verified
  // data tones, or be empty when the block did not check.
  void next_block(std::span<const std::uint8_t> encoded);

  int slots() const { return slots_; }
  int tones() const { return profile_.tones; }
  double amplitude() const { return amplitude_; }
  const std::vector<int>& known() const { return known_; }
  const std::vector<std::complex<double>>& observations() const {
    return observations_;
  }
  // Out[6..9] are timing tap, fractional phase, frequency and drift.
  const std::array<double, 10>& output() const { return out_; }

 private:
  struct Bank;

  void add(std::span<const std::complex<double>> z);
  std::vector<double> fit(std::span<const int> known);
  void set_bank(double freq, double drift, double spread);

  Profile profile_;
  double amplitude_ = 1.0;
  double scale_ = 1.0;
  double coarse_ = 0.0;
  double freq_ = 0.0;
  std::vector<int> known_;
  std::vector<std::complex<double>> observations_;
  std::unique_ptr<Bank> bank_;
  std::array<double, 10> out_{};
  std::array<double, 4> coarse_fit_{};
  int slots_ = 0;
};

}  // namespace js8core::js16_120
