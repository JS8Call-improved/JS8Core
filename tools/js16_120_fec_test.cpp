#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

#include "js8core/js16_120/fec.hpp"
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

std::string to_hex(std::span<const std::uint8_t> bytes) {
  std::string out;
  char buffer[3];
  for (std::uint8_t b : bytes) {
    std::snprintf(buffer, sizeof(buffer), "%02x", b);
    out += buffer;
  }
  return out;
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

std::vector<std::uint8_t> coded_bits(const Profile& p, std::uint16_t seq,
                                     std::span<const std::uint8_t> payload) {
  std::vector<std::uint8_t> coded(payload.begin(), payload.end());
  const std::uint32_t crc = block_crc(p, seq, payload);
  coded.push_back(static_cast<std::uint8_t>(crc >> 24));
  coded.push_back(static_cast<std::uint8_t>(crc >> 16));
  coded.push_back(static_cast<std::uint8_t>(crc >> 8));
  coded.push_back(static_cast<std::uint8_t>(crc));
  return coded;
}

int bit_at(std::span<const std::uint8_t> bytes, int index) {
  return (bytes[static_cast<std::size_t>(index / 8)] >>
          (7 - index % 8)) &
         1;
}

// Feed one-hot rows for a known tone sequence and confirm the payload, the
// live draft prefix, and the CRC-gated check all agree.
void check_beam(Report& report, const Profile& p, std::uint16_t seq,
                std::span<const std::uint8_t> payload) {
  const auto tones = block_tones(p, seq, payload);
  report.check(tones.size() == static_cast<std::size_t>(kBlockSymbols),
               std::string(p.name) + " seq " + std::to_string(seq) +
                   " tone count");
  if (tones.size() != static_cast<std::size_t>(kBlockSymbols)) return;

  const auto coded = coded_bits(p, seq, payload);
  const auto grid = make_grid(p);

  BeamDecoder beam(p, seq, 8192);
  const std::string label =
      std::string(p.name) + " seq " + std::to_string(seq);
  int slot = 0;
  int consumed = 0;
  bool draft_ok = true;
  for (int i = 0; i < kDataSymbols; ++i) {
    while (grid[static_cast<std::size_t>(slot)] >= 0) ++slot;
    std::vector<double> ll(static_cast<std::size_t>(p.tones), -12.0);
    ll[tones[static_cast<std::size_t>(slot)]] = 0.0;
    report.check(beam.step(ll), label + " step");
    ++slot;
    consumed += p.width(i);

    std::vector<std::uint8_t> draft;
    const int usable = beam.draft(draft);
    if (usable < 0 || usable > consumed ||
        draft.size() != static_cast<std::size_t>(p.payload_bytes)) {
      draft_ok = false;
      break;
    }
    for (int b = 0; b < usable; ++b) {
      if (bit_at(draft, b) != bit_at(coded, b)) {
        draft_ok = false;
        break;
      }
    }
    if (!draft_ok) break;
  }
  report.check(draft_ok, label + " draft prefix");
  report.check(beam.slots() == kDataSymbols, label + " slot count");

  std::vector<std::uint8_t> decoded;
  report.check(beam.check(decoded), label + " check passes");
  report.check(decoded == std::vector<std::uint8_t>(payload.begin(),
                                                    payload.end()),
               label + " decoded payload " + to_hex(decoded));
}

void check_js32_120_list(Report& report, const Profile& p, std::uint16_t seq,
                     std::span<const std::uint8_t> payload) {
  const auto tones = block_tones(p, seq, payload);
  const auto grid = make_grid(p);
  std::vector<double> ll(104u * 32u, -12.0);
  int row = 0;
  for (int slot = 0; slot < kBlockSymbols; ++slot) {
    if (grid[static_cast<std::size_t>(slot)] >= 0) continue;
    ll[static_cast<std::size_t>(row * 32 + tones[static_cast<std::size_t>(slot)])] =
        0.0;
    ++row;
  }
  const auto got = js32_120_list(p, seq, 4096, ll);
  report.check(got.has_value(), "js32-120 list finds a path");
  if (!got) return;
  report.check(*got == std::vector<std::uint8_t>(payload.begin(),
                                                  payload.end()),
               "js32-120 list payload " + to_hex(*got));

  // Even a one-entry list can recover when one CRC row favors the wrong
  // branch, provided the rest of the codeword supports the payload and CRC.
  const int first_crc = p.payload_symbols();
  const auto row_begin = ll.begin() + first_crc * p.tones;
  const auto row_end = row_begin + p.tones;
  const auto observed = std::max_element(row_begin, row_end);
  std::fill(row_begin, row_end, 0.0);
  *observed = -1.0;
  report.check(js32_120_list(p, seq, 1, ll) == got,
               "js32-120 list scores the complete CRC suffix");

  // A strong payload is insufficient if none of its CRC tones were observed.
  std::fill(row_begin, ll.end(), 0.0);
  report.check(!js32_120_list(p, seq, 4096, ll),
               "js32-120 list rejects an erased CRC suffix");
}

std::uint64_t rng_state = 0x243f6a8885a308d3ULL;
double uniform() {
  rng_state = rng_state * 6364136223846793005ULL + 1442695040888963407ULL;
  return static_cast<double>(rng_state >> 11) / 9007199254740992.0;
}

}  // namespace

