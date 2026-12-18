#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <vector>

#include "js8core/js16_120/modulator.hpp"
#include "js8core/js16_120/profile.hpp"
#include "js8core/js16_120/wire.hpp"
#include "vectors.inc"

namespace {

using namespace js8core::js16_120;

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::vector<std::uint8_t> from_hex(const char* text) {
  std::vector<std::uint8_t> bytes;
  for (const char* p = text; p[0] && p[1]; p += 2) {
    const int hi = hex_digit(p[0]);
    const int lo = hex_digit(p[1]);
    if (hi < 0 || lo < 0) break;
    bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
  }
  return bytes;
}

std::string to_hex(std::uint32_t value) {
  char buffer[9];
  std::snprintf(buffer, sizeof(buffer), "%08x", value);
  return buffer;
}

struct Report {
  int failures = 0;
  void check(bool ok, const std::string& what) {
    if (!ok) {
      std::printf("FAIL: %s\n", what.c_str());
      ++failures;
    }
  }
};

}  // namespace

int main() {
  Report report;

  // Profile constants match the normative preambles.
  report.check(
      std::equal(kJs16_120.preamble.begin(), kJs16_120.preamble.end(),
                 std::begin(testdata::kJs16_120Preamble)),
      "js16-120 preamble");
  report.check(
      std::equal(kJs32_120.preamble.begin(), kJs32_120.preamble.end(),
                 std::begin(testdata::kJs32_120Preamble)),
      "js32-120 preamble");

  // Mode names and the legacy OTA/1 alias strings map to the expected profile.
  report.check(kJs16_120.name == "js16-120", "js16-120 profile name");
  report.check(kJs32_120.name == "js32-120", "js32-120 profile name");
  report.check(mode_from_name("js16-120") == Mode::Js16_120, "js16-120 mode name");
  report.check(mode_from_name("js32-120") == Mode::Js32_120, "js32-120 mode name");
  report.check(mode_from_name("normal") == Mode::Js16_120, "normal alias");
  report.check(mode_from_name("slow") == Mode::Js32_120, "slow alias");
  report.check(!mode_from_name("unknown").has_value(), "unknown mode rejected");
  report.check(profile_of("js32-120").mode == Mode::Js32_120,
               "profile_of js32-120");
  report.check(profile_of("slow").mode == Mode::Js32_120, "profile_of slow alias");

  // Tree-mapping widths sum to the block bit count and are one or two bits.
  for (const Profile* p : {&kJs16_120, &kJs32_120}) {
    int total = 0;
    for (int i = 0; i < kDataSymbols; ++i) {
      const int w = p->width(i);
      report.check(w == 1 || w == 2, "width range");
      total += w;
    }
    report.check(total == p->block_bits(), "width sum");
  }

  // Every shipped golden block reproduces its CRC and full 108-slot tone map.
  for (const auto& expected : testdata::kExpectedBlocks) {
    const auto mode = mode_from_name(expected.mode);
    report.check(mode.has_value(), std::string("mode ") + expected.mode);
    if (!mode) continue;
    const Profile& p = profile(*mode);
    const auto payload = from_hex(expected.payload_hex);
    report.check(static_cast<int>(payload.size()) == p.payload_bytes,
                 std::string(expected.mode) + " payload length");

    const auto crc = block_crc(p, static_cast<std::uint16_t>(expected.seq), payload);
    report.check(to_hex(crc) == expected.crc_hex,
                 std::string(expected.mode) + " seq " + std::to_string(expected.seq) +
                     " crc " + to_hex(crc) + " != " + expected.crc_hex);

    const auto tones =
        block_tones(p, static_cast<std::uint16_t>(expected.seq), payload);
    report.check(tones.size() == kBlockSymbols,
                 std::string(expected.mode) + " tone count");
    if (tones.size() == kBlockSymbols) {
      report.check(std::equal(tones.begin(), tones.end(), expected.slots),
                   std::string(expected.mode) + " seq " +
                       std::to_string(expected.seq) + " tone map");
    }
  }

  constexpr double kPi = 3.14159265358979323846;
  for (const Profile* p : {&kJs16_120, &kJs32_120}) {
    const auto mode = p->mode;
    // Use the first golden block of this mode as a representative waveform.
    const testdata::ExpectedBlock* block = nullptr;
    for (const auto& candidate : testdata::kExpectedBlocks) {
      if (mode_from_name(candidate.mode) == mode) {
        block = &candidate;
        break;
      }
    }
    report.check(block != nullptr, "waveform source block");
    if (block == nullptr) continue;

    std::vector<int> tones(p->preamble.begin(), p->preamble.end());
    const auto data = block_tones(*p, 0, from_hex(block->payload_hex));
    tones.insert(tones.end(), data.begin(), data.end());

    const auto samples = waveform(*p, std::span<const int>(tones));
    report.check(samples.size() == p->turn_samples(1, 12000),
                 std::string(p->name) + " turn sample count");
    report.check(!samples.empty() && std::abs(samples.front()) < 1e-6f &&
                     std::abs(samples.back()) < 1e-6f,
                 std::string(p->name) + " ramp endpoints");

    const double max_hz = p->tone_hz(1500.0, p->tones - 1);
    const double step = 0.5 * 2.0 * kPi * max_hz / 12000.0;
    const float bound = static_cast<float>(step * 1.5 + 1e-3);
    bool continuous = true;
    float worst = 0.0f;
    for (std::size_t i = 1; i < samples.size(); ++i) {
      const float delta = std::abs(samples[i] - samples[i - 1]);
      worst = std::max(worst, delta);
      if (delta > bound) continuous = false;
    }
    report.check(continuous, std::string(p->name) + " continuous phase, worst step " +
                                 std::to_string(worst) + " bound " +
                                 std::to_string(bound));

    // Streaming in two batches equals the buffered render.
    Modulator modulator(*p, 12000, 1500.0, 0.5, 5.0);
    const std::size_t split = tones.size() / 2;
    auto first = modulator.feed(std::span<const int>(tones.data(), split), false);
    auto second = modulator.feed(
        std::span<const int>(tones.data() + split, tones.size() - split), true);
    first.insert(first.end(), second.begin(), second.end());
    bool identical = first.size() == samples.size();
    for (std::size_t i = 0; identical && i < samples.size(); ++i) {
      identical = std::abs(first[i] - samples[i]) < 1e-6f;
    }
    report.check(identical, std::string(p->name) + " streaming equals buffered");
  }

  if (report.failures == 0) {
    std::printf("js16_120 wire OK: %zu golden blocks, %d checks failed\n",
                std::size(testdata::kExpectedBlocks), report.failures);
    return 0;
  }
  std::printf("js16_120 wire: %d checks failed\n", report.failures);
  return 1;
}
