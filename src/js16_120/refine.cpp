#include "js16_120/detail/refine.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <utility>

#include <Eigen/Dense>

namespace js8core::js16_120::detail {
namespace {

using Complex = std::complex<double>;
using Basis = Eigen::Vector4d;
constexpr double kTau = 2 * std::numbers::pi;
constexpr double kPeriod = kBlockSymbols / kJs32_120.baud();
constexpr auto kGrid = make_grid(kJs32_120);
constexpr int kTones = kJs32_120.tones;
constexpr int kSamples = kJs32_120.symbol_samples(480);

double fractional_timing(int tone) {
  return (tone - (kTones - 1) * 0.5) / kSamples;
}

struct Reference {
  Basis basis;
  std::array<Complex, 3> bins;
};

struct Timeline {
  std::vector<const Capture*> group;
  std::vector<Reference> refs;

  Timeline(const Capture& target, const std::deque<Capture>& previous,
           const Capture* following) {
    // History before an unverified gap is not a phase reference.
    int first = target.seq;
    for (auto it = previous.rbegin(); it != previous.rend() && it->seq == first - 1; ++it) {
      --first;
    }
    for (const auto& part : previous) {
      if (part.seq >= first) group.push_back(&part);
    }
    group.push_back(&target);
    if (following && following->seq == target.seq + 1) group.push_back(following);
    for (const auto* part : group) {
      const int from = part == group.front() ? 0 : kPreambleSymbols;
      for (int i = from; i < kPreambleSymbols + kBlockSymbols; ++i) {
        const int slot = i - kPreambleSymbols;
        const int tone = (part == &target && slot >= 0) ? kGrid[slot] : part->known[i];
        if (tone < 0) continue;
        const double x = part->seq - target.seq + (slot + 0.5) / kBlockSymbols;
        Reference ref{{1, x, x * x, fractional_timing(tone)}, {}};
        for (int tap = 0; tap < 3; ++tap) {
          ref.bins[tap] = part->observations[(i * 3 + tap) * kTones + tone];
        }
        refs.push_back(ref);
      }
    }
  }
};

struct Proposal {
  int tap;
  Basis fit;
  double score;
  std::vector<double> rows;
};

std::array<Complex, 3> correlate(const Timeline& timeline, const Basis& fit) {
  std::array<Complex, 3> sum{};
  for (const auto& ref : timeline.refs) {
    const auto rotation = std::polar(1.0, -kTau * ref.basis.dot(fit));
    for (int tap = 0; tap < 3; ++tap) sum[tap] += ref.bins[tap] * rotation;
  }
  return sum;
}

template <typename UseRow>
void target_rows(const Capture& target, const Proposal& proposal, UseRow use) {
  for (int slot = 0; slot < kBlockSymbols; ++slot) {
    if (kGrid[slot] >= 0) continue;
    const double x = (slot + 0.5) / kBlockSymbols;
    Basis basis{1, x, x * x, 0};
    const double phase = basis.dot(proposal.fit);
    std::array<Complex, kTones> bins;
    for (int tone = 0; tone < kTones; ++tone) {
      const int i = ((kPreambleSymbols + slot) * 3 + proposal.tap) * kTones + tone;
      bins[tone] = target.observations[i] * std::polar(
          1.0, -kTau * (phase + proposal.fit[3] * fractional_timing(tone)));
    }
    use(basis, bins);
  }
}

void evaluate(const Capture& target, const Timeline& timeline, Proposal& p) {
  const double scale = 2 * target.amplitude;
  p.score = scale * correlate(timeline, p.fit)[p.tap].real();
  p.rows.reserve(kDataSymbols * kTones);
  target_rows(target, p, [&](const Basis&, const auto& bins) {
    double weight = 0.0;
    for (const auto& value : bins) {
      const double logit = scale * value.real();
      p.rows.push_back(logit);
      weight += std::exp(logit);
    }
    p.score += std::log(weight / kTones);
  });
}

}  // namespace

Capture::Capture(int seq, const Track& track)
    : seq(seq), observations(track.observations()), known(track.known()),
      amplitude(track.amplitude()) {
  std::copy_n(track.output().begin() + 6, phase.size(), phase.begin());
}

void Capture::verify(std::span<const std::uint8_t> tones) {
  std::size_t i = 0;
  for (int slot = 0; slot < kBlockSymbols; ++slot) {
    if (kGrid[slot] < 0) known[kPreambleSymbols + slot] = tones[i++];
  }
}

std::vector<std::vector<double>> anchored(const Capture& target,
    const std::deque<Capture>& previous, const Capture* following) {
  const Timeline timeline(target, previous, following);
  if (timeline.group.size() < 2) return {};
  std::array<std::vector<Proposal>, 3> seeds;
  for (const auto* part : timeline.group) {
    const double t0 = part->seq - target.seq - 12.0 / kBlockSymbols;
    for (int dd = -6; dd <= 6; ++dd) {
      const double q = 0.5 * part->phase[3] * kPeriod * kPeriod + dd * 0.10;
      for (int df = -4; df <= 4; ++df) {
        const Basis fit{0, part->phase[2] * kPeriod - 2 * q * t0 + df * 0.095, q, 0};
        const auto sum = correlate(timeline, fit);
        for (int tap = 0; tap < 3; ++tap) {
          Proposal p{tap, fit, std::abs(sum[tap]), {}};
          p.fit[0] = std::arg(sum[tap]) / kTau;
          seeds[tap].push_back(std::move(p));
        }
      }
    }
  }

  Eigen::Matrix4d ref_normal = Eigen::Matrix4d::Zero();
  for (const auto& ref : timeline.refs) ref_normal += ref.basis * ref.basis.transpose();
  const auto stronger = [](const Proposal& a, const Proposal& b) { return a.score > b.score; };
  std::vector<Proposal> estimates;
  for (auto& choices : seeds) {
    std::partial_sort(choices.begin(), choices.begin() + 3, choices.end(), stronger);
    for (int i = 0; i < 3; ++i) {
      auto& p = choices[i];
      for (int step = 0; step < 14; ++step) {
        Basis rhs = Basis::Zero();
        double alignment = 0.0;
        for (const auto& ref : timeline.refs) {
          const auto v = ref.bins[p.tap] * std::polar(1.0, -kTau * ref.basis.dot(p.fit));
          rhs += v.imag() * ref.basis;
          alignment += v.real();
        }
        Eigen::Matrix4d normal = ref_normal * std::max(0.7, alignment / timeline.refs.size());
        if (step >= 5) {
          target_rows(target, p, [&](const Basis& basis, const auto& bins) {
            double total = 0.0;
            Complex sum{};
            double timing = 0.0;
            double timing_norm = 0.0;
            for (int tone = 0; tone < kTones; ++tone) {
              const auto v = bins[tone];
              const double w = std::exp(2 * target.amplitude * v.real());
              const double k = fractional_timing(tone);
              total += w;
              sum += w * v;
              timing += w * v.imag() * k;
              timing_norm += k * k;
            }
            rhs += basis * (sum.imag() / total);
            rhs[3] += timing / total;
            normal += (basis * basis.transpose()) * std::max(0.4, sum.real() / total);
            normal(3, 3) += target.amplitude * timing_norm / kTones;
          });
        }
        const Basis delta = normal.ldlt().solve(rhs) / kTau;
        if (!delta.allFinite()) break;
        p.fit += delta;
        p.fit[3] = std::clamp(p.fit[3], -1.05, 1.05);
      }
      evaluate(target, timeline, p);
      estimates.push_back(std::move(p));
    }
  }
  std::sort(estimates.begin(), estimates.end(), stronger);
  std::vector<std::vector<double>> result;
  for (auto& p : estimates) {
    if (!result.empty()) {
      double distance = 0.0;
      for (std::size_t i = 0; i < p.rows.size(); ++i) {
        const double delta = p.rows[i] - result.front()[i];
        distance += delta * delta;
      }
      if (distance / p.rows.size() <= 0.06) continue;
    }
    result.push_back(std::move(p.rows));
    if (result.size() == 2) break;
  }
  return result;
}

std::vector<double> constant_fit(const Capture& target, const std::deque<Capture>& previous) {
  const Timeline timeline(target, previous, nullptr);
  if (timeline.group.size() < 2) return {};
  std::array<Proposal, 3> best{{{0, {}, -1, {}}, {1, {}, -1, {}}, {2, {}, -1, {}}}};
  for (int j = -60; j <= 60; ++j) {
    const Basis fit{0, 0.035 * j, 0, 0};
    const auto sum = correlate(timeline, fit);
    for (auto& p : best) {
      if (std::abs(sum[p.tap]) <= p.score) continue;
      p.score = std::abs(sum[p.tap]);
      p.fit = fit;
      p.fit[0] = std::arg(sum[p.tap]) / kTau;
    }
  }
  Eigen::Matrix3d normal = Eigen::Matrix3d::Zero();
  for (const auto& ref : timeline.refs) {
    const Eigen::Vector3d basis(ref.basis[0], ref.basis[1], ref.basis[3]);
    normal += basis * basis.transpose();
  }
  const auto factor = normal.ldlt();
  std::vector<double> result;
  double best_score = -std::numeric_limits<double>::infinity();
  for (auto& p : best) {
    double alignment = 0.0;
    for (int step = 0; step < 5; ++step) {
      alignment = 0;
      Eigen::Vector3d rhs = Eigen::Vector3d::Zero();
      for (const auto& ref : timeline.refs) {
        const auto v = ref.bins[p.tap] * std::polar(1.0, -kTau * ref.basis.dot(p.fit));
        alignment += v.real();
        rhs += Eigen::Vector3d(ref.basis[0], ref.basis[1], ref.basis[3]) * v.imag();
      }
      alignment /= timeline.refs.size();
      const Eigen::Vector3d delta = factor.solve(rhs) / (kTau * std::max(alignment, 0.6));
      if (!delta.allFinite()) break;
      p.fit += Basis(delta[0], delta[1], 0, delta[2]);
      p.fit[3] = std::clamp(p.fit[3], -1.0, 1.0);
    }
    if (alignment < 0.7 * target.amplitude) continue;
    evaluate(target, timeline, p);
    if (p.score > best_score) {
      best_score = p.score;
      result = std::move(p.rows);
    }
  }
  return result;
}

std::vector<double> shifted_endpoint(const Capture& target, double shift) {
  const auto [tap, phi, f, drift] = target.phase;
  const double bias = 12.0 / kJs32_120.baud();
  const double tmax = (kBlockSymbols + 11.5) / kJs32_120.baud();
  const double quadratic = 0.5 * drift + shift / (tmax * tmax);
  Proposal p{static_cast<int>(tap),
             Basis(phi + f * bias + quadratic * bias * bias,
                   (f + 2 * quadratic * bias) * kPeriod,
                   quadratic * kPeriod * kPeriod, 0), 0, {}};
  target_rows(target, p, [&](const Basis&, const auto& bins) {
    for (const auto& value : bins) p.rows.push_back(2 * target.amplitude * value.real());
  });
  return p.rows;
}

}  // namespace js8core::js16_120::detail