int main() {
  Report report;

  // Each shipped payload survives the list decoder with perfect likelihoods,
  // and its draft agrees bit for bit with the encoder.
  for (const auto& expected : testdata::kExpectedBlocks) {
    const auto payload = from_hex(expected.payload_hex);
    const Profile& p = profile(expected.mode);
    check_beam(report, p, static_cast<std::uint16_t>(expected.seq), payload);
  }

  // JS32 120 deep lists recover the same payload from a full 104 x 32 block.
  for (const auto& expected : testdata::kExpectedBlocks) {
    if (expected.mode != Mode::Js32_120) continue;
    const auto payload = from_hex(expected.payload_hex);
    check_js32_120_list(report, kJs32_120, static_cast<std::uint16_t>(expected.seq),
                    payload);
  }

  // A complete, noise-free block from the old CRC domain is incompatible.
  for (const Profile* p : {&kJs16_120, &kJs32_120}) {
    const auto& slots = p->mode == Mode::Js16_120 ? testdata::kJs16_120LegacySlots
                                                : testdata::kJs32_120LegacySlots;
    const auto grid = make_grid(*p);
    BeamDecoder beam(*p, 0, 128);
    std::vector<double> likelihoods;
    for (int slot = 0; slot < kBlockSymbols; ++slot) {
      if (grid[slot] >= 0) continue;
      std::vector<double> row(p->tones, -24.0);
      row[slots[slot]] = 0.0;
      beam.step(row);
      likelihoods.insert(likelihoods.end(), row.begin(), row.end());
    }
    std::vector<std::uint8_t> payload;
    report.check(!beam.check(payload), std::string(p->name) + " rejects legacy CRC");
    if (p->mode == Mode::Js32_120) {
      report.check(!js32_120_list(*p, 0, 4096, likelihoods),
                   "js32-120 deep list rejects legacy CRC");
    }
  }

  // Random likelihoods must not fabricate a CRC-valid payload.
  {
    std::vector<double> noise(104u * 32u);
    for (double& value : noise) value = uniform() * 4.0 - 2.0;
    report.check(!js32_120_list(kJs32_120, 0, 512, noise).has_value(),
                 "js32-120 list rejects noise");
  }
  {
    BeamDecoder beam(kJs16_120, 0, 2048);
    for (int i = 0; i < kDataSymbols; ++i) {
      std::vector<double> row(16);
      for (double& value : row) value = uniform() * 4.0 - 2.0;
      report.check(beam.step(row), "noise step");
    }
    std::vector<std::uint8_t> payload;
    report.check(!beam.check(payload), "beam rejects noise");
  }

  // Contract violations are reported, not silently accepted.
  bool threw = false;
  try {
    BeamDecoder beam(kJs16_120, 0, 0);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  report.check(threw, "zero list size rejected");
  threw = false;
  try {
    std::vector<double> ll(104u * 32u, 0.0);
    (void)js32_120_list(kJs16_120, 0, 8, ll);
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  report.check(threw, "js16-120 profile rejected by js32-120 list");

  if (report.failures == 0) {
    std::printf("js16_120 fec OK: %zu blocks, 0 checks failed\n",
                std::size(testdata::kExpectedBlocks));
    return 0;
  }
  std::printf("%d checks failed\n", report.failures);
  return 1;
}
