// Generates one-cycle JS8 test WAVs (Normal 15 s by default; speed=fast 10 s,
// speed=turbo 6 s) with known frames at
// known SNRs, plus truth.tsv. SNR uses the usual 2500 Hz reference bandwidth.
// Usage: synth_gen <out folder> <seed> [noise|directed] [fade=<spread Hz>,<delay ms>]
//        [drift=<Hz/s>] [clock=<s>]
// drift= gives each signal a steady frequency drift at a random rate within
// +-<Hz/s>, centred on mid-frame. clock= moves each signal's start by a
// random amount within +-<s> (a station clock that is off).
//        [files=<files per level>] [levels=<dB>,<dB>,...]
// fade= passes each signal through the ITU-R F.1487 two-path fading channel
// (Watterson model): two independently fading paths of equal average power,
// Gaussian Doppler spectrum with frequency spread = 2 sigma, the second path
// delayed. SNR is then the average signal power over the noise. Fading uses
// its own random stream, so a faded set has the same frames, frequencies,
// times and noise as the fade-free set made with the same seed.
#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "js8core/decoder.hpp"
#include "js8core/protocol/costas.hpp"
#include "js8core/protocol/varicode.hpp"

using namespace js8core;

namespace {

constexpr int kRate = 12000;
// Set from speed= at startup (Normal by default): samples per file (one
// cycle), samples per tone, tone spacing, start delay, sync pattern.
// Values from include/js8core/protocol/constants.hpp and the decoder's
// ModeProfile table (src/decoder/decoder_tables.hpp).
int kSamples = 15 * kRate;
int kSymbolSamples = 1920;
double kToneSpacing = double(kRate) / kSymbolSamples;
double kStartSeconds = 0.5;
protocol::CostasType kCostasType = protocol::CostasType::Original;
constexpr double kNoiseSigma = 300.0;
constexpr char kAlphabet[] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz-+";

void put32(std::ofstream& o, std::uint32_t v) { o.write(reinterpret_cast<char*>(&v), 4); }
void put16(std::ofstream& o, std::uint16_t v) { o.write(reinterpret_cast<char*>(&v), 2); }

void write_wav(std::string const& path, std::vector<std::int16_t> const& s) {
  std::ofstream o(path, std::ios::binary);
  std::uint32_t const bytes = static_cast<std::uint32_t>(s.size() * 2);
  o.write("RIFF", 4); put32(o, 36 + bytes); o.write("WAVE", 4);
  o.write("fmt ", 4); put32(o, 16); put16(o, 1); put16(o, 1);
  put32(o, kRate); put32(o, kRate * 2); put16(o, 2); put16(o, 16);
  o.write("data", 4); put32(o, bytes);
  o.write(reinterpret_cast<char const*>(s.data()), bytes);
}

std::string hex(std::string const& s) {
  static char const d[] = "0123456789abcdef";
  std::string h;
  for (unsigned char c : s) { h += d[c >> 4]; h += d[c & 15]; }
  return h;
}

// A random 6-character callsign (two letters, digit, three letters), packed.
std::uint32_t random_call(std::mt19937& rng) {
  std::string call;
  call += static_cast<char>('A' + rng() % 26);
  call += static_cast<char>('A' + rng() % 26);
  call += static_cast<char>('0' + rng() % 10);
  for (int i = 0; i < 3; ++i) call += static_cast<char>('A' + rng() % 26);
  return protocol::varicode::pack_callsign(call, nullptr);
}

// Random draws come from raw std::mt19937 words only: the engine's output is
// fixed by the C++ standard, the standard distributions are not, so every
// standard library makes the same draws.
double unit_draw(std::mt19937& rng) {  // in (0, 1)
  return (static_cast<double>(rng()) + 0.5) / 4294967296.0;
}
double gaussian_draw(std::mt19937& rng, double sigma) {  // Box-Muller, one value per pair
  double const radius = std::sqrt(-2.0 * std::log(unit_draw(rng)));
  return sigma * radius * std::cos(2.0 * M_PI * unit_draw(rng));
}

// One fading path's complex gain at every audio sample, average power `power`.
// Complex white Gaussian noise at 20 x spread samples per second is filtered
// by a Gaussian whose power response is exp(-f^2 / (2 sigma^2)), sigma =
// spread / 2, then linearly interpolated to the audio rate.
std::vector<std::complex<double>> fading_gain(double spread, double power, std::mt19937& rng) {
  auto white = [](std::mt19937& r) { return gaussian_draw(r, std::sqrt(0.5)); };
  double const rate = 20.0 * spread;
  double const sigma = spread / 2.0;
  // Time-domain Gaussian exp(-t^2 / (2 s^2)) has power response
  // exp(-4 pi^2 s^2 f^2); matching exp(-f^2 / (2 sigma^2)) gives this s.
  double const s = rate / (2.0 * std::sqrt(2.0) * M_PI * sigma);  // in gain samples
  int const half = static_cast<int>(std::ceil(4.0 * s));
  std::vector<double> taps(2 * half + 1);
  double energy = 0.0;
  for (int k = -half; k <= half; ++k) {
    taps[k + half] = std::exp(-0.5 * k * k / (s * s));
    energy += taps[k + half] * taps[k + half];
  }
  for (auto& t : taps) t *= std::sqrt(power / energy);

  int const count = static_cast<int>(std::ceil(kSamples / double(kRate) * rate)) + 2;
  std::vector<std::complex<double>> noise(count + 2 * half);
  for (auto& w : noise) w = {white(rng), white(rng)};
  std::vector<std::complex<double>> slow(count);
  for (int i = 0; i < count; ++i) {
    for (int k = 0; k <= 2 * half; ++k) slow[i] += taps[k] * noise[i + k];
  }
  std::vector<std::complex<double>> gain(kSamples);
  for (int n = 0; n < kSamples; ++n) {
    double const x = n * rate / kRate;
    int const i = static_cast<int>(x);
    gain[n] = slow[i] + (x - i) * (slow[i + 1] - slow[i]);
  }
  return gain;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: synth_gen <out> <seed> [noise|directed] [fade=<Hz>,<ms>] [drift=<Hz/s>] [clock=<s>] [files=<n>] [levels=<dB>,...] [signals=<n>] [speed=normal|fast|turbo|slow]\n");
    return 2;
  }
  std::string const out = argv[1];
  unsigned const seed = static_cast<unsigned>(std::stoul(argv[2]));
  std::mt19937 rng(seed);
  std::mt19937 fade_rng(seed ^ 0x9e3779b9u);
  // Drift and clock offsets use their own stream too, so sets made without
  // them stay identical to before.
  std::mt19937 harsh_rng(seed ^ 0x85ebca6bu);
  auto noise = [](std::mt19937& r) { return gaussian_draw(r, kNoiseSigma); };
  auto unit = [](std::mt19937& r) { return unit_draw(r); };

