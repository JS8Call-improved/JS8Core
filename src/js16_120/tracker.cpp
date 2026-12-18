#include "js8core/js16_120/tracker.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <numbers>
#include <stdexcept>
#include <utility>
#include <vector>

#include "pocketfft/pocketfft_hdronly.h"

namespace js8core::js16_120 {
namespace {

constexpr int kPhaseBins = 24;
constexpr double kTau = 2.0 * std::numbers::pi;
constexpr double kRate = 480.0;

using Complex = std::complex<double>;

void fft(std::vector<Complex>& data, bool forward) {
  if (data.empty()) return;
  pocketfft::shape_t shape{data.size()};
  pocketfft::stride_t stride{static_cast<std::ptrdiff_t>(sizeof(Complex))};
  pocketfft::c2c<double>(shape, stride, stride, {0}, forward, data.data(),
                         data.data(),
                         forward ? 1.0 : 1.0 / static_cast<double>(data.size()),
                         1);
}

double logsumexp(const double* values, int count) {
  double top = values[0];
  for (int i = 1; i < count; ++i) top = std::max(top, values[i]);
  double sum = 0.0;
  for (int i = 0; i < count; ++i) sum += std::exp(values[i] - top);
  return top + std::log(sum);
}

}  // namespace

struct Track::Bank {
  struct Bin {
    int timing = 0;
    double freq = 0.0;
    double drift = 0.0;
    std::array<double, kPhaseBins> logp{};
  };

  double sym = 0.0;
  double spread = 0.0;
  double drift0 = 0.0;
  std::vector<Bin> bins;
  std::array<double, kPhaseBins> cc{};
  std::array<double, kPhaseBins> ss{};
  int slots = 0;

  Bank(int tones, double df0, double width, double drift0, double spread_hz)
      : sym(static_cast<double>(tones) / 120.0),
        spread(spread_hz),
        drift0(drift0) {
    for (int j = 0; j < kPhaseBins; ++j) {
      cc[static_cast<std::size_t>(j)] =
          std::cos(kTau * j / kPhaseBins);
      ss[static_cast<std::size_t>(j)] =
          -std::sin(kTau * j / kPhaseBins);
    }
    bins.reserve(3 * 65 * 41);
    for (int timing = 0; timing < 3; ++timing) {
      for (int b = -32; b <= 32; ++b) {
        for (int d = -20; d <= 20; ++d) {
          Bin bin;
          bin.timing = timing;
          bin.freq = df0 + b * width / 32.0;
          bin.drift = d * 0.00030;
          double prior = std::log(0.65 * std::exp(-0.5 * (d / 8.0) * (d / 8.0)) +
                                  0.04 + (d == 0 ? 5.0 : 0.0));
          if (spread > 0.0) {
            const double v = (bin.drift - drift0) / spread;
            prior = std::log(std::exp(-0.5 * v * v) + 0.0001) -
                    0.5 * (b / 10.0) * (b / 10.0);
          }
          bin.logp.fill(prior);
          bins.push_back(bin);
        }
      }
    }
  }

