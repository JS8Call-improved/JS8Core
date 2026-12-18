#pragma once

#include <array>
#include <complex>
#include <deque>
#include <vector>

#include "js8core/js16_120/tracker.hpp"

namespace js8core::js16_120::detail {

struct Capture {
  int seq;
  std::vector<std::complex<double>> observations;
  std::vector<int> known;
  std::array<double, 4> phase;
  double amplitude;

  Capture(int seq, const Track& track);
  void verify(std::span<const std::uint8_t> tones);
};

std::vector<std::vector<double>> anchored(const Capture& target,
    const std::deque<Capture>& previous, const Capture* following = nullptr);
std::vector<double> constant_fit(const Capture& target,
                                 const std::deque<Capture>& previous);
std::vector<double> shifted_endpoint(const Capture& target, double shift);

}  // namespace js8core::js16_120::detail