  bool noise_only = false;
  bool directed = false;
  double fade_spread = 0.0;  // Hz; 0 = no fading
  double fade_delay = 0.0;   // ms
  double drift_max = 0.0;    // Hz per second; each signal drifts at a random rate within +-drift_max
  double clock_max = 0.0;    // s; each signal's start moves by a random amount within +-clock_max
  int files_override = 0;
  int signals_override = 0;
  std::vector<int> levels_override;
  for (int a = 3; a < argc; ++a) {
    std::string const arg = argv[a];
    if (arg == "noise") noise_only = true;
    else if (arg == "speed=normal") {}
    else if (arg == "speed=fast") {
      kSamples = 10 * kRate; kSymbolSamples = 1200; kStartSeconds = 0.2;
      kCostasType = protocol::CostasType::Modified;
    } else if (arg == "speed=slow") {
      kSamples = 30 * kRate; kSymbolSamples = 3840; kStartSeconds = 0.5;
      kCostasType = protocol::CostasType::Modified;
    } else if (arg == "speed=turbo") {
      kSamples = 6 * kRate; kSymbolSamples = 600; kStartSeconds = 0.1;
      kCostasType = protocol::CostasType::Modified;
    }
    else if (arg == "directed") directed = true;
    else if (arg.rfind("fade=", 0) == 0 && std::sscanf(arg.c_str() + 5, "%lf,%lf", &fade_spread, &fade_delay) == 2 &&
             fade_spread > 0.0 && fade_delay >= 0.0) {}
    else if (arg.rfind("drift=", 0) == 0 && (drift_max = std::atof(arg.c_str() + 6)) > 0.0) {}
    else if (arg.rfind("clock=", 0) == 0 && (clock_max = std::atof(arg.c_str() + 6)) > 0.0) {}
    else if (arg.rfind("files=", 0) == 0 && (files_override = std::atoi(arg.c_str() + 6)) > 0) {}
    else if (arg.rfind("signals=", 0) == 0 && (signals_override = std::atoi(arg.c_str() + 8)) > 0) {}
    else if (arg.rfind("levels=", 0) == 0) {
      for (std::size_t p = 7; p < arg.size();) {
        std::size_t const comma = arg.find(',', p);
        levels_override.push_back(std::stoi(arg.substr(p, comma - p)));
        p = comma == std::string::npos ? arg.size() : comma + 1;
      }
    } else {
      std::fprintf(stderr, "synth_gen: bad argument %s\n", arg.c_str());
      return 2;
    }
  }
  kToneSpacing = double(kRate) / kSymbolSamples;
  std::ofstream truth(out + "/truth.tsv");

