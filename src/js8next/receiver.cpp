#include "js8core/js8next/receiver.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <deque>
#include <numbers>
#include <stdexcept>
#include <utility>

#include "js8core/js8next/fec.hpp"
#include "js8core/js8next/frontend.hpp"
#include "js8core/js8next/tracker.hpp"
#include "js8core/js8next/wire.hpp"
#include "js8next/detail/refine.hpp"

namespace js8core::js8next {
namespace {

using Sample = std::complex<double>;
using Position = std::int64_t;
using Kind = ReceiveEvent::Kind;
using Recovery = ReceiveEvent::Recovery;
constexpr Position kSearchStride = 640;
constexpr Position kSearchWindow = kSearchStride + 48;

double log_sum_exp(std::span<const double> values) {
  const double peak = *std::max_element(values.begin(), values.end());
  double sum = 0.0;
  for (double value : values) sum += std::exp(value - peak);
  return peak + std::log(sum);
}

struct CheckedBlock {
  std::vector<std::uint8_t> payload;
  UnpackedFrame fragment;
  std::vector<std::uint8_t> tones;
  double evidence;
  Recovery recovery = Recovery::None;
};

class Session {
 public:
  Session(const Profile& profile, Position start, Lock lock, int list_size)
      : profile(profile),
        start(start),
        watch(start + 3 * profile.symbol_samples(480)),
        lock(lock),
        track(profile, lock),
        beam(profile, 0, list_size),
        ns(profile.symbol_samples(480)),
        grid(make_grid(profile)),
        taps(3 * ns),
        width(list_size) {}

  Position position() const { return start + static_cast<Position>(slot) * ns; }

  ReceiveEvent event(Kind kind, std::string text = {}, double score = 0.0) const {
    return {kind, profile.mode, seq, std::max<Position>(0, position() - 8) /
                kFrontEndRate, std::move(text), lock.freq, score};
  }

  bool advance(std::span<const Sample> input, const Codec& codec,
               const ReceiverConfig& config, std::vector<ReceiveEvent>& events) {
    for (int tap = 0; tap < 3; ++tap) {
      std::copy_n(input.begin() + tap, ns, taps.begin() + tap * ns);
    }
    const auto row = track.step(taps, slot++);
    if (slot <= kPreambleSymbols) return false;
    const int index = (slot - kPreambleSymbols - 1) % kBlockSymbols;
    if (grid[index] < 0) {
      beam.step(row);
      if (config.previews && (has_check || lock.metric >= config.draft_threshold) &&
          beam.slots() % 2 == 0 && beam.slots() != kDataSymbols) {
        std::vector<std::uint8_t> payload;
        const int bits = beam.draft(payload);
        auto draft = codec.preview(payload, bits);
        if (draft != last_draft) {
          last_draft = draft;
          events.push_back(event(Kind::Draft, std::move(draft)));
        }
      }
    }
    return index == kBlockSymbols - 1;
  }

  std::optional<CheckedBlock> validate(
      const Codec& codec, std::vector<std::uint8_t> payload,
      std::span<const double> rows, std::uint16_t sequence,
      Recovery recovery = Recovery::None) const {
    if (payload.empty()) return std::nullopt;
    const auto encoded = block_tones(profile, sequence, payload);
    const double prior = std::log(static_cast<double>(profile.tones));
    double evidence = 0.0;
    double score_sum = 0.0;
    std::vector<std::uint8_t> tones;
    tones.reserve(kDataSymbols);
    for (int i = 0; i < kBlockSymbols; ++i) {
      if (grid[i] >= 0) continue;
      const auto row = rows.subspan(tones.size() * profile.tones, profile.tones);
      const double score = row[encoded[i]];
      evidence += score - log_sum_exp(row) + prior;
      score_sum += score;
      tones.push_back(encoded[i]);
    }
    evidence /= std::numbers::ln2;
    const double threshold = 8 * profile.payload_bytes + 10;
    if (evidence < threshold) return std::nullopt;
    if ((recovery == Recovery::Deep || recovery == Recovery::FollowingBlock) &&
        (score_sum - kDataSymbols * lock.amp * lock.amp) / std::numbers::ln2 < threshold) {
      return std::nullopt;
    }
    auto fragment = codec.unpack(payload);
    if (!fragment) return std::nullopt;
    return CheckedBlock{std::move(payload), std::move(*fragment),
                        std::move(tones), evidence, recovery};
  }

