#include "js8core/js16_120/fec.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <stdexcept>
#include <utility>

#include "js8core/js16_120/wire.hpp"

namespace js8core::js16_120 {
namespace {

constexpr std::uint64_t kGolden = 0x9e3779b97f4a7c15ULL;
constexpr int kDataSlots = kDataSymbols;

std::uint64_t hash64(std::uint64_t x) {
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

std::uint64_t root(int i) {
  return hash64(kGolden * static_cast<std::uint64_t>(i + 1));
}

// A permuted subset of tones per node. Siblings are always distinct.
int tone(std::uint64_t r, int a, int tones) {
  return static_cast<int>(
      (r & 63ULL) +
      static_cast<std::uint64_t>(a) * (1ULL + ((r >> 12) & 62ULL))) &
         (tones - 1);
}

std::uint32_t load_be(const std::uint8_t* p) {
  return (static_cast<std::uint32_t>(p[0]) << 24) |
         (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) |
         static_cast<std::uint32_t>(p[3]);
}

bool crc_matches(const Profile& profile, std::uint16_t seq,
                 const std::uint8_t* raw, int bytes) {
  const std::uint32_t expected =
      block_crc(profile, seq, std::span<const std::uint8_t>(raw, bytes));
  return load_be(raw + bytes) == expected;
}

struct Path {
  std::uint64_t h = 0;
  double score = 0.0;
  std::array<std::uint8_t, 20> raw{};

  void extend(int pos, int n, int a, int i) {
    h = hash64(h + root(i) + static_cast<std::uint64_t>(a));
    if (n == 0) return;
    const int byte = pos >> 3;
    const int shift = pos & 7;
    const std::uint32_t value =
        static_cast<std::uint32_t>(a) << (16 - shift - n);
    raw[static_cast<std::size_t>(byte)] |= static_cast<std::uint8_t>(value >> 8);
    raw[static_cast<std::size_t>(byte) + 1] |= static_cast<std::uint8_t>(value);
  }
};

struct Candidate {
  double score = 0.0;
  int path = 0;
  int a = 0;
};

}  // namespace

class BeamDecoder::Impl {
 public:
  Impl(const Profile& profile, std::uint16_t seq, int list_size)
      : profile_(profile),
        seq_(seq),
        tones_(profile.tones),
        bytes_(profile.payload_bytes),
        list_(list_size) {
    paths_.reserve(static_cast<std::size_t>(list_));
    next_.reserve(static_cast<std::size_t>(list_));
    pool_.reserve(static_cast<std::size_t>(list_) * 4);
    paths_.emplace_back();
  }

  bool step(std::span<const double> likelihoods) {
    if (i_ >= kDataSlots ||
        likelihoods.size() != static_cast<std::size_t>(tones_)) {
      return false;
    }
    for (double value : likelihoods) {
      if (!std::isfinite(value)) return false;
    }
    const int bits = 8 * (bytes_ + 4);
    const int n = ((i_ + 1) * bits) / kDataSlots - (i_ * bits) / kDataSlots;
    if (n < 0 || n > 3 || pos_ + n > 8 * (bytes_ + 4)) return false;

    pool_.clear();
    for (std::size_t j = 0; j < paths_.size(); ++j) {
      const std::uint64_t r = hash64(paths_[j].h ^ root(i_));
      for (int a = 0; a < (1 << n); ++a) {
        pool_.push_back(Candidate{
            paths_[j].score + likelihoods[static_cast<std::size_t>(
                                   tone(r, a, tones_))],
            static_cast<int>(j), a});
      }
    }
    if (static_cast<int>(pool_.size()) > list_) {
      std::nth_element(
          pool_.begin(), pool_.begin() + list_, pool_.end(),
          [](const Candidate& a, const Candidate& b) {
            if (a.score != b.score) return a.score > b.score;
            if (a.path != b.path) return a.path < b.path;
            return a.a < b.a;
          });
      pool_.resize(static_cast<std::size_t>(list_));
    }
    next_.resize(pool_.size());
    for (std::size_t j = 0; j < pool_.size(); ++j) {
      const Candidate& c = pool_[j];
      next_[j] = paths_[static_cast<std::size_t>(c.path)];
      next_[j].score = c.score;
      next_[j].extend(pos_, n, c.a, i_);
    }
    paths_.swap(next_);
    pos_ += n;
    ++i_;
    return true;
  }

