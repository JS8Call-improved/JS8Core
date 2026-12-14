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
  Session(const Profile& profile, Position start, Lock lock, int list_size,
          std::uint64_t turn_id, double center_hz)
      : profile(profile),
        start(start),
        watch(start + 3 * profile.symbol_samples(480)),
        lock(lock),
        turn_id(turn_id),
        center_hz(center_hz),
        track(profile, lock),
        beam(profile, 0, list_size),
        ns(profile.symbol_samples(480)),
        grid(make_grid(profile)),
        taps(3 * ns),
        width(list_size) {}

  Position position() const { return start + static_cast<Position>(slot) * ns; }

  ReceiveEvent event(Kind kind, std::string text = {}, double score = 0.0) const {
    ReceiveEvent result{kind, profile.mode, seq, std::max<Position>(0, position() - 8) /
                            kFrontEndRate, std::move(text), lock.freq, score};
    result.turn_id = turn_id;
    result.audio_frequency_hz = center_hz + lock.freq;
    return result;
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
  std::uint64_t turn_id;
  double center_hz;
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
  std::vector<std::unique_ptr<Session>> sessions;
};

}  // namespace

class Receiver::Impl {
 public:
  Impl(Codec codec, ReceiverConfig config)
      : codec(std::move(codec)), config(config),
        front(config.sample_rate, config.center_hz) {
    if (!this->codec.valid() || config.list_size < 64 || config.list_size > 32768 ||
        config.max_sessions < 1 || config.max_sessions > 64 ||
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
    channel.sessions.push_back(std::make_unique<Session>(
        channel.profile, start, lock, config.list_size, next_turn_id++, config.center_hz));
    auto event = channel.sessions.back()->event(Kind::Sync, {}, lock.metric);
    event.seconds = (start + channel.search.reference_samples() - front.delay()) / kFrontEndRate;
    events.push_back(std::move(event));
  }

  void search(Channel& channel, Position end, bool final,
              std::vector<ReceiveEvent>& events) {
    const int history = channel.search.reference_samples() - 1;
    while (end - channel.cursor > history) {
      const Position count = std::min(end - channel.cursor - history, kSearchWindow);
      if (count < kSearchWindow && !final) break;
      const Position from = channel.cursor;
      std::vector<FrequencyExclusion> excluded;
      for (const auto& other : channels) {
        for (const auto& session : other.sessions) {
          // Only suppress an overlapping signal, not another station using
          // the same frequency after the current turn.
          if ((other.profile.mode == channel.profile.mode || session->has_check) &&
              session->position() + session->ns >= from) {
            const double radius = std::max(session->profile.baud(), channel.profile.baud());
            excluded.push_back({session->lock.freq - radius, session->lock.freq + radius});
          }
        }
      }
      for (;;) {
        std::size_t active = 0;
        for (const auto& other : channels) active += other.sessions.size();
        if (active >= static_cast<std::size_t>(config.max_sessions)) break;
        const auto lock = channel.search.scan(window(from, count + history),
                                              config.sync_threshold, excluded);
        if (!lock || lock->pos >= kSearchStride) break;
        const Position start = from + lock->pos;
        acquire(channel, start, *lock, events);
        excluded.push_back({lock->freq - channel.profile.baud(),
                            lock->freq + channel.profile.baud()});
      }
      channel.cursor += std::min(count, kSearchStride);
    }
  }

  void process(std::vector<Sample> samples, bool final,
               std::vector<ReceiveEvent>& events) {
    buffer.insert(buffer.end(), samples.begin(), samples.end());
    const Position end = base + static_cast<Position>(buffer.size());
    for (auto& channel : channels) {
      search(channel, end, final, events);
      for (auto it = channel.sessions.begin(); it != channel.sessions.end();) {
        auto* current = it->get();
        if (!current->has_check && current->seq == 0 && current->lock.metric < 22.0) {
          const int history = channel.search.reference_samples() - 1;
          while (end - current->watch > history) {
            const Position count = std::min(end - current->watch - history, kSearchWindow);
            if (count < kSearchWindow && !final) break;
            const Position from = current->watch;
            std::vector<FrequencyExclusion> excluded;
            for (const auto& other : channels) {
              for (const auto& candidate : other.sessions) {
                if (candidate.get() == current) continue;
                const double radius = std::max(candidate->profile.baud(), channel.profile.baud());
                excluded.push_back({candidate->lock.freq - radius, candidate->lock.freq + radius});
              }
            }
            auto hit = channel.search.scan(window(from, count + history),
                std::max(18.5, 1.3 * current->lock.metric), excluded);
            current->watch += std::min(count, kSearchStride);
            if (!hit || hit->pos >= kSearchStride ||
                std::abs(hit->freq - current->lock.freq) > channel.profile.baud()) {
              continue;
            }
            events.push_back(current->event(Kind::Incomplete));
            *it = std::make_unique<Session>(channel.profile, from + hit->pos, *hit,
                                            config.list_size, next_turn_id++, config.center_hz);
            current = it->get();
            auto event = current->event(Kind::Sync, {}, hit->metric);
            event.seconds = (from + hit->pos + channel.search.reference_samples() -
                             front.delay()) / kFrontEndRate;
            events.push_back(std::move(event));
            break;
          }
        }
        auto& session = *current;
        bool ended = false;
        while (session.position() + session.ns + 1 <= end && !ended) {
          const auto input = window(session.position() - 1, session.ns + 2);
          if (session.advance(input, codec, config, events)) {
            ended = session.boundary(codec, config.slow_recovery, events);
          }
        }
        if (ended) {
          it = channel.sessions.erase(it);
          continue;
        }
        if (final) {
          events.push_back(session.event(Kind::Incomplete));
          it = channel.sessions.erase(it);
          continue;
        }
        ++it;
      }
    }
    Position keep = end;
    for (const auto& channel : channels) {
      keep = std::min(keep, channel.cursor - 2);
      for (const auto& session : channel.sessions) {
        keep = std::min(keep, session->position() - 2);
        if (!session->has_check && session->seq == 0 && session->lock.metric < 22.0) {
          keep = std::min(keep, session->watch - 2);
        }
      }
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
  std::uint64_t next_turn_id = 1;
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