  void update(const double* lik, double* out) {
    const double time = (slots - 11.5) * sym;
    const double next = time + sym;
    double peak = -1.0e300;
    std::size_t best = 0;
    int best_phase = 0;
    for (std::size_t i = 0; i < bins.size(); ++i) {
      Bin& b = bins[i];
      const double delta = kPhaseBins * time * (b.freq + 0.5 * time * b.drift);
      const int whole = static_cast<int>(std::floor(delta));
      const double fraction = delta - whole;
      int phase = whole % kPhaseBins;
      if (phase < 0) phase += kPhaseBins;
      const double* l = lik + 2 * kPhaseBins * b.timing + phase;
      for (int j = 0; j < kPhaseBins; ++j) {
        const double w =
            (b.logp[static_cast<std::size_t>(j)] +=
             l[j] + fraction * (l[j + 1] - l[j]));
        if (w > peak) {
          peak = w;
          best = i;
          best_phase = j;
        }
      }
    }
    ++slots;
    std::fill(out, out + 6, 0.0);
    const Bin& z = bins[best];
    out[6] = z.timing;
    out[7] = static_cast<double>(best_phase) / kPhaseBins;
    out[8] = z.freq;
    out[9] = z.drift;
    double denominator = 0.0;
    for (const Bin& b : bins) {
      double re = 0.0;
      double im = 0.0;
      double total = 0.0;
      for (int j = 0; j < kPhaseBins; ++j) {
        const double value = b.logp[static_cast<std::size_t>(j)];
        if (value < peak - 25.0) continue;
        const double w = std::exp(value - peak);
        re += w * cc[static_cast<std::size_t>(j)];
        im += w * ss[static_cast<std::size_t>(j)];
        total += w;
      }
      if (total == 0.0) continue;
      denominator += total;
      const double phi =
          -kTau * next * (b.freq + 0.5 * next * b.drift);
      const double c = std::cos(phi);
      const double s = std::sin(phi);
      out[2 * b.timing] += c * re - s * im;
      out[2 * b.timing + 1] += c * im + s * re;
    }
    for (int i = 0; i < 6; ++i) out[i] /= denominator;
    if (slots % 8 == 0 && slots >= 24) {
      bins.erase(
          std::remove_if(bins.begin(), bins.end(),
                         [peak](const Bin& b) {
                           return *std::max_element(b.logp.begin(),
                                                    b.logp.end()) <
                                  peak - 36.0;
                         }),
          bins.end());
    }
  }
};

Track::Track(const Profile& profile, const Lock& lock)
    : profile_(profile),
      amplitude_(lock.amp),
      scale_(lock.scale),
      coarse_(lock.freq) {
  freq_ = profile_.baud() * static_cast<double>(profile_.tones - 1) * 0.5 -
          coarse_;
  known_.assign(static_cast<std::size_t>(kPreambleSymbols + kBlockSymbols),
                -1);
  std::copy(profile_.preamble.begin(), profile_.preamble.end(),
            known_.begin());
  const auto grid = make_grid(profile_);
  std::copy(grid.begin(), grid.end(),
            known_.begin() + kPreambleSymbols);
  out_.fill(0.0);
  set_bank(0.0, 0.0, 0.0);
}

Track::~Track() = default;
Track::Track(Track&&) noexcept = default;
Track& Track::operator=(Track&&) noexcept = default;

void Track::set_bank(double freq, double drift, double spread) {
  const double width =
      (spread > 0.0 ? 0.18 : 0.45) / (24.0 / profile_.baud());
  bank_ = std::make_unique<Bank>(profile_.tones, freq, width, drift, spread);
  out_.fill(0.0);
}

void Track::add(std::span<const Complex> z) {
  const int tones = profile_.tones;
  const int known = known_[static_cast<std::size_t>(slots_)];
  std::array<double, 3 * 2 * kPhaseBins> table{};
  for (int tap = 0; tap < 3; ++tap) {
    std::array<double, kPhaseBins> logl{};
    if (known >= 0) {
      const Complex value = z[static_cast<std::size_t>(tap * tones + known)];
      for (int j = 0; j < kPhaseBins; ++j) {
        const Complex phasor =
            std::polar(1.0, -kTau * j / kPhaseBins);
        logl[static_cast<std::size_t>(j)] =
            2.0 * amplitude_ * (value * phasor).real();
      }
    } else {
      for (int j = 0; j < kPhaseBins; ++j) {
        const Complex phasor =
            std::polar(1.0, -kTau * j / kPhaseBins);
        std::array<double, 32> values{};
        for (int tone = 0; tone < tones; ++tone) {
          values[static_cast<std::size_t>(tone)] =
              2.0 * amplitude_ *
              (z[static_cast<std::size_t>(tap * tones + tone)] * phasor)
                  .real();
        }
        logl[static_cast<std::size_t>(j)] = logsumexp(values.data(), tones);
      }
    }
    for (int j = 0; j < kPhaseBins; ++j) {
      table[static_cast<std::size_t>(tap * 2 * kPhaseBins + j)] =
          logl[static_cast<std::size_t>(j)];
      table[static_cast<std::size_t>(tap * 2 * kPhaseBins + kPhaseBins + j)] =
          logl[static_cast<std::size_t>(j)];
    }
  }
  bank_->update(table.data(), out_.data());
  observations_.insert(observations_.end(), z.begin(), z.end());
  ++slots_;
}

std::vector<double> Track::step(std::span<const Complex> samples, int slot) {
  const int tones = profile_.tones;
  const int ns = profile_.symbol_samples(static_cast<int>(kRate));
  if (static_cast<int>(samples.size()) != 3 * ns) {
    throw std::invalid_argument("JS16 120 track needs three timing taps");
  }
  if (slots_ == kPreambleSymbols + kBlockSymbols || slot < 0) {
    throw std::logic_error("JS16 120 track needs a valid slot in the current block");
  }
  std::vector<Complex> z(static_cast<std::size_t>(3 * tones));
  std::vector<Complex> row(static_cast<std::size_t>(ns));
  for (int tap = 0; tap < 3; ++tap) {
    Complex phasor = std::polar(
        1.0, kTau * freq_ / kRate * static_cast<double>(slot) * ns);
    const Complex step_phasor = std::polar(1.0, kTau * freq_ / kRate);
    for (int j = 0; j < ns; ++j) {
      row[static_cast<std::size_t>(j)] =
          samples[static_cast<std::size_t>(tap * ns + j)] * phasor;
      phasor *= step_phasor;
    }
    fft(row, true);
    const double factor = scale_ / std::sqrt(static_cast<double>(ns));
    for (int k = 0; k < tones; ++k) {
      Complex value = row[static_cast<std::size_t>(k)] * factor;
      const double magnitude = std::abs(value);
      if (magnitude > 20.0) value *= 20.0 / magnitude;
      z[static_cast<std::size_t>(tap * tones + k)] = value;
    }
  }

  const Complex m0(out_[0], out_[1]);
  const Complex m1(out_[2], out_[3]);
  const Complex m2(out_[4], out_[5]);
  std::vector<double> ll(static_cast<std::size_t>(tones));
  for (int k = 0; k < tones; ++k) {
    const Complex sum =
        m0 * z[static_cast<std::size_t>(k)] +
        m1 * z[static_cast<std::size_t>(tones + k)] +
        m2 * z[static_cast<std::size_t>(2 * tones + k)];
    ll[static_cast<std::size_t>(k)] = 2.0 * amplitude_ * sum.real();
  }
  add(z);
  return ll;
}

std::vector<double> Track::replay() {
  coarse_fit_ = {out_[6], out_[7], out_[8], out_[9]};
  return fit(known_);
}

std::vector<double> Track::fit(std::span<const int> known) {
  const int n = slots_;
  const int tones = profile_.tones;
  const int ns = profile_.symbol_samples(static_cast<int>(kRate));
  if (n == 0) return {};
  const int ix = std::clamp(static_cast<int>(out_[6]), 0, 2);
  const double phi = out_[7];
  const double f = out_[8];
  const double d = out_[9];
  const double baud = profile_.baud();

  std::vector<double> t(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    t[static_cast<std::size_t>(i)] = (i - 11.5) / baud;
  }
  const double T = t.back();
  std::vector<std::array<double, 3>> X(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    const double normalized = T != 0.0 ? t[static_cast<std::size_t>(i)] / T : 0.0;
    X[static_cast<std::size_t>(i)] = {1.0, normalized,
                                      normalized * normalized};
  }

  std::vector<Complex> y(static_cast<std::size_t>(n) * tones);
  for (int i = 0; i < n; ++i) {
    const double ti = t[static_cast<std::size_t>(i)];
    const double phase = phi + ti * (f + 0.5 * d * ti);
    const Complex rotate = std::polar(1.0, -kTau * phase);
    for (int tone = 0; tone < tones; ++tone) {
      y[static_cast<std::size_t>(i * tones + tone)] =
          observations_[static_cast<std::size_t>((i * 3 + ix) * tones + tone)] *
          rotate;
    }
  }
  std::vector<double> k(static_cast<std::size_t>(tones));
  for (int tone = 0; tone < tones; ++tone) {
    k[static_cast<std::size_t>(tone)] =
        (tone - (tones - 1) * 0.5) / static_cast<double>(ns);
  }

  const double A2 = 2.0 * amplitude_;
  const auto evaluate = [&](const std::array<double, 4>& u, bool values,
                            std::array<double, 4>& gradient,
                            std::vector<double>* out) {
    double sum_log_b = 0.0;
    gradient.fill(0.0);
    std::vector<double> w(static_cast<std::size_t>(n) * tones);
    for (int i = 0; i < n; ++i) {
      const auto& xi = X[static_cast<std::size_t>(i)];
      const double base = xi[0] * u[0] + xi[1] * u[1] + xi[2] * u[2];
      for (int tone = 0; tone < tones; ++tone) {
        const double delta =
            base + u[3] * k[static_cast<std::size_t>(tone)];
        const Complex rotate = std::polar(1.0, -kTau * delta);
        w[static_cast<std::size_t>(i * tones + tone)] =
            A2 * (y[static_cast<std::size_t>(i * tones + tone)] * rotate)
                     .real();
      }
    }
    if (values) {
      if (out) *out = w;
      return 0.0;
    }
    std::vector<double> a = w;
    for (double& value : a) value = std::exp(value);
    for (int i = 0; i < n; ++i) {
      const int tone = known[static_cast<std::size_t>(i)];
      if (tone < 0) continue;
      for (int j = 0; j < tones; ++j) {
        a[static_cast<std::size_t>(i * tones + j)] = 0.0;
      }
      a[static_cast<std::size_t>(i * tones + tone)] =
          std::exp(w[static_cast<std::size_t>(i * tones + tone)]);
    }
    std::vector<double> v(static_cast<std::size_t>(n) * tones);
    for (int i = 0; i < n; ++i) {
      double total = 0.0;
      for (int tone = 0; tone < tones; ++tone) {
        total += a[static_cast<std::size_t>(i * tones + tone)];
      }
      sum_log_b += std::log(total);
      const auto& xi = X[static_cast<std::size_t>(i)];
      double row_sum = 0.0;
      for (int tone = 0; tone < tones; ++tone) {
        const std::size_t index =
            static_cast<std::size_t>(i * tones + tone);
        // Recover the imaginary part from the rotated observation.
        const double phase =
            xi[0] * u[0] + xi[1] * u[1] + xi[2] * u[2] +
            u[3] * k[static_cast<std::size_t>(tone)];
        const Complex rotate = std::polar(1.0, -kTau * phase);
        const double wi =
            A2 * (y[index] * rotate).imag();
        const double value = -(a[index] / total) * kTau * wi;
        v[index] = value;
        row_sum += value;
        gradient[3] += value * k[static_cast<std::size_t>(tone)];
      }
      gradient[0] += row_sum * xi[0];
      gradient[1] += row_sum * xi[1];
      gradient[2] += row_sum * xi[2];
    }
    return -sum_log_b;
  };

  std::array<double, 4> u{0.0, 0.0, 0.0, 0.0};
  const std::array<double, 4> low{-0.09, -0.29, -0.24, -1.0};
  const std::array<double, 4> high{0.09, 0.29, 0.24, 1.0};
  std::array<double, 4> gradient{};
  double value = evaluate(u, false, gradient, nullptr);
  // 4x4 inverse Hessian approximation, row-major.
  std::array<double, 16> H{};
  for (int i = 0; i < 4; ++i) H[static_cast<std::size_t>(i * 4 + i)] = 1.0;

  for (int iteration = 0; iteration < 20; ++iteration) {
    std::array<double, 4> direction{};
    for (int i = 0; i < 4; ++i) {
      double sum = 0.0;
      for (int j = 0; j < 4; ++j) {
        sum += H[static_cast<std::size_t>(i * 4 + j)] * gradient[static_cast<std::size_t>(j)];
      }
      direction[static_cast<std::size_t>(i)] = -sum;
    }
    for (int i = 0; i < 4; ++i) {
      if ((u[static_cast<std::size_t>(i)] <= low[static_cast<std::size_t>(i)] &&
           direction[static_cast<std::size_t>(i)] < 0.0) ||
          (u[static_cast<std::size_t>(i)] >= high[static_cast<std::size_t>(i)] &&
           direction[static_cast<std::size_t>(i)] > 0.0)) {
        direction[static_cast<std::size_t>(i)] = 0.0;
      }
    }
    double slope = 0.0;
    for (int i = 0; i < 4; ++i) {
      slope += gradient[static_cast<std::size_t>(i)] *
               direction[static_cast<std::size_t>(i)];
    }
    if (slope >= 0.0) {
      // Fall back to a projected gradient step.
      for (int i = 0; i < 4; ++i) {
        direction[static_cast<std::size_t>(i)] = -gradient[static_cast<std::size_t>(i)];
      }
      slope = 0.0;
      for (int i = 0; i < 4; ++i) {
        slope -= gradient[static_cast<std::size_t>(i)] *
                 gradient[static_cast<std::size_t>(i)];
      }
      H.fill(0.0);
      for (int i = 0; i < 4; ++i) H[static_cast<std::size_t>(i * 4 + i)] = 1.0;
    }
    double alpha = 1.0;
    bool accepted = false;
    std::array<double, 4> next{};
    std::array<double, 4> next_gradient{};
    double next_value = 0.0;
    for (int attempt = 0; attempt < 24; ++attempt) {
      for (int i = 0; i < 4; ++i) {
        next[static_cast<std::size_t>(i)] =
            std::clamp(u[static_cast<std::size_t>(i)] +
                           alpha * direction[static_cast<std::size_t>(i)],
                       low[static_cast<std::size_t>(i)],
                       high[static_cast<std::size_t>(i)]);
      }
      next_value = evaluate(next, false, next_gradient, nullptr);
      double armijo = 0.0;
      for (int i = 0; i < 4; ++i) {
        armijo += gradient[static_cast<std::size_t>(i)] *
                  (next[static_cast<std::size_t>(i)] -
                   u[static_cast<std::size_t>(i)]);
      }
      if (next_value <= value + 1e-4 * armijo) {
        accepted = true;
        break;
      }
      alpha *= 0.5;
    }
    if (!accepted) break;
    std::array<double, 4> s{};
    std::array<double, 4> gdiff{};
    double sy = 0.0;
    for (int i = 0; i < 4; ++i) {
      s[static_cast<std::size_t>(i)] =
          next[static_cast<std::size_t>(i)] - u[static_cast<std::size_t>(i)];
      gdiff[static_cast<std::size_t>(i)] =
          next_gradient[static_cast<std::size_t>(i)] -
          gradient[static_cast<std::size_t>(i)];
      sy += s[static_cast<std::size_t>(i)] * gdiff[static_cast<std::size_t>(i)];
    }
    u = next;
    value = next_value;
    gradient = next_gradient;
    if (sy > 1e-12) {
      std::array<double, 16> left{};
      std::array<double, 16> right{};
      for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
          left[static_cast<std::size_t>(i * 4 + j)] =
              (i == j ? 1.0 : 0.0) -
              s[static_cast<std::size_t>(i)] *
                  gdiff[static_cast<std::size_t>(j)] / sy;
          right[static_cast<std::size_t>(i * 4 + j)] =
              (i == j ? 1.0 : 0.0) -
              gdiff[static_cast<std::size_t>(i)] *
                  s[static_cast<std::size_t>(j)] / sy;
        }
      }
      std::array<double, 16> temp{};
      std::array<double, 16> updated{};
      for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
          double sum = 0.0;
          for (int m = 0; m < 4; ++m) {
            sum += left[static_cast<std::size_t>(i * 4 + m)] *
                   H[static_cast<std::size_t>(m * 4 + j)];
          }
          temp[static_cast<std::size_t>(i * 4 + j)] = sum;
        }
      }
      for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
          double sum = 0.0;
          for (int m = 0; m < 4; ++m) {
            sum += temp[static_cast<std::size_t>(i * 4 + m)] *
                   right[static_cast<std::size_t>(m * 4 + j)];
          }
          updated[static_cast<std::size_t>(i * 4 + j)] = sum;
        }
      }
      for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
          updated[static_cast<std::size_t>(i * 4 + j)] +=
              s[static_cast<std::size_t>(i)] *
              s[static_cast<std::size_t>(j)] / sy;
        }
      }
      H = updated;
    }
    double projected = 0.0;
    for (int i = 0; i < 4; ++i) {
      projected = std::max(projected, std::abs(gradient[static_cast<std::size_t>(i)]));
    }
    if (projected < 1e-9) break;
  }
  const double safe_T = T != 0.0 ? T : 1.0;
  out_[7] = phi + u[0];
  out_[8] = f + u[1] / safe_T;
  out_[9] = d + 2.0 * u[2] / (safe_T * safe_T);

  std::vector<double> values;
  evaluate(u, true, gradient, &values);
  const auto grid = make_grid(profile_);
  std::vector<double> result;
  result.reserve(static_cast<std::size_t>(kDataSymbols) * tones);
  for (int row = kPreambleSymbols; row < n; ++row) {
    const int slot = row - kPreambleSymbols;
    if (slot < 0 || slot >= kBlockSymbols || grid[static_cast<std::size_t>(slot)] >= 0) {
      continue;
    }
    for (int tone = 0; tone < tones; ++tone) {
      result.push_back(
          values[static_cast<std::size_t>(row * tones + tone)]);
    }
  }
  return result;
}