  int draft(std::vector<std::uint8_t>& payload, double epsilon) const {
    if (i_ == 0) return -1;
    const Path* best = &paths_.front();
    for (const Path& p : paths_) {
      if (p.score > best->score) best = &p;
    }
    payload.assign(best->raw.begin(),
                   best->raw.begin() + static_cast<std::ptrdiff_t>(bytes_));

    double total = 0.0;
    std::array<double, 128> bad{};
    for (const Path& p : paths_) {
      const double w = std::exp(p.score - best->score);
      total += w;
      for (int j = 0; j < bytes_; ++j) {
        const unsigned diff = static_cast<unsigned>(
            p.raw[static_cast<std::size_t>(j)] ^
            best->raw[static_cast<std::size_t>(j)]);
        if (diff != 0) {
          const int bit = j * 8 + 8 - std::bit_width(diff);
          bad[static_cast<std::size_t>(bit)] += w;
          break;
        }
      }
    }
    const int cap = std::min(bytes_ * 8, pos_);
    double sum = 0.0;
    for (int j = 0; j < cap; ++j) {
      sum += bad[static_cast<std::size_t>(j)];
      if (sum > total * epsilon) return j;
    }
    return cap;
  }

  std::vector<std::vector<std::uint8_t>> strongest_payloads() const {
    std::array<const Path*, 4> best{};
    for (const Path& candidate : paths_) {
      const auto at = std::find_if(
          best.begin(), best.end(), [&candidate](const Path* path) {
            return path == nullptr || path->score < candidate.score;
          });
      if (at == best.end()) continue;
      std::move_backward(at, best.end() - 1, best.end());
      *at = &candidate;
    }
    std::vector<std::vector<std::uint8_t>> result;
    result.reserve(best.size());
    for (const Path* path : best) {
      if (!path) break;
      result.emplace_back(path->raw.begin(), path->raw.begin() + bytes_);
    }
    return result;
  }

  bool check(std::vector<std::uint8_t>& payload) const {
    if (i_ != kDataSlots) return false;
    const Path* best = nullptr;
    for (const Path& p : paths_) {
      if (best != nullptr && best->score >= p.score) continue;
      if (crc_matches(profile_, seq_, p.raw.data(), bytes_)) best = &p;
    }
    if (best == nullptr) return false;
    payload.assign(best->raw.begin(),
                   best->raw.begin() + static_cast<std::ptrdiff_t>(bytes_));
    return true;
  }

  int slots() const { return i_; }

 private:
  const Profile profile_;
  std::uint16_t seq_;
  int tones_;
  int bytes_;
  int list_;
  int pos_ = 0;
  int i_ = 0;
  std::vector<Path> paths_;
  std::vector<Path> next_;
  std::vector<Candidate> pool_;
};

BeamDecoder::BeamDecoder(const Profile& profile, std::uint16_t seq,
                         int list_size)
    : impl_(nullptr) {
  if (!((profile.tones == 16 && profile.payload_bytes == 12) ||
        (profile.tones == 32 && profile.payload_bytes == 14))) {
    throw std::invalid_argument("JS16 120 decoder needs a 16 or 32 tone profile");
  }
  if (list_size < 1 || list_size > 65536) {
    throw std::invalid_argument("JS16 120 list size must be in [1, 65536]");
  }
  impl_ = std::make_unique<Impl>(profile, seq, list_size);
}

BeamDecoder::~BeamDecoder() = default;
BeamDecoder::BeamDecoder(BeamDecoder&&) noexcept = default;
BeamDecoder& BeamDecoder::operator=(BeamDecoder&&) noexcept = default;

bool BeamDecoder::step(std::span<const double> likelihoods) {
  return impl_ && impl_->step(likelihoods);
}

int BeamDecoder::draft(std::vector<std::uint8_t>& payload, double epsilon) const {
  if (!impl_ || !std::isfinite(epsilon) || epsilon < 0.0 || epsilon >= 1.0) {
    return -1;
  }
  return impl_->draft(payload, epsilon);
}

bool BeamDecoder::check(std::vector<std::uint8_t>& payload) const {
  return impl_ && impl_->check(payload);
}

std::vector<std::vector<std::uint8_t>> BeamDecoder::strongest_payloads() const {
  if (!impl_) return {};
  return impl_->strongest_payloads();
}

int BeamDecoder::slots() const { return impl_ ? impl_->slots() : 0; }

namespace {

// A bounded list for JS32 120 replays. Input is 104 x 32 log likelihoods with the
// pilot positions removed. Selection is binned; path scores stay full
// precision. The CRC suffix is scored against the observed tones.
class Js32_120List {
 public:
  static constexpr int kBins = 2048;
  static constexpr int kSlots = kDataSymbols;
  static constexpr int kTones = kJs32_120.tones;
  static constexpr int kBytes = kJs32_120.payload_bytes;
  static constexpr int kPayloadBits = 8 * kBytes;
  static constexpr int kBlockBits = kJs32_120.block_bits();
  static constexpr int kPayloadSlots = kJs32_120.payload_symbols();
  static_assert(kPayloadSlots * kBlockBits / kSlots == kPayloadBits);

