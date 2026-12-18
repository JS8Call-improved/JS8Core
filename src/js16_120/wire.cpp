#include "js8core/js16_120/wire.hpp"

#include <array>
#include <cstring>

namespace js8core::js16_120 {
namespace {

constexpr std::uint64_t kMask = ~std::uint64_t{0};

std::uint64_t splitmix(std::uint64_t x) {
  x &= kMask;
  x = ((x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL) & kMask;
  x = ((x ^ (x >> 27)) * 0x94d049bb133111ebULL) & kMask;
  return x ^ (x >> 31);
}

// Left-to-right (MSB-first) bit reader over a byte span.
class BitReader {
 public:
  explicit BitReader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}

  std::uint32_t take(int width) {
    std::uint32_t value = 0;
    for (int i = 0; i < width; ++i) {
      value = (value << 1) | bit(position_++);
    }
    return value;
  }

 private:
  std::uint32_t bit(std::size_t index) const {
    // Byte 0 is the most significant byte; within a byte bit 7 is first.
    const std::uint8_t value = bytes_[index / 8];
    return (value >> (7 - (index % 8))) & 1u;
  }

  std::span<const std::uint8_t> bytes_;
  std::size_t position_ = 0;
};

constexpr std::uint32_t kCrcTable(std::size_t i) {
  std::uint32_t crc = static_cast<std::uint32_t>(i);
  for (int bit = 0; bit < 8; ++bit) {
    crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
  }
  return crc;
}

struct CrcTable {
  std::array<std::uint32_t, 256> entries{};
  constexpr CrcTable() {
    for (std::size_t i = 0; i < entries.size(); ++i) entries[i] = kCrcTable(i);
  }
};

constexpr CrcTable kCrc;

}  // namespace

std::uint32_t crc32(std::span<const std::uint8_t> data) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (std::uint8_t byte : data) {
    crc = kCrc.entries[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ 0xFFFFFFFFu;
}

std::uint32_t block_crc(Profile const& profile, std::uint16_t seq,
                        std::span<const std::uint8_t> payload) {
  const std::array<std::uint8_t, 7> header = {
      'B', 'F', 'S', kWireRevision,
      static_cast<std::uint8_t>(profile.tones),
      static_cast<std::uint8_t>(seq >> 8),
      static_cast<std::uint8_t>(seq & 0xFFu),
  };
  std::uint32_t crc = 0xFFFFFFFFu;
  auto update = [&crc](std::uint8_t byte) {
    crc = kCrc.entries[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
  };
  for (std::uint8_t byte : header) update(byte);
  for (std::uint8_t byte : payload) update(byte);
  return crc ^ 0xFFFFFFFFu;
}

std::vector<std::uint8_t> block_tones(Profile const& profile, std::uint16_t seq,
                                      std::span<const std::uint8_t> payload) {
  const int k = profile.payload_bytes;
  if (static_cast<int>(payload.size()) != k) return {};

  // Payload followed by the big-endian CRC-32.
  std::vector<std::uint8_t> coded;
  coded.reserve(static_cast<std::size_t>(k) + 4);
  coded.insert(coded.end(), payload.begin(), payload.end());
  const std::uint32_t crc = block_crc(profile, seq, payload);
  coded.push_back(static_cast<std::uint8_t>((crc >> 24) & 0xFFu));
  coded.push_back(static_cast<std::uint8_t>((crc >> 16) & 0xFFu));
  coded.push_back(static_cast<std::uint8_t>((crc >> 8) & 0xFFu));
  coded.push_back(static_cast<std::uint8_t>(crc & 0xFFu));

  const auto grid = make_grid(profile);
  const std::uint64_t m = static_cast<std::uint64_t>(profile.tones);
  constexpr std::uint64_t kGolden = 0x9e3779b97f4a7c15ULL;

  std::vector<std::uint8_t> tones;
  tones.reserve(kBlockSymbols);

  BitReader reader(coded);
  std::uint64_t state = 0;
  int slot = 0;
  for (int i = 0; i < kDataSymbols; ++i) {
    while (grid[static_cast<std::size_t>(slot)] >= 0) {
      tones.push_back(static_cast<std::uint8_t>(grid[static_cast<std::size_t>(slot)]));
      ++slot;
    }
    const std::uint32_t a = reader.take(profile.width(i));
    const std::uint64_t root = splitmix((static_cast<std::uint64_t>(i) + 1) * kGolden);
    const std::uint64_t r = splitmix(state ^ root);
    const std::uint64_t tone =
        ((r & 63) + static_cast<std::uint64_t>(a) * (1 + ((r >> 12) & 62))) % m;
    tones.push_back(static_cast<std::uint8_t>(tone));
    state = splitmix(state + root + static_cast<std::uint64_t>(a));
    ++slot;
  }
  return tones;
}

}  // namespace js8core::js16_120