std::vector<double> Track::alternative() {
  const int n = slots_;
  const int tones = profile_.tones;
  if (n == 0) return {};
  const int ix = std::clamp(static_cast<int>(coarse_fit_[0]), 0, 2);
  double phi = coarse_fit_[1];
  double f = coarse_fit_[2];
  double d = coarse_fit_[3];
  const double baud = profile_.baud();
  if (bank_ && bank_->spread > 0.0) {
    d = 0.7 * bank_->drift0 + 0.3 * d;
  } else if (std::abs(d) <= 0.00135) {
    d = 0.0;
  }

  std::vector<double> t(static_cast<std::size_t>(n));
  double mean = 0.0;
  for (int i = 0; i < n; ++i) {
    t[static_cast<std::size_t>(i)] = (i - 11.5) / baud;
    mean += t[static_cast<std::size_t>(i)];
  }
  mean /= n;
  double variance = 0.0;
  for (double value : t) variance += (value - mean) * (value - mean);
  variance /= n;

  const double dd = d - coarse_fit_[3];
  f -= dd * mean;
  phi += 0.5 * dd * (mean * mean - variance);

  const double T = t.back();
  std::vector<std::array<double, 2>> X(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    X[static_cast<std::size_t>(i)] = {
        1.0, T != 0.0 ? t[static_cast<std::size_t>(i)] / T : 0.0};
  }
  std::vector<double> phase(static_cast<std::size_t>(n));
  for (int i = 0; i < n; ++i) {
    const double ti = t[static_cast<std::size_t>(i)];
    phase[static_cast<std::size_t>(i)] = phi + ti * (f + 0.5 * d * ti);
  }

  for (int iteration = 0; iteration < 10; ++iteration) {
    std::vector<Complex> u(static_cast<std::size_t>(n));
    std::array<double, 4> H{};
    std::array<double, 2> rhs{};
    for (int i = 0; i < n; ++i) {
      const Complex rotate =
          std::polar(1.0, -kTau * phase[static_cast<std::size_t>(i)]);
      Complex numerator{0.0, 0.0};
      double denominator = 0.0;
      for (int tone = 0; tone < tones; ++tone) {
        const std::size_t index =
            static_cast<std::size_t>((i * 3 + ix) * tones + tone);
        const Complex value = observations_[index] * rotate;
        const double weight = std::exp(2.0 * amplitude_ * value.real());
        numerator += value * weight;
        denominator += weight;
      }
      u[static_cast<std::size_t>(i)] = numerator / denominator;
      const int known = known_[static_cast<std::size_t>(i)];
      if (known >= 0) {
        u[static_cast<std::size_t>(i)] =
            observations_[static_cast<std::size_t>((i * 3 + ix) * tones + known)] *
            rotate;
      }
      const double weight = std::max(0.25, u[static_cast<std::size_t>(i)].real());
      H[0] += X[static_cast<std::size_t>(i)][0] *
              X[static_cast<std::size_t>(i)][0] * weight;
      H[1] += X[static_cast<std::size_t>(i)][0] *
              X[static_cast<std::size_t>(i)][1] * weight;
      H[3] += X[static_cast<std::size_t>(i)][1] *
              X[static_cast<std::size_t>(i)][1] * weight;
      rhs[0] += X[static_cast<std::size_t>(i)][0] *
                u[static_cast<std::size_t>(i)].imag();
      rhs[1] += X[static_cast<std::size_t>(i)][1] *
                u[static_cast<std::size_t>(i)].imag();
    }
    H[2] = H[1];
    const double determinant = H[0] * H[3] - H[1] * H[2];
    if (determinant == 0.0) break;
    const double solve0 = (H[3] * rhs[0] - H[1] * rhs[1]) / determinant;
    const double solve1 = (H[0] * rhs[1] - H[2] * rhs[0]) / determinant;
    for (int i = 0; i < n; ++i) {
      phase[static_cast<std::size_t>(i)] +=
          (X[static_cast<std::size_t>(i)][0] * solve0 +
           X[static_cast<std::size_t>(i)][1] * solve1) /
          kTau;
    }
  }

  const auto grid = make_grid(profile_);
  std::vector<double> result;
  result.reserve(static_cast<std::size_t>(kDataSymbols) * tones);
  for (int row = kPreambleSymbols; row < n; ++row) {
    const int slot = row - kPreambleSymbols;
    if (slot < 0 || slot >= kBlockSymbols || grid[static_cast<std::size_t>(slot)] >= 0) {
      continue;
    }
    const Complex rotate =
        std::polar(1.0, -kTau * phase[static_cast<std::size_t>(row)]);
    for (int tone = 0; tone < tones; ++tone) {
      result.push_back(
          2.0 * amplitude_ *
          (observations_[static_cast<std::size_t>((row * 3 + ix) * tones + tone)] *
           rotate)
              .real());
    }
  }
  return result;
}