  explicit Js32_120List(int width, const Profile& profile, std::uint16_t seq)
      : width_(width),
        profile_(profile),
        seq_(seq),
        current_(static_cast<std::size_t>(width)),
        next_(static_cast<std::size_t>(width)),
        score_(static_cast<std::size_t>(width) * 4) {}

  bool decode(std::span<const double> likelihoods,
              std::vector<std::uint8_t>& payload) {
    // Each payload has only one valid continuation through the CRC slots.
    std::array<double, kSlots> maxima{};
    double evidence_offset = kSlots * std::log(kTones);
    double suffix_offset = (kSlots - kPayloadSlots) * std::log(kTones);
    for (int i = 0; i < kSlots; ++i) {
      const double* row = likelihoods.data() + i * kTones;
      maxima[i] = *std::max_element(row, row + kTones);
      double sum = 0.0;
      for (int tone = 0; tone < kTones; ++tone) {
        sum += std::exp(row[tone] - maxima[i]);
      }
      const double correction = std::log(sum);
      evidence_offset -= correction;
      if (i >= kPayloadSlots) suffix_offset -= correction;
    }
    const double suffix_limit = 10 * std::numbers::ln2 - suffix_offset;
    if (suffix_limit > 0.0) return false;

    int count = 1;
    int pos = 0;
    current_[0] = Js32_120Node{};
    double peak = 0.0;
    double normalization = 0.0;
    for (int i = 0; i < kPayloadSlots; ++i) {
      const int n = profile_.width(i);
      const int branches = 1 << n;
      const std::uint64_t key = root(i);
      const double* row = likelihoods.data() + i * kTones;
      const double top = maxima[i];
      std::fill(std::begin(freq_), std::end(freq_), 0);
      double hi = -1.0e100;
      for (int j = 0; j < count; ++j) {
        const std::uint64_t r = hash64(current_[j].h ^ key);
        const double base = current_[j].metric - peak;
        for (int a = 0; a < branches; ++a) {
          const double s = base + (row[tone(r, a, kTones)] - top);
          score_[static_cast<std::size_t>(j * branches + a)] = s;
          ++freq_[static_cast<std::size_t>(bin(s))];
          hi = std::max(hi, s);
        }
      }
      // Reject branches trailing by more than 40 nats. Quantized ties are
      // resolved in a fixed order.
      int cut = 0;
      int left = width_;
      const int last = std::min(kBins - 1, bin(hi) + 1280);
      while (cut < last && left > freq_[static_cast<std::size_t>(cut)]) {
        left -= freq_[static_cast<std::size_t>(cut++)];
      }
      int t = 0;
      const int byte = pos / 8;
      const int shift = 16 - n - (pos & 7);
      for (int j = 0; j < count; ++j) {
        for (int a = 0; a < branches; ++a) {
          const double s =
              score_[static_cast<std::size_t>(j * branches + a)];
          const int b = bin(s);
          if (b > cut || (b == cut && left-- <= 0)) continue;
          Js32_120Node q = current_[static_cast<std::size_t>(j)];
          q.h = hash64(q.h + key + static_cast<std::uint64_t>(a));
          q.metric = s;
          const unsigned data = static_cast<unsigned>(a) << shift;
          q.raw[static_cast<std::size_t>(byte)] |=
              static_cast<std::uint8_t>(data >> 8);
          if (shift < 8) {
            q.raw[static_cast<std::size_t>(byte) + 1] |=
                static_cast<std::uint8_t>(data);
          }
          next_[static_cast<std::size_t>(t++)] = q;
        }
      }
      current_.swap(next_);
      pos += n;
      count = t;
      normalization += peak;
      peak = hi;
    }

    int best_j = -1;
    // A constructed CRC cannot reject noise by itself. Charge the full
    // payload search space, with an additional margin if the CRC does not
    // stand out against the other suffixes for this payload.
    const double threshold =
        (kPayloadBits + 10) * std::numbers::ln2 - evidence_offset - normalization;
    const double strong_threshold = threshold + 10 * std::numbers::ln2;
    double best_metric = threshold;
    for (int j = 0; j < count; ++j) {
      const Js32_120Node& q = current_[static_cast<std::size_t>(j)];
      if (q.metric <= best_metric) continue;
      const std::uint32_t crc =
          block_crc(profile_, seq_,
                    std::span<const std::uint8_t>(q.raw.data(), kBytes));
      std::uint64_t h = q.h;
      double suffix = 0.0;
      for (int i = kPayloadSlots;
           i < kSlots && suffix >= suffix_limit && q.metric + suffix > best_metric;
           ++i) {
        const int n = profile_.width(i);
        const int remaining = kBlockBits - (i + 1) * kBlockBits / kSlots;
        const unsigned a = (crc >> remaining) & ((1u << n) - 1);
        const std::uint64_t key = root(i);
        const std::uint64_t r = hash64(h ^ key);
        const double* row = likelihoods.data() + i * kTones;
        suffix += row[tone(r, static_cast<int>(a), kTones)] - maxima[i];
        h = hash64(h + key + static_cast<std::uint64_t>(a));
      }
      const double metric = q.metric + suffix;
      if (suffix >= suffix_limit && metric > best_metric &&
          (metric >= strong_threshold || crc_supported(q.h, crc, likelihoods))) {
        best_metric = metric;
        best_j = j;
      }
    }
    if (best_j < 0) return false;
    const Js32_120Node& q = current_[static_cast<std::size_t>(best_j)];
    payload.assign(q.raw.begin(), q.raw.begin() + kBytes);
    return true;
  }

