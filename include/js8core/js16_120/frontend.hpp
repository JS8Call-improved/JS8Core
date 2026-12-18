#pragma once

#include <complex>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "js8core/js16_120/profile.hpp"

namespace js8core::js16_120 {

inline constexpr double kFrontEndRate = 480.0;

// Streaming real-audio front end: translate the tuned center to DC, low-pass
// at 203 Hz and decimate to 480 Hz complex baseband.
class FrontEnd {
 public:
  // Throws std::invalid_argument unless the rate is 12000, 24000 or 48000 and
  // the center leaves 200 Hz of margin.
  FrontEnd(int sample_rate, double center_hz);

  FrontEnd(FrontEnd const&) = delete;
  FrontEnd& operator=(FrontEnd const&) = delete;

  int sample_rate() const { return sample_rate_; }
  double center_hz() const { return center_hz_; }
  int decimation() const { return decimation_; }
  // Sum of squared taps times the decimation; normalizes matched energies.
  double factor() const { return factor_; }
  // Output samples of group delay in the 480 Hz stream.
  int delay() const { return 8; }

  // Consume any number of real samples and return the baseband produced.
  std::vector<std::complex<double>> process(std::span<const double> audio);
  std::vector<std::complex<double>> process(std::span<const float> audio);

 private:
  std::vector<std::complex<double>> consume(
      const std::vector<double>& samples);

  int sample_rate_ = 12000;
  double center_hz_ = 1500.0;
  int decimation_ = 25;
  std::vector<double> taps_;
  double factor_ = 0.0;
  std::vector<double> pending_;
  std::vector<std::complex<double>> history_;
  std::uint64_t mixed_samples_ = 0;
};

// A preamble correlation found in the baseband stream.
struct Lock {
  int pos = 0;          // start of the 24-symbol preamble in the scan window
  double freq = 0.0;    // carrier offset relative to the tuned center, Hz
  double metric = 0.0;  // normalized correlation score
  double amp = 0.0;     // normalized amplitude in [0.76, 2.6]
  double scale = 0.0;   // baseband likelihood scale
  std::optional<double> snr_db;  // Signal to noise in a 2500 Hz reference bandwidth
};

// Inclusive carrier-offset interval excluded from a correlation search.
struct FrequencyExclusion {
  double low_hz;
  double high_hz;
};

// Matched-preamble search over overlapping valid FFT correlations. No start
// time or carrier phase is assumed; the scan window may include history.
class Search {
 public:
  class Window;
  // Scratch for consecutive, overlapping windows from the same Search and
  // sample stream. Keep one per cursor and discard it on discontinuities.
  class CoarseOverlap {
   private:
    friend class Window;
    std::int64_t first_start_ = 0;
    std::vector<double> powers_;
  };

  // A prepared correlation window borrows the Search and its input samples.
  // Repeated scans may change exclusions; the threshold is fixed per window.
  class Window {
   public:
    std::optional<Lock> scan(std::span<const FrequencyExclusion> excluded = {});

   private:
    friend class Search;
    Window(const Search& search, std::span<const std::complex<double>> samples,
           double threshold, CoarseOverlap* overlap, std::int64_t first_start,
           int advance);

    struct Peak {
      double score = -1.0;
      int position = 0;
    };
    void correlate(std::span<const int> rows);
    static constexpr int kFineBatch = 4;
    const Search& search_;
    std::span<const std::complex<double>> samples_;
    double threshold_;
    std::vector<double> energy_prefix_;
    std::vector<double> inv_energy_;
    std::vector<bool> shortlist_;
    std::vector<std::complex<double>> input_spectrum_;
    std::vector<std::complex<double>> work_;
    std::vector<Peak> row_peaks_;
  };

  // `span_hz` bounds the carrier search and `factor` comes from FrontEnd.
  Search(Profile const& profile, double span_hz, double factor);

  // Input must hold h-1 overlap samples plus at least one new sample and be no
  // longer than the internal FFT length. Returns the best local lock in the
  // first `len(x) - h + 1` start positions, or null when it is too weak.
  std::optional<Lock> scan(std::span<const std::complex<double>> x,
                           double threshold) const;

  // As above, but ignore the specified carrier-offset intervals. This lets a
  // caller find additional peaks without letting an existing lock mask them.
  std::optional<Lock> scan(
      std::span<const std::complex<double>> x, double threshold,
      std::span<const FrequencyExclusion> excluded) const;

  Window prepare(std::span<const std::complex<double>> x, double threshold) const;
  Window prepare(std::span<const std::complex<double>> x, double threshold,
                 CoarseOverlap& overlap, std::int64_t first_start, int advance) const;

  int reference_samples() const { return reference_samples_; }
  double bin_hz() const { return bin_hz_; }

 private:
  Profile profile_;
  double factor_ = 0.0;
  double span_hz_ = 0.0;
  int reference_samples_ = 0;
  int fft_size_ = 0;
  double bin_hz_ = 0.0;
  int shift_count_ = 0;
  std::vector<int> shifts_;
  std::vector<std::complex<double>> reference_;
  // A frequency-shifted filter is a circular view of this one spectrum.
  std::vector<std::complex<double>> spectrum_;
  std::vector<double> time_;
};

}  // namespace js8core::js16_120
