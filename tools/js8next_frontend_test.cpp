#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "js8core/js8next/frontend.hpp"
#include "js8core/js8next/modulator.hpp"
#include "js8core/js8next/profile.hpp"
#include "js8core/js8next/wire.hpp"

namespace {

using namespace js8core::js8next;

struct Report {
  int failures = 0;
  void check(bool ok, const std::string& what) {
    if (!ok) {
      std::printf("FAIL: %s\n", what.c_str());
      ++failures;
    }
  }
};

std::uint64_t rng_state = 0x13198a2e03707344ULL;
double noise() {
  rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
  return (static_cast<double>(rng_state >> 11) / 9007199254740992.0) * 2.0 - 1.0;
}

// Synthesize one preamble plus block at a deliberate carrier offset, run it
// through the front end, and recover the lock from a window around the truth.
void check_lock(Report& report, const Profile& p, int rate) {
  const double offset = p.mode == Mode::Slow ? -1.35 : 1.72;
  const int pad = rate / 7;
  const auto payload = p.mode == Mode::Slow
                           ? std::vector<std::uint8_t>(14, 0x5a)
                           : std::vector<std::uint8_t>(12, 0x5a);
  std::vector<int> tones(p.preamble.begin(), p.preamble.end());
  const auto block = block_tones(p, 0, payload);
  for (std::uint8_t tone : block) tones.push_back(tone);

  WaveformConfig config;
  config.sample_rate = rate;
  config.center_hz = 1500.0 + offset;
  config.amplitude = 0.35;
  config.phase_rad = 0.73;
  const auto audio = waveform(p, tones, config);

  std::vector<float> padded(static_cast<std::size_t>(pad), 0.0f);
  padded.insert(padded.end(), audio.begin(), audio.end());
  padded.resize(padded.size() + static_cast<std::size_t>(rate) / 3, 0.0f);

  FrontEnd front(rate, 1500.0);
  Search search(p, 4.0, front.factor());
  std::vector<std::complex<double>> base;
  const int chunk = rate / 2;
  for (std::size_t i = 0; i < padded.size(); i += static_cast<std::size_t>(chunk)) {
    const std::size_t end = std::min(padded.size(), i + static_cast<std::size_t>(chunk));
    const auto part = front.process(
        std::span<const float>(padded.data() + i, end - i));
    base.insert(base.end(), part.begin(), part.end());
  }

  const int expected = pad / front.decimation() + front.delay();
  const int h = search.reference_samples();
  const int lead = 24;
  const int from = std::max(0, expected - lead);
  const int to = std::min(static_cast<int>(base.size()), expected + lead + h);
  const auto lock = search.scan(
      std::span<const std::complex<double>>(base.data() + from, to - from), 15.0);
  const std::string label =
      std::string(p.name) + " " + std::to_string(rate) + " Hz";
  report.check(lock.has_value(), label + " lock found");
  if (!lock) return;
  report.check(std::abs((from + lock->pos) - expected) <= 2,
               label + " lock position " + std::to_string(from + lock->pos) +
                   " vs " + std::to_string(expected));
  report.check(std::abs(lock->freq - offset) < 0.04,
               label + " lock frequency " + std::to_string(lock->freq) +
                   " vs " + std::to_string(offset));
  report.check(lock->metric >= 15.0, label + " lock metric");
  report.check(lock->amp > 0.76 && lock->amp <= 2.6, label + " lock amplitude");
}

}  // namespace

int main() {
  Report report;

  check_lock(report, kNormal, 12000);
  check_lock(report, kSlow, 12000);
  check_lock(report, kNormal, 48000);

  // Noise alone must not lock above the receiver threshold.
  {
    FrontEnd front(12000, 1500.0);
    Search search(kNormal, 4.0, front.factor());
    std::vector<float> audio(12000 * 2);
    for (float& sample : audio) sample = static_cast<float>(0.01 * noise());
    std::vector<std::complex<double>> base;
    for (std::size_t i = 0; i < audio.size(); i += 6000) {
      const auto part = front.process(
          std::span<const float>(audio.data() + i, std::min<std::size_t>(6000, audio.size() - i)));
      base.insert(base.end(), part.begin(), part.end());
    }
    const int h = search.reference_samples();
    const auto hit = search.scan(std::span<const std::complex<double>>(base),
                                 18.5);
    report.check(!hit.has_value(), "noise does not lock");
  }

  bool threw = false;
  try {
    FrontEnd bad(16000, 1500.0);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  report.check(threw, "unsupported rate rejected");

  if (report.failures == 0) {
    std::printf("js8next frontend OK: 0 checks failed\n");
    return 0;
  }
  std::printf("%d checks failed\n", report.failures);
  return 1;
}
