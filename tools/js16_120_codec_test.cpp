#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "js8core/js16_120/codec.hpp"
#include "js8core/js16_120/profile.hpp"
#include "js8core/js16_120/wire.hpp"
#include "codec_vectors.inc"

namespace {

using namespace js8core::js16_120;

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::vector<std::uint8_t> from_hex(std::string_view text) {
  std::vector<std::uint8_t> bytes;
  for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
    const int hi = hex_digit(text[i]);
    const int lo = hex_digit(text[i + 1]);
    if (hi < 0 || lo < 0) break;
    bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
  }
  return bytes;
}

std::string to_hex(std::span<const std::uint8_t> bytes) {
  static const char kDigits[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (std::uint8_t byte : bytes) {
    out.push_back(kDigits[byte >> 4]);
    out.push_back(kDigits[byte & 0x0F]);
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

}  // namespace

int main(int argc, char** argv) {
  const char* path = argc > 1 ? argv[1] : std::getenv("JS16_120_MODEL");
#ifdef JS16_120_MODEL_FILE
  if (path == nullptr) path = JS16_120_MODEL_FILE;
#endif
  if (path == nullptr) {
    std::printf("SKIP: set JS16_120_MODEL to the compact model file\n");
    return 77;
  }

  Report report;
  Codec codec;
  try {
    codec = Codec::load(path);
  } catch (const std::exception& error) {
    std::printf("FAIL: cannot load model: %s\n", error.what());
    return 1;
  }

  // Golden CDF snapshots exercise the whole predictor stack.
  for (const auto& expected : testdata::kExpectedCdf) {
    const auto cum = codec.cdf(expected.context);
    bool equal = true;
    for (std::size_t i = 0; i < cum.size(); ++i) {
      equal = equal && cum[i] == expected.cum[i];
    }
    report.check(equal, std::string("cdf \"") + expected.context + "\"");
    if (!equal) {
      for (std::size_t i = 0; i < cum.size(); ++i) {
        if (cum[i] != expected.cum[i]) {
          std::printf("  first mismatch at %zu: %u != %u\n", i, cum[i],
                      expected.cum[i]);
          break;
        }
      }
    }
  }

  // Pack each vector, then decode and join its frames.
  std::size_t block_index = 0;
  for (std::size_t vi = 0; vi < std::size(testdata::kExpectedCodecVectors); ++vi) {
    const auto& expected = testdata::kExpectedCodecVectors[vi];
    const auto mode = mode_from_name(expected.mode);
    report.check(mode.has_value(), std::string("mode ") + expected.mode);
    if (!mode) continue;
    const Profile& profile_ref = profile(*mode);
    const int k = profile_ref.payload_bytes;

    std::vector<std::vector<std::uint8_t>> frames;
    try {
      frames = codec.pack(expected.text, k);
    } catch (const std::exception& error) {
      report.check(false, std::string("pack \"") + expected.text +
                              "\": " + error.what());
      continue;
    }

    std::size_t vector_blocks = 0;
    while (block_index + vector_blocks < std::size(testdata::kExpectedCodecBlocks) &&
           testdata::kExpectedCodecBlocks[block_index + vector_blocks].vector ==
               static_cast<int>(vi)) {
      ++vector_blocks;
    }

    report.check(frames.size() == vector_blocks,
                 std::string(expected.mode) + " \"" + expected.text +
                     "\" frame count " + std::to_string(frames.size()) +
                     " != " + std::to_string(vector_blocks));

    std::vector<std::vector<std::uint8_t>> decoded_frames;
    for (std::size_t fi = 0; fi < frames.size(); ++fi) {
      const auto payload_hex = to_hex(frames[fi]);
      if (fi < vector_blocks) {
        const auto& block = testdata::kExpectedCodecBlocks[block_index + fi];
        report.check(payload_hex == block.payload_hex,
                     std::string(expected.mode) + " seq " +
                         std::to_string(block.seq) + " payload " + payload_hex +
                         " != " + block.payload_hex);
        const auto crc = block_crc(profile_ref,
                                   static_cast<std::uint16_t>(block.seq),
                                   frames[fi]);
        char crc_hex[9];
        std::snprintf(crc_hex, sizeof(crc_hex), "%08x", crc);
        report.check(crc_hex == std::string_view(block.crc_hex),
                     std::string(expected.mode) + " seq " +
                         std::to_string(block.seq) + " crc");

        const auto decoded = codec.unpack(frames[fi]);
        report.check(decoded.has_value(), std::string(expected.mode) + " seq " +
                                             std::to_string(block.seq) +
                                             " unpack");
        if (decoded) {
          report.check(to_hex(decoded->bytes) == block.decoded_hex,
                       std::string(expected.mode) + " seq " +
                           std::to_string(block.seq) + " decoded " +
                           to_hex(decoded->bytes) + " != " + block.decoded_hex);
          report.check(decoded->more == block.more,
                       std::string(expected.mode) + " seq " +
                           std::to_string(block.seq) + " more flag");
          decoded_frames.push_back(decoded->bytes);
        }
      }
    }

    // Decode the shipped golden payloads directly as well.
    for (std::size_t fi = 0; fi < vector_blocks && fi < frames.size(); ++fi) {
      const auto& block = testdata::kExpectedCodecBlocks[block_index + fi];
      const auto payload = from_hex(block.payload_hex);
      const auto decoded = codec.unpack(payload);
      report.check(decoded.has_value(),
                   std::string(expected.mode) + " golden seq " +
                       std::to_string(block.seq) + " unpack");
      if (decoded) {
        report.check(to_hex(decoded->bytes) == block.decoded_hex,
                     std::string(expected.mode) + " golden seq " +
                         std::to_string(block.seq) + " decoded");
      }
    }

    const auto joined = codec.join(frames);
    report.check(joined.has_value(), std::string(expected.mode) + " \"" +
                                         expected.text + "\" join");
    if (joined) {
      report.check(*joined == expected.text,
                   std::string(expected.mode) + " \"" + expected.text +
                       "\" text mismatch: \"" + *joined + "\"");
    }

    block_index += vector_blocks;
  }

  if (report.failures == 0) {
    std::printf(
        "js16_120 codec OK: %zu cdf snapshots, %zu blocks, %d checks failed\n",
        std::size(testdata::kExpectedCdf),
        std::size(testdata::kExpectedCodecBlocks), report.failures);
    return 0;
  }
  std::printf("js16_120 codec: %d failures\n", report.failures);
  return 1;
}
