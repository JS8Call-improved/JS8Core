// Real-traffic JS8 test audio. One list of 700 messages (100 each of 7
// kinds: heartbeat, CQ, contact reply, directed short text, relay, ragchew,
// weather report) from 40 stations around the world, built into frames by
// JS8's own message builder (build_message_frames). The same list, in the
// same order, is sent at every speed and every level.
//
// Usage: real_gen <out folder> <seed> speed=normal|fast|turbo|slow
//        [fade=<Hz>,<ms>] [drift=<Hz/s>] [clock=<s>] [signals=<n>]
//        [levels=<dB>,...]
// Without levels=: -6 -9 -12 -15 -18 -21 -24 -27.
// Each slot (signals= per file, 4 by default) carries messages one after
// another; a message of n frames takes n files in a row (n cycles) at one
// frequency and one start time, like a station sending it. Layout, noise,
// fading and drift/clock each use their own random stream, so sets made with
// the same seed share frames, frequencies, times and noise.
// Writes truth.tsv (file, frame hex, level, Hz, start s, kind, message id,
// frame index, frames in message, sender) and messages.tsv (id, kind,
// sender, text, frames).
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
namespace vc = js8core::protocol::varicode;

namespace {

constexpr int kRate = 12000;
int kSamples = 15 * kRate;
int kSymbolSamples = 1920;
double kToneSpacing = double(kRate) / kSymbolSamples;
double kStartSeconds = 0.5;
protocol::CostasType kCostasType = protocol::CostasType::Original;
constexpr double kNoiseSigma = 300.0;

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

// Same fading model as synth_gen.cpp (ITU-R F.1487 path gain).
std::vector<std::complex<double>> fading_gain(double spread, double power, std::mt19937& rng) {
  auto white = [](std::mt19937& r) { return gaussian_draw(r, std::sqrt(0.5)); };
  double const rate = 20.0 * spread;
  double const sigma = spread / 2.0;
  double const s = rate / (2.0 * std::sqrt(2.0) * M_PI * sigma);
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

struct Station { char const* call; char const* grid; };

// 40 stations, 7 regions; short, long, portable and abroad (compound) calls.
Station const kStations[] = {
    {"VA3OSO", "FN03"}, {"K4ABC", "EM73"},  {"W1AW", "FN31"},   {"N0XYZ", "EN34"},
    {"KD9QRS", "EN52"}, {"AA5B", "EM12"},   {"W7RT", "DN31"},   {"KC2LMN", "FN20"},
    {"VE3XYZ", "FN03"}, {"VA7ABC", "CN89"}, {"VE1DEF", "FN74"}, {"G4ABC", "IO91"},
    {"M0XYZ", "IO82"},  {"DL1ABC", "JO62"}, {"F5XYZ", "JN18"},  {"PA3ABC", "JO22"},
    {"EA4XYZ", "IN80"}, {"I2ABC", "JN45"},  {"SM5XYZ", "JO89"}, {"OH2ABC", "KP20"},
    {"JA1ABC", "PM95"}, {"HL2XYZ", "PM37"}, {"BV2ABC", "PL05"}, {"VU2XYZ", "MK82"},
    {"VK2ABC", "QF56"}, {"ZL1XYZ", "RF72"}, {"PY2ABC", "GG66"}, {"LU1XYZ", "GF05"},
    {"CE3ABC", "FF46"}, {"ZS6ABC", "KG33"}, {"5Z4XYZ", "KI88"}, {"CN8ABC", "IM63"},
    {"W1A", "FN42"},    {"G4DEF/P", "IO91"}, {"VE3/G4XYZ", "FN03"}, {"DL/W1XYZ", "JO62"},
    {"VK2/ZL1ABC", "QF56"}, {"KH6ABC", "BL11"}, {"EI2ABC", "IO63"}, {"9A2XYZ", "JN75"},
};
constexpr int kStationCount = sizeof kStations / sizeof kStations[0];

char const* const kKinds[] = {"heartbeat", "cq", "reply", "short", "relay", "ragchew", "weather"};

char const* const kCq[] = {"CQ CQ CQ", "CQ DX", "CQ QRP", "CQ CQ", "CQ"};
char const* const kReply[] = {"SNR", "ACK", "HEARING?", "GRID?", "73", "RR", "QSL?", "INFO?", "STATUS?", "SNR?"};
char const* const kShort[] = {
    "GM OM TNX FOR THE CALL", "FB UR SIG GOOD HERE", "NAME IS BOB, QTH OTTAWA", "TNX FOR QSO 73",
    "GE, HOW COPY?", "RIG IS IC7300 AT 20W", "PSE QSY UP 500", "QRZ? AGN PSE",
    "SOLID COPY HERE", "GA FROM THE LAKE", "HW IS WX THERE?", "CAN U RELAY TO VK?",
};
char const* const kRelay[] = {
    "PSE QSL MY SIGNAL REPORT", "ARRIVING SUNDAY AT NOON", "NET STARTS AT 1900Z ON 7078",
    "ALL OK HERE, WILL CALL TMRW", "PLS FWD TO FAMILY ALL SAFE", "QSL CARD SENT TODAY",
};
char const* const kRagchew[] = {
    "NICE TO MEET YOU. RIG HERE IS AN IC7300 AT 20 WATTS INTO A DIPOLE AT 10 METERS.",
    "BEEN A HAM FOR 25 YEARS, MOSTLY CW BUT JS8 IS GREAT FOR WEAK SIGNALS LIKE TODAY.",
    "BAND IS OPENING NICELY. HEARD JAPAN AND NEW ZEALAND EARLIER THIS MORNING ON 20M.",
    "ANTENNA IS AN END FED HALF WAVE IN THE TREES, ABOUT 12 METERS UP. WORKS WELL.",
    "RETIRED NOW, SO PLENTY OF TIME FOR RADIO. WORKING ON DXCC WITH LOW POWER.",
    "THANKS FOR THE REPORT. I WILL TRY THE VERTICAL NEXT TIME AND COMPARE SIGNALS.",
    "WE HAD A FIELD DAY LAST WEEKEND WITH THE LOCAL CLUB, 300 CONTACTS ON BATTERY.",
    "RUNNING A HOMEBREW QRP RIG AT 5 WATTS TONIGHT, SO YOUR COPY IS IMPRESSIVE.",
};
char const* const kPlaces[] = {"TORONTO", "OTTAWA", "LONDON", "BERLIN", "TOKYO", "SYDNEY", "AUCKLAND",
                               "SAO PAULO", "NAIROBI", "DENVER", "BOSTON", "MADRID", "OSLO", "MUMBAI"};
char const* const kSky[] = {"SUNNY", "CLOUDY", "LIGHT RAIN", "HEAVY RAIN", "SNOW", "FOG", "CLEAR", "WINDY"};
char const* const kDir[] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};

template <class T, std::size_t N> T const& pick(T const (&a)[N], std::mt19937& r) { return a[r() % N]; }

struct Message { int kind; int from; std::string text; };

// The fixed message list: list seed 2026, the same for every set.
std::vector<Message> make_messages() {
  std::mt19937 r(2026u);
  std::vector<Message> out;
  for (int block = 0; block < 100; ++block) {
    int order[7] = {0, 1, 2, 3, 4, 5, 6};
    for (int i = 6; i > 0; --i) std::swap(order[i], order[r() % (i + 1)]);
    // First block starts with a CQ, last block ends with a weather report
    // (both replaced below), so every kind stays at exactly 100.
    if (block == 0) for (int i = 0; i < 7; ++i) if (order[i] == 1) std::swap(order[0], order[i]);
    if (block == 99) for (int i = 0; i < 7; ++i) if (order[i] == 6) std::swap(order[6], order[i]);
    for (int kind : order) {
      int from = static_cast<int>(r() % kStationCount);
      int to = static_cast<int>(r() % kStationCount);
      if (to == from) to = (to + 1) % kStationCount;
      std::string const T = kStations[to].call;
      std::string text;
      switch (kind) {
        case 0: text = std::string("@HB HEARTBEAT ") + kStations[from].grid; break;
        case 1: text = std::string(pick(kCq, r)) + " " + kStations[from].grid; break;
        case 2: {
          std::string c = pick(kReply, r);
          text = T + " " + c;
          if (c == "SNR") text += " -" + std::to_string(1 + r() % 24);
          break;
        }
        case 3: text = T + " " + pick(kShort, r); break;
        case 4: {
          int relay = static_cast<int>(r() % kStationCount);
          if (relay == from || relay == to) relay = (relay + 2) % kStationCount;
          text = std::string(kStations[relay].call) + ">" + T + " " + pick(kRelay, r);
          break;
        }
        case 5: text = T + " " + pick(kRagchew, r); break;
        default:
          text = std::string("@ALLCALL WX ") + pick(kPlaces, r) + " " + pick(kSky, r) + " " +
                 std::to_string(static_cast<int>(r() % 40) - 5) + "C WIND " + pick(kDir, r) + " " +
                 std::to_string(5 + r() % 40) + " KMH";
      }
      out.push_back({kind, from, text});
    }
  }
  // First and last message, as agreed: a CQ from VA3OSO and a Toronto weather line.
  out.front() = {1, 0, "CQ CQ CQ FN03"};
  out.back() = {6, 0, "@ALLCALL THE WEATHER WAS GREAT IN TORONTO TODAY, BTU"};
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr, "usage: real_gen <out> <seed> speed=normal|fast|turbo|slow [fade=<Hz>,<ms>] [drift=<Hz/s>] [clock=<s>] [signals=<n>] [levels=<dB>,...]\n");
    return 2;
  }
  std::string const out = argv[1];
  unsigned const seed = static_cast<unsigned>(std::stoul(argv[2]));
  std::mt19937 rng(seed);                     // layout: frequency, start time, phase
  std::mt19937 noise_rng(seed ^ 0x51ed270bu); // background noise
  std::mt19937 fade_rng(seed ^ 0x9e3779b9u);  // fading
  std::mt19937 harsh_rng(seed ^ 0x85ebca6bu); // drift and clock
  auto noise = [](std::mt19937& r) { return gaussian_draw(r, kNoiseSigma); };
  auto unit = [](std::mt19937& r) { return unit_draw(r); };

  int submode = -1;
  double fade_spread = 0.0, fade_delay = 0.0, drift_max = 0.0, clock_max = 0.0;
  int signals_per_file = 4;
  std::vector<int> levels = {-6, -9, -12, -15, -18, -21, -24, -27};
  for (int a = 3; a < argc; ++a) {
    std::string const arg = argv[a];
    if (arg == "speed=normal") submode = 0;
    else if (arg == "speed=fast") {
      submode = 1; kSamples = 10 * kRate; kSymbolSamples = 1200; kStartSeconds = 0.2;
      kCostasType = protocol::CostasType::Modified;
    } else if (arg == "speed=turbo") {
      submode = 2; kSamples = 6 * kRate; kSymbolSamples = 600; kStartSeconds = 0.1;
      kCostasType = protocol::CostasType::Modified;
    } else if (arg == "speed=slow") {
      submode = 4; kSamples = 30 * kRate; kSymbolSamples = 3840; kStartSeconds = 0.5;
      kCostasType = protocol::CostasType::Modified;
    } else if (arg.rfind("fade=", 0) == 0 && std::sscanf(arg.c_str() + 5, "%lf,%lf", &fade_spread, &fade_delay) == 2 &&
               fade_spread > 0.0 && fade_delay >= 0.0) {}
    else if (arg.rfind("drift=", 0) == 0 && (drift_max = std::atof(arg.c_str() + 6)) > 0.0) {}
    else if (arg.rfind("clock=", 0) == 0 && (clock_max = std::atof(arg.c_str() + 6)) > 0.0) {}
    else if (arg.rfind("signals=", 0) == 0 && (signals_per_file = std::atoi(arg.c_str() + 8)) > 0) {}
    else if (arg.rfind("levels=", 0) == 0) {
      levels.clear();
      for (std::size_t p = 7; p < arg.size();) {
        std::size_t const comma = arg.find(',', p);
        levels.push_back(std::stoi(arg.substr(p, comma - p)));
        p = comma == std::string::npos ? arg.size() : comma + 1;
      }
    } else {
      std::fprintf(stderr, "real_gen: bad argument %s\n", arg.c_str());
      return 2;
    }
  }
  if (submode < 0) { std::fprintf(stderr, "real_gen: speed= is required\n"); return 2; }
  kToneSpacing = double(kRate) / kSymbolSamples;

  for (auto const& s : kStations) {
    if (!vc::is_valid_callsign(s.call, nullptr)) { std::fprintf(stderr, "real_gen: bad callsign %s\n", s.call); return 1; }
  }

  // Build every message's frames with JS8's own builder for this speed.
  auto const messages = make_messages();
  std::vector<std::vector<std::pair<std::string, int>>> frames;
  std::ofstream list(out + "/messages.tsv");
  int total_frames = 0;
  for (std::size_t m = 0; m < messages.size(); ++m) {
    auto const& msg = messages[m];
    auto f = vc::build_message_frames(kStations[msg.from].call, kStations[msg.from].grid, "", msg.text,
                                      false, false, submode);
    if (f.empty()) { std::fprintf(stderr, "real_gen: no frames for message %zu: %s\n", m, msg.text.c_str()); return 1; }
    for (auto const& fr : f) {
      if (fr.first.size() != 12) { std::fprintf(stderr, "real_gen: bad frame in message %zu\n", m); return 1; }
    }
    total_frames += static_cast<int>(f.size());
    list << m << '\t' << kKinds[msg.kind] << '\t' << kStations[msg.from].call << '\t' << msg.text << '\t' << f.size() << '\n';
    frames.push_back(std::move(f));
  }

  std::ofstream truth(out + "/truth.tsv");
  double const slot_hz = 2250.0 / signals_per_file;
  int const delay_samples = static_cast<int>(std::lround(fade_delay * kRate / 1000.0));
  double const half_frame = 79.0 * kSymbolSamples / 2.0 / kRate;
  auto const& costas = protocol::costas(kCostasType);
  int file_count = 0;

  struct Placed { int msg; int frame; double freq; double dt; double drift; };
  for (int snr : levels) {
    double const amp =
        std::sqrt(2.0 * kNoiseSigma * kNoiseSigma * (2500.0 / 6000.0) * std::pow(10.0, snr / 10.0));
    // Layout: each message goes to the slot that frees up first; its frames
    // fill that slot in consecutive files.
    std::vector<int> next_free(signals_per_file, 0);
    std::vector<std::vector<Placed>> files;  // per file, per slot (msg -1 = empty)
    for (std::size_t m = 0; m < messages.size(); ++m) {
      int slot = 0;
      for (int k = 1; k < signals_per_file; ++k) if (next_free[k] < next_free[slot]) slot = k;
      double const freq = signals_per_file <= 4 ? 500.0 + slot * 450.0 + unit(rng) * 100.0
                                                : 200.0 + (slot + unit(rng)) * slot_hz;
      double dt = unit(rng) * 0.8;
      if (clock_max > 0.0) dt += (2.0 * unit(harsh_rng) - 1.0) * clock_max;
      double const drift = drift_max > 0.0 ? (2.0 * unit(harsh_rng) - 1.0) * drift_max : 0.0;
      for (std::size_t fi = 0; fi < frames[m].size(); ++fi) {
        int const file = next_free[slot] + static_cast<int>(fi);
        while (static_cast<int>(files.size()) <= file) files.emplace_back(signals_per_file, Placed{-1, 0, 0, 0, 0});
        files[file][slot] = {static_cast<int>(m), static_cast<int>(fi), freq, dt, drift};
      }
      next_free[slot] += static_cast<int>(frames[m].size());
    }

    for (std::size_t f = 0; f < files.size(); ++f) {
      char name[64];
      std::snprintf(name, sizeof name, "S%+03d_%zu.wav", snr, f);
      std::vector<double> mix(kSamples);
      for (auto& v : mix) v = noise(noise_rng);
      for (int k = 0; k < signals_per_file; ++k) {
        Placed const& p = files[f][k];
        if (p.msg < 0) continue;
        auto const& fr = frames[p.msg][p.frame];
        int tones[79];
        legacy_encode(fr.second, costas, fr.first.c_str(), tones);
        int const start = static_cast<int>(std::floor((kStartSeconds + p.dt) * kRate));
        double phase = unit(rng) * 2.0 * M_PI;
        if (fade_spread > 0.0) {
          std::vector<std::complex<double>> sent(kSamples);
          for (int sym = 0; sym < 79; ++sym) {
            double const step = 2.0 * M_PI * (p.freq + tones[sym] * kToneSpacing) / kRate;
            for (int i = 0; i < kSymbolSamples; ++i) {
              int const kk = sym * kSymbolSamples + i;
              int const n = start + kk;
              if (n >= 0 && n < kSamples) sent[n] = std::polar(amp, phase);
              phase += step;
              if (p.drift != 0.0) phase += 2.0 * M_PI * p.drift * (double(kk) / kRate - half_frame) / kRate;
            }
          }
          auto const g1 = fading_gain(fade_spread, 0.5, fade_rng);
          auto const g2 = fading_gain(fade_spread, 0.5, fade_rng);
          for (int n = 0; n < kSamples; ++n) {
            std::complex<double> v = g1[n] * sent[n];
            if (n >= delay_samples) v += g2[n] * sent[n - delay_samples];
            mix[n] += v.real();
          }
        } else {
          for (int sym = 0; sym < 79; ++sym) {
            double const step = 2.0 * M_PI * (p.freq + tones[sym] * kToneSpacing) / kRate;
            for (int i = 0; i < kSymbolSamples; ++i) {
              int const kk = sym * kSymbolSamples + i;
              int const n = start + kk;
              if (n >= 0 && n < kSamples) mix[n] += amp * std::sin(phase);
              phase += step;
              if (p.drift != 0.0) phase += 2.0 * M_PI * p.drift * (double(kk) / kRate - half_frame) / kRate;
            }
          }
        }
        truth << name << '\t' << hex(fr.first) << '\t' << snr << '\t' << p.freq << '\t' << p.dt << '\t'
              << kKinds[messages[p.msg].kind] << '\t' << p.msg << '\t' << p.frame << '\t' << frames[p.msg].size()
              << '\t' << kStations[messages[p.msg].from].call << '\n';
      }
      std::vector<std::int16_t> pcm(kSamples);
      for (int i = 0; i < kSamples; ++i) {
        pcm[i] = static_cast<std::int16_t>(std::lround(std::fmax(-32768.0, std::fmin(32767.0, mix[i]))));
      }
      write_wav(out + "/" + name, pcm);
      ++file_count;
    }
  }
  std::printf("%zu messages, %d frames per level, %zu levels, %d files\n", messages.size(), total_frames,
              levels.size(), file_count);
  return 0;
}