  std::optional<CheckedBlock> deep_search(const Codec& codec,
      std::span<const double> rows, std::uint16_t sequence, int multiplier,
      Recovery recovery = Recovery::Deep) const {
    if (rows.empty()) return std::nullopt;
    auto payload = slow_list(profile, sequence, std::min(width * multiplier, 524288), rows);
    if (!payload) return std::nullopt;
    return validate(codec, std::move(*payload), rows, sequence, recovery);
  }

  std::optional<CheckedBlock> decode(const Codec& codec, std::span<const double> post,
                                     const detail::Capture* capture) {
    std::vector<std::uint8_t> payload;
    if (beam.check(payload)) {
      if (auto checked = validate(codec, std::move(payload), post, seq)) return checked;
    }
    const auto alternate = track.alternative();
    int multiplier = 4;
    for (auto rows : {post, std::span(alternate)}) {
      BeamDecoder replay(profile, seq, std::min(width * multiplier, 65536));
      for (int i = 0; i < kDataSymbols; ++i) {
        replay.step(rows.subspan(i * profile.tones, profile.tones));
      }
      if (replay.check(payload)) {
        if (auto checked = validate(codec, std::move(payload), rows, seq, Recovery::Replay)) {
          return checked;
        }
      }
      multiplier = 8;
    }
    if (!capture) return std::nullopt;
    if (!has_check && lock.metric < 18.0) {
      const double noise = std::log(32.0) + lock.amp * lock.amp;
      double support = 0.0;
      for (int i = 0; i < kDataSymbols; ++i) {
        support += log_sum_exp(post.subspan(i * 32, 32)) - noise;
      }
      if (support <= 6.0) return std::nullopt;
    }
    if (auto checked = deep_search(codec, post, seq, 64)) return checked;
    if (!history.empty() && history.back().seq + 1 == seq) {
      const auto fits = detail::anchored(*capture, history);
      if (!fits.empty()) {
        if (auto checked = deep_search(codec, fits.front(), seq, 32)) return checked;
      }
      if (auto checked = deep_search(codec, detail::constant_fit(*capture, history), seq, 32)) {
        return checked;
      }
    }
    if (auto checked = deep_search(codec, alternate, seq, 32)) return checked;
    for (double shift : {0.13, -0.13}) {
      if (auto checked = deep_search(codec, detail::shifted_endpoint(*capture, shift), seq, 16)) {
        return checked;
      }
    }
    return std::nullopt;
  }

  void commit(CheckedBlock& block, std::uint16_t sequence,
              std::vector<ReceiveEvent>& events) {
    const auto& bytes = block.fragment.bytes;
    auto checked = event(Kind::Checked, std::string(bytes.begin(), bytes.end()), block.evidence);
    checked.block = sequence;
    checked.recovery = block.recovery;
    events.push_back(std::move(checked));
    if (!gap) frames.push_back(std::move(block.payload));
  }

  void forget() {
    gap = true;
    frames.clear();
    history.clear();
    pending.reset();
  }

