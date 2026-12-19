#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "js8core/js16_120/profile.hpp"

namespace js8core::js16_120 {

struct WaveformConfig {
  int sample_rate = 12000;
  double center_hz = 1500.0;
  double amplitude = 0.5;
  double phase_rad = 0.0;
  // Linear carrier drift in Hz/s, used only by tests and channel simulation.
  double drift_hz_per_s = 0.0;
  double ramp_ms = 5.0;
};

// Continuous-phase, real-valued samples for a complete tone sequence. Phase is
// preserved across every symbol boundary, including pilots and block edges, and
// sine-squared ramps are applied inside the first and last `ramp_ms`.
std::vector<float> waveform(Profile const& profile, std::span<const int> tones,
                            WaveformConfig const& config = {});

std::vector<float> waveform(Profile const& profile,
                            std::span<const std::uint8_t> tones,
                            WaveformConfig const& config = {});

// Streaming modulator. Feed tone indices in arbitrary batches and set `final`
// on the last batch so the release ramp is applied. The phase clock is
// absolute, so splitting a turn across calls is sample-identical to one call.
class Modulator {
 public:
  Modulator(Profile const& profile, int sample_rate = 12000,
            double center_hz = 1500.0, double amplitude = 0.5,
            double ramp_ms = 5.0);

  Profile const& profile() const { return profile_; }
  bool finished() const { return finished_; }

  std::vector<float> feed(std::span<const int> tones, bool final = false);
  std::vector<float> feed(std::span<const std::uint8_t> tones,
                          bool final = false);

 private:
  Profile const& profile_;
  int sample_rate_ = 12000;
  double center_hz_ = 1500.0;
  double amplitude_ = 0.5;
  int symbol_samples_ = 0;
  int ramp_samples_ = 0;
  std::vector<double> ramp_;
  std::int64_t emitted_ = 0;
  bool finished_ = false;
};

}  // namespace js8core::js16_120