  // Decoders report about 8 dB below this scale (-17 here reads as about -25).
  std::vector<int> levels = {-17, -18, -19, -20, -21, -22};
  int files_per_level = 8;
  int signals_per_file = 4;
  if (noise_only) { levels = {-99}; files_per_level = 96; }

  // Directed mode: directed frames for the callsign-hint test. Own call
  // N0OWN and 16 heard calls, written to hints.txt as "own<TAB>a,b,c...".
  std::uint32_t const own = protocol::varicode::pack_callsign("N0OWN", nullptr);
  std::vector<std::uint32_t> heard;
  if (directed) {
    levels = {-19, -20, -21, -22, -23, -24};
    std::ofstream hints(out + "/hints.txt");
    hints << "N0OWN\t";
    for (int i = 0; i < 16; ++i) {
      std::uint32_t const call = random_call(rng);
      heard.push_back(call);
      hints << (i ? "," : "") << protocol::varicode::unpack_callsign(call, false);
    }
    hints << '\n';
  }
  if (!levels_override.empty()) levels = levels_override;
  if (files_override > 0) files_per_level = files_override;
  if (signals_override > 0) {
    if (directed && signals_override != 4) {
      std::fprintf(stderr, "synth_gen: signals= works only without directed\n");
      return 2;
    }
    signals_per_file = signals_override;
  }
  // Up to 4 signals: the original layout, 450 Hz apart. More: packed evenly
  // into 200 to 2450 Hz, each at a random spot in its own slot, so slots
  // narrower than a 50 Hz signal overlap their neighbours.
  double const slot_hz = 2250.0 / signals_per_file;
  int const delay_samples = static_cast<int>(std::lround(fade_delay * kRate / 1000.0));
  auto const& costas = protocol::costas(kCostasType);