  bool boundary(const Codec& codec, bool slow_recovery,
                std::vector<ReceiveEvent>& events) {
    const auto post = track.replay();
    std::optional<detail::Capture> capture;
    if (profile.mode == Mode::Slow && slow_recovery) capture.emplace(seq, track);
    auto checked = decode(codec, post, capture ? &*capture : nullptr);
    if (checked) {
      has_check = true;
      drops = 0;
      if (capture) {
        capture->verify(checked->tones);
        if (pending) {
          for (const auto& fit : detail::anchored(*pending, history, &*capture)) {
            auto earlier = deep_search(codec, fit, static_cast<std::uint16_t>(pending->seq),
                                       32, Recovery::FollowingBlock);
            if (!earlier || !earlier->fragment.more) continue;
            commit(*earlier, static_cast<std::uint16_t>(pending->seq), events);
            pending->verify(earlier->tones);
            history.push_back(std::move(*pending));
            pending.reset();
            break;
          }
          if (pending) forget();
        }
        history.push_back(std::move(*capture));
        while (history.size() > 3) history.pop_front();
      }
      commit(*checked, seq, events);
      if (!checked->fragment.more) {
        auto text = gap ? std::nullopt : codec.join(frames);
        events.push_back(text ? event(Kind::Message, std::move(*text))
                              : event(Kind::Incomplete));
        return true;
      }
    } else {
      ++drops;
      if (capture && !gap && drops == 1) pending = std::move(capture);
      else forget();
      events.push_back(event(Kind::Erasure));
    }
    if (drops >= 2 || seq == 65535) {
      events.push_back(event(Kind::Incomplete));
      return true;
    }
    track.next_block(checked ? std::span<const std::uint8_t>(checked->tones)
                             : std::span<const std::uint8_t>{});
    beam = BeamDecoder(profile, ++seq, width);
    last_draft.clear();
    return false;
  }

  const Profile& profile;
  Position start;
  Position watch;
  Lock lock;
  Track track;
  BeamDecoder beam;
  int ns;
  std::uint16_t seq = 0;
  int drops = 0;
  bool has_check = false;

 private:
  std::array<int, kBlockSymbols> grid;
  std::vector<Sample> taps;
  int width;
  int slot = 0;
  bool gap = false;
  std::string last_draft;
  std::vector<std::vector<std::uint8_t>> frames;
  std::deque<detail::Capture> history;
  std::optional<detail::Capture> pending;
};

struct Channel {
  Channel(const Profile& profile, double span, double factor)
      : profile(profile), search(profile, span, factor) {}
  const Profile& profile;
  Search search;
  Position cursor = 1;
  std::optional<Session> session;
};

}  // namespace

class Receiver::Impl {
 public:
  Impl(Codec codec, ReceiverConfig config)
      : codec(std::move(codec)), config(config),
        front(config.sample_rate, config.center_hz) {
    if (!this->codec.valid() || config.list_size < 64 || config.list_size > 32768 ||
        !std::isfinite(config.sync_threshold) || config.sync_threshold <= 0.0 ||
        !std::isfinite(config.draft_threshold) || config.draft_threshold <= 0.0) {
      throw std::invalid_argument("Invalid JS8Next receiver configuration");
    }
    for (const Profile* profile : {&kNormal, &kSlow}) {
      if (!config.mode || *config.mode == profile->mode) {
        channels.emplace_back(*profile, config.search_span_hz, front.factor());
      }
    }
    if (channels.empty()) throw std::invalid_argument("Invalid JS8Next mode");
  }

  std::span<const Sample> window(Position pos, Position size) const {
    return std::span(buffer).subspan(pos - base, size);
  }

  void acquire(Channel& channel, Position start, Lock lock,
               std::vector<ReceiveEvent>& events) {
    channel.session.emplace(channel.profile, start, lock, config.list_size);
    channel.cursor = start + channel.search.reference_samples();
    auto event = channel.session->event(Kind::Sync, {}, lock.metric);
    event.seconds = (channel.cursor - front.delay()) / kFrontEndRate;
    events.push_back(std::move(event));
  }

  bool search(Channel& channel, Position& cursor, Position end, bool final,
              double threshold, std::vector<ReceiveEvent>& events) {
    const int history = channel.search.reference_samples() - 1;
    while (end - cursor > history) {
      const Position count = std::min(end - cursor - history, kSearchWindow);
      if (count < kSearchWindow && !final) break;
      const Position from = cursor;
      const auto lock = channel.search.scan(window(from, count + history), threshold);
      cursor += std::min(count, kSearchStride);
      if (lock && lock->pos < kSearchStride) {
        if (channel.session) events.push_back(channel.session->event(Kind::Incomplete));
        acquire(channel, from + lock->pos, *lock, events);
        return true;
      }
    }
    return false;
  }

