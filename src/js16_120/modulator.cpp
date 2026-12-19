#include "js8core/js16_120/modulator.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

namespace js8core::js16_120 {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

void validate_parameters(int sample_rate, double center_hz, double amplitude) {
  if (sample_rate < 6000 || sample_rate % 15 != 0) {
    throw std::invalid_argument(
        "JS16 120 audio rate must be at least 6000 and divisible by 15");
  }
  if (center_hz <= 200.0 || center_hz >= sample_rate / 2.0 - 200.0) {
    throw std::invalid_argument("JS16 120 center must leave 200 Hz margins");
  }
  if (amplitude <= 0.0 || amplitude > 1.0) {
    throw std::invalid_argument("JS16 120 amplitude must be in (0, 1]");
  }
}

std::vector<double> make_ramp(int samples) {
  if (samples <= 0) return {};
  std::vector<double> edge(static_cast<std::size_t>(samples));
  for (int j = 0; j < samples; ++j) {
    const double s = std::sin(0.5 * kPi * static_cast<double>(j) /
                              static_cast<double>(samples));
    edge[static_cast<std::size_t>(j)] = s * s;
  }
  return edge;
}

double ramp_gain(double ramp_ms, int sample_rate) {
  const double n = std::lround(ramp_ms * sample_rate / 1000.0);
  return n;
}

}  // namespace

std::vector<float> waveform(Profile const& profile, std::span<const int> tones,
                            WaveformConfig const& config) {
  validate_parameters(config.sample_rate, config.center_hz, config.amplitude);
  if (tones.empty()) throw std::invalid_argument("JS16 120 tone sequence is empty");
  for (int tone : tones) {
    if (tone < 0 || tone >= profile.tones) {
      throw std::invalid_argument("JS16 120 tone out of range");
    }
  }

  const int ns = profile.symbol_samples(config.sample_rate);
  const double rate = static_cast<double>(config.sample_rate);
  const double base = profile.base(config.center_hz);
  const double baud = profile.baud();

  const std::size_t total =
      static_cast<std::size_t>(tones.size()) * static_cast<std::size_t>(ns);
  std::vector<float> samples(total);
  for (std::size_t sym = 0; sym < tones.size(); ++sym) {
    const double t0 = static_cast<double>(sym * static_cast<std::size_t>(ns)) / rate;
    const double offset = static_cast<double>(tones[sym]) * baud;
    for (int j = 0; j < ns; ++j) {
      const double t = t0 + static_cast<double>(j) / rate;
      double cycles = base * t + offset * static_cast<double>(j) / rate;
      if (config.drift_hz_per_s != 0.0) {
        cycles += 0.5 * config.drift_hz_per_s * t * t;
      }
      samples[sym * static_cast<std::size_t>(ns) + static_cast<std::size_t>(j)] =
          static_cast<float>(config.amplitude *
                             std::cos(kTwoPi * cycles + config.phase_rad));
    }
  }

  int ramp = static_cast<int>(ramp_gain(config.ramp_ms, config.sample_rate));
  ramp = std::min(ramp, static_cast<int>(total / 2));
  if (ramp > 0) {
    const std::vector<double> edge = make_ramp(ramp);
    for (int j = 0; j < ramp; ++j) {
      samples[static_cast<std::size_t>(j)] *=
          static_cast<float>(edge[static_cast<std::size_t>(j)]);
      samples[total - 1 - static_cast<std::size_t>(j)] *=
          static_cast<float>(edge[static_cast<std::size_t>(j)]);
    }
  }
  return samples;
}

std::vector<float> waveform(Profile const& profile,
                            std::span<const std::uint8_t> tones,
                            WaveformConfig const& config) {
  std::vector<int> indices(tones.begin(), tones.end());
  return waveform(profile, std::span<const int>(indices), config);
}

Modulator::Modulator(Profile const& profile, int sample_rate, double center_hz,
                     double amplitude, double ramp_ms)
    : profile_(profile),
      sample_rate_(sample_rate),
      center_hz_(center_hz),
      amplitude_(amplitude),
      symbol_samples_(profile.symbol_samples(sample_rate)),
      ramp_samples_(static_cast<int>(ramp_gain(ramp_ms, sample_rate))),
      ramp_(make_ramp(ramp_samples_)) {
  validate_parameters(sample_rate, center_hz, amplitude);
  if (ramp_ms < 0.0) throw std::invalid_argument("JS16 120 ramp must be non-negative");
}

std::vector<float> Modulator::feed(std::span<const int> tones, bool final) {
  if (finished_) throw std::logic_error("JS16 120 modulator already finished");
  if (tones.empty()) {
    if (final) throw std::invalid_argument("JS16 120 needs a final tone");
    return {};
  }
  for (int tone : tones) {
    if (tone < 0 || tone >= profile_.tones) {
      throw std::invalid_argument("JS16 120 tone out of range");
    }
  }

  const double rate = static_cast<double>(sample_rate_);
  const double base = profile_.base(center_hz_);
  const double baud = profile_.baud();
  const std::size_t ns = static_cast<std::size_t>(symbol_samples_);

  const std::size_t count = tones.size();
  std::vector<float> samples(count * ns);
  for (std::size_t sym = 0; sym < count; ++sym) {
    const std::int64_t absolute = emitted_ + static_cast<std::int64_t>(sym);
    const double t0 = static_cast<double>(absolute * static_cast<std::int64_t>(ns)) / rate;
    const double offset = static_cast<double>(tones[sym]) * baud;
    for (std::size_t j = 0; j < ns; ++j) {
      const double t = t0 + static_cast<double>(j) / rate;
      const double cycles = base * t + offset * static_cast<double>(j) / rate;
      samples[sym * ns + j] =
          static_cast<float>(amplitude_ *
                             std::cos(kTwoPi * cycles));
    }
  }

  const int ramp = ramp_samples_;
  if (ramp > 0) {
    if (emitted_ == 0) {
      const int start = std::min(ramp, static_cast<int>(samples.size()));
      for (int j = 0; j < start; ++j) {
        samples[static_cast<std::size_t>(j)] *=
            static_cast<float>(ramp_[static_cast<std::size_t>(j)]);
      }
    }
    if (final) {
      const int end = std::min(ramp, static_cast<int>(samples.size()));
      for (int j = 0; j < end; ++j) {
        samples[samples.size() - 1 - static_cast<std::size_t>(j)] *=
            static_cast<float>(ramp_[static_cast<std::size_t>(j)]);
      }
    }
  }

  emitted_ += static_cast<std::int64_t>(count);
  finished_ = final;
  return samples;
}

std::vector<float> Modulator::feed(std::span<const std::uint8_t> tones, bool final) {
  std::vector<int> indices(tones.begin(), tones.end());
  return feed(std::span<const int>(indices), final);
}

}  // namespace js8core::js16_120