 private:
  struct Js32_120Node {
    std::uint64_t h = 0;
    double metric = 0.0;
    std::array<std::uint8_t, kBytes> raw{};
  };

  bool crc_supported(std::uint64_t h, std::uint32_t crc,
                     std::span<const double> likelihoods) const {
    // Compare each CRC choice to its siblings, using the payload and the
    // preceding CRC bits as the tree state. Demand evidence equivalent to
    // 12 bits over the uniform 32-bit suffix prior.
    constexpr double kMaxCost = 20 * std::numbers::ln2;
    double cost = 0.0;
    for (int i = kPayloadSlots; i < kSlots; ++i) {
      const int n = profile_.width(i);
      const int branches = 1 << n;
      const int remaining = kBlockBits - (i + 1) * kBlockBits / kSlots;
      const unsigned a = (crc >> remaining) & (branches - 1);
      const std::uint64_t key = root(i);
      const std::uint64_t r = hash64(h ^ key);
      const double* row = likelihoods.data() + i * kTones;
      std::array<double, 4> scores{};
      for (int j = 0; j < branches; ++j) scores[j] = row[tone(r, j, kTones)];
      const double peak = *std::max_element(scores.begin(), scores.begin() + branches);
      double sum = 0.0;
      for (int j = 0; j < branches; ++j) sum += std::exp(scores[j] - peak);
      cost += peak - scores[a] + std::log(sum);
      if (cost > kMaxCost) return false;
      h = hash64(h + key + a);
    }
    return true;
  }

  static int bin(double s) {
    return std::min(kBins - 1, static_cast<int>(-s * 32.0));
  }

  int width_;
  const Profile& profile_;
  std::uint16_t seq_;
  std::vector<Js32_120Node> current_;
  std::vector<Js32_120Node> next_;
  std::vector<double> score_;
  int freq_[kBins] = {};
};

}  // namespace

std::optional<std::vector<std::uint8_t>> js32_120_list(
    const Profile& profile, std::uint16_t seq, int width,
    std::span<const double> likelihoods) {
  if (profile.tones != 32 || profile.payload_bytes != 14) {
    throw std::invalid_argument("js16_120 list needs the JS32 120 profile");
  }
  if (width < 1 || width > 524288) {
    throw std::invalid_argument("js16_120 list width must be in [1, 524288]");
  }
  if (likelihoods.size() != 104u * 32u) {
    throw std::invalid_argument("js16_120 list needs 104 x 32 likelihoods");
  }
  for (double value : likelihoods) {
    if (!std::isfinite(value) || std::abs(value) > 1.0e4) return std::nullopt;
  }
  std::vector<std::uint8_t> payload;
  Js32_120List list(width, profile, seq);
  if (!list.decode(likelihoods, payload)) return std::nullopt;
  return payload;
}

}  // namespace js8core::js16_120