void Track::next_block(std::span<const std::uint8_t> encoded) {
  if (slots_ != kPreambleSymbols + kBlockSymbols) {
    throw std::logic_error("JS16 120 track needs a complete block");
  }
  if (!encoded.empty() &&
      (encoded.size() != kDataSymbols ||
       std::any_of(encoded.begin(), encoded.end(),
                   [this](auto tone) { return tone >= profile_.tones; }))) {
    throw std::invalid_argument("JS16 120 track needs valid verified data tones");
  }
  const auto grid = make_grid(profile_);
  std::vector<int> tail(grid.begin(), grid.end());
  if (!encoded.empty()) {
    std::size_t index = 0;
    for (int& value : tail) {
      if (value < 0 && index < encoded.size()) {
        value = encoded[index++];
      }
    }
    std::vector<int> known(known_.begin(), known_.begin() + kPreambleSymbols);
    known.insert(known.end(), tail.begin(), tail.end());
    fit(known);
  }

  std::vector<int> next(known_.size());
  std::copy(tail.end() - kPreambleSymbols, tail.end(), next.begin());
  std::copy(grid.begin(), grid.end(), next.begin() + kPreambleSymbols);
  known_ = std::move(next);

  const double drift = out_[9];
  const double freq = out_[8] + drift * (108.0 / profile_.baud());
  const double baud = profile_.baud();
  const double spread =
      encoded.empty() ? 0.0 : 0.00048 * (baud / 3.75) * (baud / 3.75);
  std::vector<Complex> hist;
  const int keep = std::min(slots_, kPreambleSymbols);
  hist.insert(hist.end(),
              observations_.end() - static_cast<std::ptrdiff_t>(keep * 3 * profile_.tones),
              observations_.end());
  observations_.clear();
  slots_ = 0;
  set_bank(freq, drift, spread);
  const int tones = profile_.tones;
  for (int slot = 0; slot < keep; ++slot) {
    add(std::span<const Complex>(
        hist.data() + static_cast<std::size_t>(slot * 3 * tones),
        static_cast<std::size_t>(3 * tones)));
  }
}

}  // namespace js8core::js16_120