  void process(std::vector<Sample> samples, bool final,
               std::vector<ReceiveEvent>& events) {
    buffer.insert(buffer.end(), samples.begin(), samples.end());
    const Position end = base + static_cast<Position>(buffer.size());
    for (auto& channel : channels) {
      for (;;) {
        if (!channel.session &&
            !search(channel, channel.cursor, end, final, config.sync_threshold, events)) break;
        auto& session = *channel.session;
        if (!session.has_check && session.seq == 0 && session.lock.metric < 22.0 &&
            search(channel, session.watch, end, final,
                   std::max(18.5, 1.3 * session.lock.metric), events)) continue;
        bool ended = false;
        while (session.position() + session.ns + 1 <= end && !ended) {
          const auto input = window(session.position() - 1, session.ns + 2);
          if (session.advance(input, codec, config, events)) {
            ended = session.boundary(codec, config.slow_recovery, events);
          }
        }
        if (session.has_check) {
          for (auto& other : channels) {
            if (&other == &channel) continue;
            if (other.session && !other.session->has_check &&
                other.session->start < session.position() &&
                other.session->position() >= session.start) {
              events.push_back(other.session->event(Kind::Incomplete));
              other.session.reset();
            }
            if (!other.session) other.cursor = std::max(other.cursor, session.position() - 2);
          }
        }
        if (ended) {
          const int overlap = session.drops >= 2 ? 215 * session.ns : 2;
          channel.cursor = std::max({channel.cursor, base + 1, session.position() - overlap});
          channel.session.reset();
          continue;
        }
        if (final) {
          const Position rewind = session.position() -
              (kBlockSymbols * session.drops + (session.track.slots() - kPreambleSymbols)) *
                  session.ns;
          const bool retry = session.drops != 0;
          events.push_back(session.event(Kind::Incomplete));
          channel.session.reset();
          if (retry) {
            channel.cursor = std::max({channel.cursor, base + 1, rewind});
            continue;
          }
        }
        break;
      }
    }
    Position keep = end;
    for (const auto& channel : channels) {
      const Position needed = channel.session
          ? std::max(channel.session->start,
                     channel.session->position() - 216 * channel.session->ns)
          : channel.cursor;
      keep = std::min(keep, needed - 2);
    }
    if (keep > base) {
      buffer.erase(buffer.begin(), buffer.begin() + (keep - base));
      base = keep;
    }
  }

  Codec codec;
  ReceiverConfig config;
  FrontEnd front;
  std::vector<Channel> channels;
  std::vector<Sample> buffer;
  Position base = 0;
  bool finished = false;
};

Receiver::Receiver(Codec codec, ReceiverConfig config)
    : impl_(std::make_unique<Impl>(std::move(codec), config)) {}
Receiver::~Receiver() = default;
Receiver::Receiver(Receiver&&) noexcept = default;
Receiver& Receiver::operator=(Receiver&&) noexcept = default;

std::vector<ReceiveEvent> Receiver::feed(std::span<const float> mono) {
  if (!impl_ || impl_->finished) throw std::logic_error("JS8Next receiver already finished");
  if (std::any_of(mono.begin(), mono.end(), [](float value) { return !std::isfinite(value); })) {
    throw std::invalid_argument("JS8Next receiver needs finite mono samples");
  }
  std::vector<ReceiveEvent> events;
  while (!mono.empty()) {
    const auto count = std::min(mono.size(), static_cast<std::size_t>(impl_->config.sample_rate / 2));
    impl_->process(impl_->front.process(mono.first(count)), false, events);
    mono = mono.subspan(count);
  }
  return events;
}

std::vector<ReceiveEvent> Receiver::finish() {
  if (!impl_ || impl_->finished) return {};
  impl_->finished = true;
  std::vector<ReceiveEvent> events;
  const std::vector<float> padding((impl_->front.delay() + 3) * impl_->front.decimation());
  impl_->process(impl_->front.process(padding), true, events);
  return events;
}

}  // namespace js8core::js8next
