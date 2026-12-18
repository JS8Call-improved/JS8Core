#include "js8core/js16_120/frontend.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <stdexcept>
#include <vector>

// Acquisition performs many transforms of the same four sizes. Give it a
// local plan cache without changing PocketFFT's configuration elsewhere.
#define POCKETFFT_NAMESPACE js16_120_pocketfft
#define POCKETFFT_CACHE_SIZE 8
#include "pocketfft/pocketfft_hdronly.h"
#undef POCKETFFT_CACHE_SIZE
#undef POCKETFFT_NAMESPACE

namespace js8core::js16_120 {
namespace {

using Complex = std::complex<double>;

void fft(std::vector<Complex>& data, bool forward) {
  const auto size = data.size();
  if (size == 0) return;
  js16_120_pocketfft::shape_t shape{size};
  js16_120_pocketfft::stride_t stride{static_cast<std::ptrdiff_t>(sizeof(Complex))};
  js16_120_pocketfft::c2c<double>(shape, stride, stride, {0}, forward, data.data(),
                         data.data(), forward ? 1.0 : 1.0 / static_cast<double>(size),
                         1);
}

// Modified Bessel function of the first kind, order zero, by its power series.
double bessel_i0(double x) {
  const double y = x * x * 0.25;
  double term = 1.0;
  double sum = 1.0;
  for (int k = 1; k < 64; ++k) {
    term *= y / (static_cast<double>(k) * static_cast<double>(k));
    sum += term;
    if (term <= sum * 1e-17) break;
  }
  return sum;
}

double sinc(double x) {
  if (std::abs(x) < 1e-12) return 1.0;
  const double pix = std::numbers::pi * x;
  return std::sin(pix) / pix;
}

// Kaiser-windowed low-pass with unity DC gain, matching the reference front
// end: firwin(16*d+1, 203 Hz, window=('kaiser', 8)).
std::vector<double> make_lowpass(int rate, int decimation) {
  const int taps = 16 * decimation + 1;
  const double beta = 8.0;
  const double cutoff = 2.0 * 203.0 / static_cast<double>(rate);
  const double alpha = 0.5 * static_cast<double>(taps - 1);
  const double denominator = bessel_i0(beta);
  std::vector<double> h(static_cast<std::size_t>(taps));
  double sum = 0.0;
  for (int n = 0; n < taps; ++n) {
    const double ratio = 2.0 * static_cast<double>(n) /
                             static_cast<double>(taps - 1) -
                         1.0;
    const double window =
        bessel_i0(beta * std::sqrt(std::max(0.0, 1.0 - ratio * ratio))) /
        denominator;
    const double value =
        cutoff * sinc(cutoff * (static_cast<double>(n) - alpha)) * window;
    h[static_cast<std::size_t>(n)] = value;
    sum += value;
  }
  for (double& value : h) value /= sum;
  return h;
}

// Smallest 5-smooth integer at least `target`, like scipy.fft.next_fast_len.
int next_fast_len(int target) {
  for (int n = std::max(1, target);; ++n) {
    int value = n;
    for (int p : {2, 3, 5}) {
      while (value % p == 0) value /= p;
    }
    if (value == 1) return n;
  }
}

}  // namespace

FrontEnd::FrontEnd(int sample_rate, double center_hz)
    : sample_rate_(sample_rate), center_hz_(center_hz) {
  if (sample_rate != 12000 && sample_rate != 24000 && sample_rate != 48000) {
    throw std::invalid_argument(
        "JS16 120 front end needs 12000, 24000 or 48000 Hz");
  }
  if (!(center_hz > 200.0 && center_hz < sample_rate / 2.0 - 200.0)) {
    throw std::invalid_argument(
        "JS16 120 center must leave 200 Hz of margin");
  }
  decimation_ = sample_rate / static_cast<int>(kFrontEndRate);
  taps_ = make_lowpass(sample_rate_, decimation_);
  double energy = 0.0;
  for (double tap : taps_) energy += tap * tap;
  factor_ = energy * static_cast<double>(decimation_);
  history_.assign(taps_.size() - 1, Complex{0.0, 0.0});
  pending_.reserve(static_cast<std::size_t>(sample_rate_));
}

std::vector<Complex> FrontEnd::process(std::span<const double> audio) {
  std::vector<double> samples(audio.begin(), audio.end());
  return consume(samples);
}

std::vector<Complex> FrontEnd::process(std::span<const float> audio) {
  std::vector<double> samples(audio.begin(), audio.end());
  return consume(samples);
}

std::vector<Complex> FrontEnd::consume(const std::vector<double>& samples) {
  pending_.insert(pending_.end(), samples.begin(), samples.end());
  const std::size_t d = static_cast<std::size_t>(decimation_);
  const std::size_t n = pending_.size() / d * d;
  if (n == 0) return {};

  // Mix the center to DC at the original sample rate.
  std::vector<Complex> mixed(n);
  const Complex step = std::polar(
      1.0, -2.0 * std::numbers::pi * center_hz_ /
               static_cast<double>(sample_rate_));
  Complex phasor = std::polar(
      1.0, -2.0 * std::numbers::pi * center_hz_ *
               static_cast<double>(mixed_samples_) /
               static_cast<double>(sample_rate_));
  for (std::size_t i = 0; i < n; ++i) {
    mixed[i] = pending_[i] * phasor;
    phasor *= step;
    if ((i & 1023) == 1023) {
      phasor = std::polar(
          1.0, -2.0 * std::numbers::pi * center_hz_ *
                   static_cast<double>(mixed_samples_ + i + 1) /
                   static_cast<double>(sample_rate_));
    }
  }

  // Convolve with the history, then decimate. The first 16 output samples of
  // each block align the convolution to the current input time.
  std::vector<Complex> combined;
  combined.reserve(history_.size() + n);
  combined.insert(combined.end(), history_.begin(), history_.end());
  combined.insert(combined.end(), mixed.begin(), mixed.end());

  const std::size_t taps = taps_.size();
  const std::size_t outputs = n / d;
  std::vector<Complex> out(outputs);
  for (std::size_t i = 0; i < outputs; ++i) {
    const std::size_t base = (taps - 1) + i * d;
    Complex sum{0.0, 0.0};
    for (std::size_t m = 0; m < taps; ++m) {
      sum += taps_[m] * combined[base - m];
    }
    out[i] = sum;
  }

  history_.assign(combined.end() - static_cast<std::ptrdiff_t>(taps - 1),
                  combined.end());
  pending_.erase(pending_.begin(),
                 pending_.begin() + static_cast<std::ptrdiff_t>(n));
  mixed_samples_ += n;
  return out;
}

Search::Search(const Profile& profile, double span_hz, double factor)
    : profile_(profile), factor_(factor), span_hz_(span_hz) {
  if (!(span_hz > 0.0 && span_hz <= 150.0)) {
    throw std::invalid_argument("JS16 120 search span must be in (0, 150] Hz");
  }
  const int ns = profile_.symbol_samples(static_cast<int>(kFrontEndRate));
  reference_samples_ = kPreambleSymbols * ns;
  fft_size_ = next_fast_len(3 * reference_samples_);
  bin_hz_ = kFrontEndRate / static_cast<double>(fft_size_);
  const int k = static_cast<int>(std::ceil(span_hz / bin_hz_));
  shift_count_ = 2 * k + 1;
  shifts_.reserve(static_cast<std::size_t>(shift_count_));
  for (int shift = -k; shift <= k; ++shift) shifts_.push_back(shift);

  reference_.resize(static_cast<std::size_t>(reference_samples_));
  for (int i = 0; i < reference_samples_; ++i) {
    const int symbol = i / ns;
    const double t = static_cast<double>(i) / kFrontEndRate;
    const double freq =
        (static_cast<double>(profile_.preamble[static_cast<std::size_t>(symbol)]) -
         static_cast<double>(profile_.tones - 1) * 0.5) *
        profile_.baud();
    reference_[static_cast<std::size_t>(i)] =
        std::polar(1.0, 2.0 * std::numbers::pi * t * freq);
  }

  spectrum_.assign(static_cast<std::size_t>(fft_size_), Complex{0.0, 0.0});
  std::copy(reference_.begin(), reference_.end(), spectrum_.begin());
  fft(spectrum_, true);
  const double norm = 1.0 / std::sqrt(static_cast<double>(reference_samples_));
  for (Complex& value : spectrum_) value = std::conj(value) * norm;
  time_.resize(static_cast<std::size_t>(reference_samples_));
  for (int i = 0; i < reference_samples_; ++i) {
    time_[static_cast<std::size_t>(i)] =
        static_cast<double>(i) / kFrontEndRate;
  }
}

std::optional<Lock> Search::scan(std::span<const Complex> x,
                                 double threshold) const {
  return scan(x, threshold, {});
}

std::optional<Lock> Search::scan(
    std::span<const Complex> x, double threshold,
    std::span<const FrequencyExclusion> excluded) const {
  return prepare(x, threshold).scan(excluded);
}

Search::Window Search::prepare(std::span<const Complex> x, double threshold) const {
  return Window(*this, x, threshold, nullptr, 0, 0);
}

Search::Window Search::prepare(std::span<const Complex> x, double threshold,
                               CoarseOverlap& overlap, std::int64_t first_start,
                               int advance) const {
  return Window(*this, x, threshold, &overlap, first_start, advance);
}

Search::Window::Window(const Search& search, std::span<const Complex> x, double threshold,
                       CoarseOverlap* overlap, std::int64_t first_start, int advance)
    : search_(search), samples_(x), threshold_(threshold) {
  const int h = search.reference_samples_;
  const int m = static_cast<int>(x.size()) - h + 1;
  if (m <= 0 || x.size() > static_cast<std::size_t>(search.fft_size_)) return;

  energy_prefix_.resize(x.size() + 1);
  for (std::size_t i = 0; i < x.size(); ++i) {
    energy_prefix_[i + 1] = energy_prefix_[i] + std::norm(x[i]);
  }
  inv_energy_.resize(m);
  double maximum = 0.0;
  for (int b = 0; b < m; ++b) {
    const double energy = energy_prefix_[b + h] - energy_prefix_[b];
    inv_energy_[b] = energy;
    maximum = std::max(maximum, energy);
  }
  if (maximum < 1e-18) return;
  const double floor_energy = std::max(1e-18, maximum * 1e-9);
  for (double& energy : inv_energy_) {
    energy = static_cast<double>(h) * search.factor_ / std::max(energy, floor_energy);
  }

  // For wide searches, correlate on a sparse time grid first. Mixing each
  // window by the conjugate preamble makes a matching carrier a single FFT
  // peak. The fine search below still tests every sample and verifies the
  // peak with the original noise and interference gates.
  shortlist_.assign(search.shift_count_, true);
  if (search.span_hz_ > 12.0) {
    const int coarse_size = 2 * h;
    constexpr int step = 4;
    const auto coarse_bin = [&](int shift) {
      return static_cast<int>(std::lround(shift * search.bin_hz_ * coarse_size / kFrontEndRate));
    };
    const int edge = coarse_bin(search.shifts_.back()) + 1;
    const int bins = 2 * edge + 1;
    const int keep = (overlap && advance > 0 && advance % step == 0 && m > advance)
        ? (m - advance + step - 1) / step : 0;
    const auto keep_size = static_cast<std::size_t>(keep) * bins;
    std::size_t cached_rows = 0;
    if (overlap) {
      if (first_start >= overlap->first_start_) cached_rows = overlap->powers_.size() / bins;
      overlap->powers_.resize(std::max(cached_rows * bins, keep_size));
    }
    std::vector<Complex> coarse(coarse_size);
    std::vector<double> peaks(bins);
    const auto scan_start = [&](int start, bool aligned) {
      const double* cached = nullptr;
      if (overlap && aligned) {
        const auto offset = first_start + start - overlap->first_start_;
        if (offset >= 0 && offset % step == 0 &&
            static_cast<std::uint64_t>(offset / step) < cached_rows) {
          cached = overlap->powers_.data() + (offset / step) * bins;
        }
      }
      if (!cached) {
        for (int i = 0; i < h; ++i) {
          coarse[i] = x[start + i] * std::conj(search.reference_[i]);
        }
        std::fill(coarse.begin() + h, coarse.end(), Complex{});
        fft(coarse, true);
      }
      const double scale = inv_energy_[start] / h;
      double* next = (keep && aligned && start >= advance)
          ? overlap->powers_.data() + ((start - advance) / step) * bins : nullptr;
      if (cached) {
        for (int i = 0; i < bins; ++i) peaks[i] = std::max(peaks[i], cached[i] * scale);
        // Windows advance monotonically. The new row is below this cached
        // row in the buffer, so copying it cannot overwrite a future input.
        if (next) std::copy_n(cached, bins, next);
        return;
      }
      // Retain the unnormalized powers; a neighboring window has its own
      // energy prefix and floor, even for these identical preamble samples.
      int bin = coarse_size - edge;
      for (int i = 0; i < bins; ++i) {
        const double power = std::norm(coarse[bin]);
        peaks[i] = std::max(peaks[i], power * scale);
        if (next) next[i] = power;
        if (++bin == coarse_size) bin = 0;
      }
    };
    for (int start = 0; start < m; start += step) scan_start(start, true);
    if ((m - 1) % step != 0) scan_start(m - 1, false);
    if (overlap) {
      overlap->powers_.resize(keep_size);
      overlap->first_start_ = first_start + advance;
    }
    bool any = false;
    for (int row = 0; row < search.shift_count_; ++row) {
      const int bin = edge + coarse_bin(search.shifts_[row]);
      const double nearby = std::max({peaks[bin - 1], peaks[bin], peaks[bin + 1]});
      shortlist_[row] = nearby >= threshold * 0.55;
      any |= shortlist_[row];
    }
    if (!any) return;
  }

  input_spectrum_.resize(search.fft_size_);
  std::copy(x.begin(), x.end(), input_spectrum_.begin());
  fft(input_spectrum_, true);
  work_.resize(search.fft_size_ * kFineBatch);
  row_peaks_.resize(search.shift_count_);
}

void Search::Window::correlate(std::span<const int> rows) {
  const int size = search_.fft_size_;
  const int batch = static_cast<int>(rows.size());
  for (int lane = 0; lane < batch; ++lane) {
    const int shift = search_.shifts_[rows[lane]];
    const int split = shift < 0 ? size + shift : shift;
    const auto* filter = search_.spectrum_.data();
    auto* work = work_.data() + lane * size;
    for (int j = 0; j < split; ++j) work[j] = input_spectrum_[j] * filter[size - split + j];
    for (int j = split; j < size; ++j) work[j] = input_spectrum_[j] * filter[j - split];
  }
  const js16_120_pocketfft::shape_t shape{rows.size(), static_cast<std::size_t>(size)};
  const auto stride = static_cast<std::ptrdiff_t>(sizeof(Complex));
  const js16_120_pocketfft::stride_t strides{size * stride, stride};
  js16_120_pocketfft::c2c<double>(shape, strides, strides, {1}, false, work_.data(),
                               work_.data(), 1.0 / size, 1);
  for (int lane = 0; lane < batch; ++lane) {
    auto& peak = row_peaks_[rows[lane]];
    const auto* work = work_.data() + lane * size;
    for (std::size_t b = 0; b < inv_energy_.size(); ++b) {
      const double stat = std::norm(work[b]) * inv_energy_[b];
      if (stat > peak.score) peak = {stat, static_cast<int>(b)};
    }
  }
}

std::optional<Lock> Search::Window::scan(std::span<const FrequencyExclusion> excluded) {
  if (input_spectrum_.empty()) return std::nullopt;
  const auto& search = search_;
  const int h = search.reference_samples_;
  std::vector<int> candidates;
  std::array<int, kFineBatch> pending;
  std::size_t count = 0;
  int best_row = 0;
  int best_pos = 0;
  double best_stat = -1.0;
  for (int row = 0; row < search.shift_count_; ++row) {
    if (!shortlist_[row]) continue;
    const double row_hz = search.shifts_[row] * search.bin_hz_;
    if (std::any_of(excluded.begin(), excluded.end(),
                    [row_hz](const FrequencyExclusion& interval) {
                      return row_hz >= interval.low_hz && row_hz <= interval.high_hz;
                    })) {
      continue;
    }
    candidates.push_back(row);
    if (row_peaks_[row].score < 0.0) {
      pending[count++] = row;
      if (count == pending.size()) {
        correlate(pending);
        count = 0;
      }
    }
  }
  if (count != 0) correlate(std::span(pending).first(count));
  for (int row : candidates) {
    const auto& peak = row_peaks_[row];
    if (peak.score > best_stat) {
      best_stat = peak.score;
      best_row = row;
      best_pos = peak.position;
    }
  }
  if (best_stat < threshold_ * 0.89) return std::nullopt;

  const double bin_hz = search.bin_hz_;
  double freq = search.shifts_[best_row] * bin_hz;
  std::vector<Complex> z(static_cast<std::size_t>(h));
  for (int i = 0; i < h; ++i) {
    z[static_cast<std::size_t>(i)] =
        samples_[best_pos + i] * std::conj(search.reference_[i]);
  }

  const auto magnitude = [&](double candidate) {
    Complex sum{0.0, 0.0};
    const Complex step =
        std::polar(1.0, -2.0 * std::numbers::pi * candidate / kFrontEndRate);
    Complex phasor = std::polar(
        1.0, -2.0 * std::numbers::pi * candidate *
                  search.time_[0]);
    for (int i = 0; i < h; ++i) {
      sum += z[static_cast<std::size_t>(i)] * phasor;
      phasor *= step;
      if ((i & 1023) == 1023 && i + 1 < h) {
        phasor = std::polar(
            1.0, -2.0 * std::numbers::pi * candidate *
                      search.time_[static_cast<std::size_t>(i + 1)]);
      }
    }
    return std::abs(sum);
  };

  // Bounded one-dimensional maximization of the preamble correlation. The
  // main lobe is wider than one FFT bin, so golden section is well behaved.
  double low = freq - bin_hz;
  double high = freq + bin_hz;
  constexpr double kPhi = 0.6180339887498949;
  double c = high - kPhi * (high - low);
  double d = low + kPhi * (high - low);
  double fc = magnitude(c);
  double fd = magnitude(d);
  for (int iteration = 0; iteration < 60; ++iteration) {
    if (fc > fd) {
      high = d;
      d = c;
      fd = fc;
      c = high - kPhi * (high - low);
      fc = magnitude(c);
    } else {
      low = c;
      c = d;
      fc = fd;
      d = low + kPhi * (high - low);
      fd = magnitude(d);
    }
  }
  freq = 0.5 * (low + high);
  if (std::any_of(excluded.begin(), excluded.end(),
                  [freq](const FrequencyExclusion& interval) {
                    return freq >= interval.low_hz && freq <= interval.high_hz;
                  })) {
    return std::nullopt;
  }
  const double correlation = magnitude(freq);
  const double metric =
      correlation * correlation * inv_energy_[best_pos] /
      static_cast<double>(h);
  if (metric < threshold_ || std::abs(freq) > search.span_hz_ + 0.12) {
    return std::nullopt;
  }

  // Normalize by the per-bin noise variance and reject narrow interferers.
  std::vector<Complex> y(static_cast<std::size_t>(h));
  const Complex step =
      std::polar(1.0, -2.0 * std::numbers::pi * freq / kFrontEndRate);
  Complex phasor =
      std::polar(1.0, -2.0 * std::numbers::pi * freq * search.time_[0]);
  for (int i = 0; i < h; ++i) {
    y[static_cast<std::size_t>(i)] = z[static_cast<std::size_t>(i)] * phasor;
    phasor *= step;
    if ((i & 1023) == 1023 && i + 1 < h) {
      phasor = std::polar(
          1.0, -2.0 * std::numbers::pi * freq *
                    search.time_[static_cast<std::size_t>(i + 1)]);
    }
  }

  Complex mean{0.0, 0.0};
  for (const Complex& value : y) mean += value;
  mean /= static_cast<double>(h);
  const int ns = search.profile_.symbol_samples(static_cast<int>(kFrontEndRate));
  const double amp = std::abs(mean) * std::sqrt(static_cast<double>(ns));

  std::vector<Complex> row(static_cast<std::size_t>(ns));
  double peak = 0.0;
  for (int symbol = 0; symbol < kPreambleSymbols; ++symbol) {
    std::copy_n(y.begin() + symbol * ns, ns, row.begin());
    fft(row, true);
    double top = 0.0;
    for (int k = 0; k < ns; ++k) top = std::max(top, std::norm(row[static_cast<std::size_t>(k)]));
    peak += top / static_cast<double>(ns);
  }
  peak /= static_cast<double>(kPreambleSymbols);

  const double energy =
      energy_prefix_[best_pos + h] - energy_prefix_[best_pos];
  const double signal_power = std::norm(mean);
  const double noise_power =
      (energy / static_cast<double>(h) - signal_power) / search.factor_;
  double noise_floor = noise_power;
  noise_floor = std::max(1e-24, noise_floor);
  noise_floor = std::max(noise_floor, amp * amp / 200.0);
  if (peak > 14.0 * noise_floor && amp * amp < 0.32 * peak) {
    return std::nullopt;
  }
  const double scale =
      std::min(1.0 / std::sqrt(noise_floor), 2.6 / std::max(amp, 1e-12));
  Lock lock;
  lock.pos = best_pos;
  lock.freq = freq;
  lock.metric = metric;
  lock.amp = std::clamp(amp * scale, 0.76, 2.6);
  lock.scale = scale;
  if (signal_power > 0.0 && noise_power > 0.0) {
    // Match the measured reporting scales of legacy JS8 Normal and Slow.
    const double legacy_offset_db = search.profile_.mode == Mode::Js32_120 ? 5.0 : 7.0;
    lock.snr_db =
        10.0 * std::log10(signal_power / noise_power * kFrontEndRate / 2500.0) -
        legacy_offset_db;
  }
  return lock;
}

}  // namespace js8core::js16_120