  for (int snr : levels) {
    // Amplitude for this SNR: (A^2/2) / (sigma^2 * 2500/6000) = 10^(snr/10).
    double const amp =
        std::sqrt(2.0 * kNoiseSigma * kNoiseSigma * (2500.0 / 6000.0) * std::pow(10.0, snr / 10.0));
    for (int f = 0; f < files_per_level; ++f) {
      char name[64];
      std::snprintf(name, sizeof name, "S%+03d_%d.wav", snr, f);
      std::vector<double> mix(kSamples);
      for (auto& v : mix) v = noise(rng);
      for (int k = 0; k < signals_per_file; ++k) {
        std::string frame;
        char const* kind = "random";
        if (directed) {
          // Signal k: 0 heard station to own call, 1 unknown to own call,
          // 2 heard station to unknown, 3 unknown to unknown.
          static char const* const kinds[] = {"heard>own", "any>own", "heard>any", "unknown"};
          kind = kinds[k];
          std::uint32_t const from = (k == 0 || k == 2) ? heard[rng() % heard.size()] : random_call(rng);
          std::uint32_t const to = (k <= 1) ? own : random_call(rng);
          // As sent: number 0 unless the command is SNR (25) or HEARTBEAT
          // SNR (29); first-frame flag set, data flag clear.
          std::uint32_t const command = rng() % 32;
          std::uint8_t const number = (command == 25 || command == 29) ? 1 + rng() % 62 : 0;
          std::uint64_t const value = (std::uint64_t{3} << 61) | (std::uint64_t{from} << 33) |
                                      (std::uint64_t{to} << 5) | command;
          frame = protocol::varicode::pack72bits(value, number);
        } else {
          for (int c = 0; c < 12; ++c) frame += kAlphabet[rng() % 64];
        }
        int const bits = directed ? 1 + 2 * static_cast<int>(rng() % 2) : static_cast<int>(rng() % 8);
        int tones[79];
        legacy_encode(bits, costas, frame.c_str(), tones);
        double const freq = signals_per_file <= 4 ? 500.0 + k * 450.0 + unit(rng) * 100.0
                                                  : 200.0 + (k + unit(rng)) * slot_hz;
        double dt = unit(rng) * 0.8;
        // Clock offset: the station's clock is off, so the whole frame moves
        // in time; a frame that starts before the file loses its first
        // samples. Drift: the frequency changes at a steady rate, centred on
        // mid-frame so the written frequency is the mid-frame frequency.
        if (clock_max > 0.0) dt += (2.0 * unit(harsh_rng) - 1.0) * clock_max;
        double const drift = drift_max > 0.0 ? (2.0 * unit(harsh_rng) - 1.0) * drift_max : 0.0;
        double const half_frame = 79.0 * kSymbolSamples / 2.0 / kRate;
        int const start = static_cast<int>(std::floor((kStartSeconds + dt) * kRate));
        double phase = unit(rng) * 2.0 * M_PI;
        if (fade_spread > 0.0) {
          // Faded: Re[g1(t) s(t) + g2(t) s(t - delay)], s(t) = amp e^(i phase).
          std::vector<std::complex<double>> sent(kSamples);
          for (int sym = 0; sym < 79; ++sym) {
            double const step = 2.0 * M_PI * (freq + tones[sym] * kToneSpacing) / kRate;
            for (int i = 0; i < kSymbolSamples; ++i) {
              int const k = sym * kSymbolSamples + i;
              int const n = start + k;
              if (n >= 0 && n < kSamples) sent[n] = std::polar(amp, phase);
              phase += step;
              if (drift != 0.0) phase += 2.0 * M_PI * drift * (double(k) / kRate - half_frame) / kRate;
            }
          }
          auto const g1 = fading_gain(fade_spread, 0.5, fade_rng);
          auto const g2 = fading_gain(fade_spread, 0.5, fade_rng);
          for (int n = 0; n < kSamples && !noise_only; ++n) {
            std::complex<double> v = g1[n] * sent[n];
            if (n >= delay_samples) v += g2[n] * sent[n - delay_samples];
            mix[n] += v.real();
          }
        } else {
          for (int sym = 0; sym < 79; ++sym) {
            double const step = 2.0 * M_PI * (freq + tones[sym] * kToneSpacing) / kRate;
            for (int i = 0; i < kSymbolSamples; ++i) {
              int const k = sym * kSymbolSamples + i;
              int const n = start + k;
              if (n >= 0 && n < kSamples && !noise_only) mix[n] += amp * std::sin(phase);
              phase += step;
              if (drift != 0.0) phase += 2.0 * M_PI * drift * (double(k) / kRate - half_frame) / kRate;
            }
          }
        }
        truth << name << '\t' << hex(frame) << '\t' << snr << '\t' << freq << '\t' << dt << '\t' << kind << '\n';
      }
      std::vector<std::int16_t> pcm(kSamples);
      for (int i = 0; i < kSamples; ++i) {
        pcm[i] = static_cast<std::int16_t>(std::lround(std::fmax(-32768.0, std::fmin(32767.0, mix[i]))));
      }
      write_wav(out + "/" + name, pcm);
    }
  }
  std::printf("%d files\n", static_cast<int>(levels.size()) * files_per_level);
  return 0;
}
