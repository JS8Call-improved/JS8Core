#include "js8core/js16_120/receiver.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <deque>
#include <iterator>
#include <numbers>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "js8core/js16_120/fec.hpp"
#include "js8core/js16_120/frontend.hpp"
#include "js8core/js16_120/tracker.hpp"
#include "js8core/js16_120/wire.hpp"
#include "js16_120/detail/refine.hpp"

namespace js8core::js16_120 {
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

std::size_t common_prefix(std::string_view left, std::string_view right) {
  return std::mismatch(left.begin(), left.end(), right.begin(), right.end()).first -
         left.begin();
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
    return {kind, profile.mode, seq, std::max<Position>(0, position() - 8) /
                kFrontEndRate, std::move(text), lock.freq, score, Recovery::None,
            turn_id, center_hz + lock.freq, lock.snr_db};
  }

  void announce(std::vector<ReceiveEvent>& events) {
    if (announced) return;
    announced = true;
    auto sync = event(Kind::Sync, {}, lock.metric);
    sync.block = 0;
    sync.seconds = (start + kPreambleSymbols * ns - 8) / kFrontEndRate;
    events.push_back(std::move(sync));
  }

  void retire(std::vector<ReceiveEvent>& events) const {
    if (announced) events.push_back(event(Kind::Incomplete));
  }

  bool watches_for_replacement() const {
    return !announced && seq == 0 && lock.metric < 22.0;
  }

  bool unsupported() const {
    // A wideband noise peak gets a full CRC attempt, but does not occupy a
    // slot for a second block without any pilot support.
    return !announced && lock.metric < 18.5 && supporting_pilots == 0;
  }

  bool advance(std::span<const Sample> input, const Codec& codec,
               const ReceiverConfig& config, std::vector<ReceiveEvent>& events) {
    for (int tap = 0; tap < 3; ++tap) {
      std::copy_n(input.begin() + tap, ns, taps.begin() + tap * ns);
    }
    const auto row = track.step(taps, slot++);
    if (slot <= kPreambleSymbols) return false;
    const int index = (slot - kPreambleSymbols - 1) % kBlockSymbols;
    const int pilot = grid[index];
    if (pilot >= 0) {
      // Track::step returns predictions made before observing this pilot.
      const double evidence = row[pilot] - log_sum_exp(row) + std::log(profile.tones);
      ++pilots_seen;
      if (evidence >= 0.4) ++supporting_pilots;
      pilot_evidence += evidence;
      if (pilot_confirmed()) announce(events);
      else update_draft({}, events);
      return false;
    }
    beam.step(row);
    if (config.previews && pilot_confirmed() &&
        (has_check || lock.metric >= config.draft_threshold) &&
        beam.slots() % 2 == 0 && beam.slots() != kDataSymbols) {
      std::vector<std::uint8_t> payload;
      const int bits = beam.draft(payload);
      update_draft(codec.preview(payload, bits), events);
    }
    return index == kBlockSymbols - 1;
  }

  bool pilot_confirmed() const {
    // Require repeat support for a marginal preamble. A strong preamble or
    // immediately preceding checked block can use the first pilot when it
    // clearly wins. An erasure resets that shortcut.
    const bool strong_preamble = seq == 0 && lock.metric >= 28.0;
    const bool strong_reference = strong_preamble || (has_check && drops == 0);
    if (pilots_seen == 1 && strong_reference) {
      return pilot_evidence >= (strong_preamble ? 0.75 : 2.0);
    }
    return supporting_pilots >= 2 && pilot_evidence >= (strong_reference ? 2.25 : 3.5);
  }

  void update_draft(std::string next, std::vector<ReceiveEvent>& events) {
    const auto retained = common_prefix(last_draft, next);
    if (retained < last_draft.size()) {
      last_draft.resize(retained);
      events.push_back(event(Kind::Draft, last_draft));
    } else {
      const auto stable = common_prefix(candidate_draft, next);
      if (stable >= 3 && stable > retained) {
        last_draft = next.substr(0, stable);
        events.push_back(event(Kind::Draft, last_draft));
      }
    }
    candidate_draft = std::move(next);
  }

  std::optional<CheckedBlock> validate(
      const Codec& codec, std::vector<std::uint8_t> payload,
      std::span<const double> rows, std::uint16_t sequence,
      Recovery recovery = Recovery::None, int evidence_margin_bits = 10) const {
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
    const double threshold = 8 * profile.payload_bytes + evidence_margin_bits;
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
    auto payload = js32_120_list(profile, sequence, std::min(width * multiplier, 524288), rows);
    if (!payload) return std::nullopt;
    return validate(codec, std::move(*payload), rows, sequence, recovery);
  }

  std::optional<CheckedBlock> search_frame_boundaries(
      const Codec& codec, std::span<const double> rows) const {
    constexpr int kPayloadSlots = kJs32_120.payload_symbols();
    constexpr int kTones = kJs32_120.tones;
    constexpr int kCrcSlots = kDataSymbols - kPayloadSlots;
    std::array<int, kCrcSlots> crc_slots{};
    std::array<double, kCrcSlots> crc_baselines{};
    for (int slot = 0, index = 0; slot < kBlockSymbols; ++slot) {
      if (grid[slot] >= 0) continue;
      if (index >= kPayloadSlots) {
        crc_slots[index - kPayloadSlots] = slot;
        crc_baselines[index - kPayloadSlots] =
            log_sum_exp(rows.subspan(index * kTones, kTones)) - std::log(kTones);
      }
      ++index;
    }

    // If the arithmetic prefix already identifies the message fragment, its
    // endpoints give candidate payloads even if later bits fell out of the beam.
    BeamDecoder replay(profile, seq, width);
    std::set<std::vector<std::uint8_t>> tried;
    std::optional<CheckedBlock> best;
    for (int i = 0, bits = 0; i < kPayloadSlots; ++i) {
      replay.step(rows.subspan(i * kTones, kTones));
      bits += profile.width(i);
      if (i < 15 || (i + 1) % 4 != 0) continue;
      for (const auto& draft : replay.strongest_payloads()) {
        for (auto& candidate : codec.frame_boundaries(draft, bits)) {
          if (!tried.insert(candidate).second) continue;
          const auto encoded = block_tones(profile, seq, candidate);
          double crc_evidence = 0.0;
          for (int i = 0; i < kCrcSlots; ++i) {
            const int tone = encoded[crc_slots[i]];
            crc_evidence += rows[(kPayloadSlots + i) * kTones + tone] -
                            crc_baselines[i];
          }
          if (crc_evidence < 20 * std::numbers::ln2) continue;
          // This narrower search uses only the payload observations to
          // propose candidates and has already checked the CRC evidence.
          auto checked =
              validate(codec, std::move(candidate), rows, seq, Recovery::Deep, 0);
          if (checked && (!best || checked->evidence > best->evidence)) {
            best = std::move(checked);
          }
        }
      }
    }
    return best;
  }

  std::optional<CheckedBlock> decode(const Codec& codec, std::span<const double> post,
                                     const detail::Capture* capture) {
    std::vector<std::uint8_t> payload;
    if (beam.check(payload)) {
      if (auto checked = validate(codec, std::move(payload), post, seq)) return checked;
    }
    const auto try_replay = [&](std::span<const double> rows, int multiplier)
        -> std::optional<CheckedBlock> {
      BeamDecoder replay(profile, seq, std::min(width * multiplier, 65536));
      for (int i = 0; i < kDataSymbols; ++i) {
        replay.step(rows.subspan(i * profile.tones, profile.tones));
      }
      if (replay.check(payload)) {
        if (auto checked = validate(codec, std::move(payload), rows, seq, Recovery::Replay)) {
          return checked;
        }
      }
      return std::nullopt;
    };
    if (auto checked = try_replay(post, 4)) return checked;
    const auto alternate = track.alternative();
    if (auto checked = try_replay(alternate, 8)) return checked;
    if (!capture) return std::nullopt;
    if (!has_check && lock.metric < 18.0) {
      const double noise = std::log(32.0) + lock.amp * lock.amp;
      double support = 0.0;
      for (int i = 0; i < kDataSymbols; ++i) {
        support += log_sum_exp(post.subspan(i * 32, 32)) - noise;
      }
      if (support <= 6.0) return std::nullopt;
    }
    if (auto checked = search_frame_boundaries(codec, post)) return checked;
    if (auto checked = search_frame_boundaries(codec, alternate)) return checked;
    if (auto checked = deep_search(codec, post, seq, 64)) return checked;

    // A secondary channel fit can improve the search, but it should not be
    // the only fit with enough evidence for the resulting codeword.
    const auto search_secondary = [&](std::span<const double> fit, int multiplier) {
      auto checked = deep_search(codec, fit, seq, multiplier);
      if (!checked) return checked;
      if (validate(codec, checked->payload, post, seq, Recovery::Deep, 0) ||
          (fit.data() != alternate.data() &&
           validate(codec, checked->payload, alternate, seq, Recovery::Deep, 0))) {
        return checked;
      }
      return std::optional<CheckedBlock>{};
    };
    for (const auto& fit : detail::anchored(*capture, history)) {
      if (auto checked = search_secondary(fit, 32)) return checked;
    }
    if (auto checked = search_secondary(detail::constant_fit(*capture, history), 32)) {
      return checked;
    }
    if (auto checked = search_secondary(alternate, 32)) return checked;
    for (double shift : {0.13, -0.13, 0.26, -0.26}) {
      if (auto checked = search_secondary(detail::shifted_endpoint(*capture, shift), 16)) {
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

  bool boundary(const Codec& codec, bool js32_120_recovery, bool passband,
                std::vector<ReceiveEvent>& events) {
    const auto post = track.replay();
    std::optional<detail::Capture> capture;
    if (profile.mode == Mode::Js32_120 && js32_120_recovery) capture.emplace(seq, track);
    auto checked = decode(codec, post, capture ? &*capture : nullptr);
    if (checked) {
      announce(events);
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
      if (passband && unsupported()) return true;
      ++drops;
      if (capture && !gap && drops == 1) pending = std::move(capture);
      else forget();
      if (announced) events.push_back(event(Kind::Erasure));
    }
    if (drops >= 2 || seq == 65535) {
      retire(events);
      return true;
    }
    track.next_block(checked ? std::span<const std::uint8_t>(checked->tones)
                             : std::span<const std::uint8_t>{});
    beam = BeamDecoder(profile, ++seq, width);
    last_draft.clear();
    candidate_draft.clear();
    pilots_seen = 0;
    supporting_pilots = 0;
    pilot_evidence = 0;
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
  bool announced = false;
  int pilots_seen = 0;
  int supporting_pilots = 0;
  double pilot_evidence = 0;
  std::string last_draft;
  std::string candidate_draft;
  std::vector<std::vector<std::uint8_t>> frames;
  std::deque<detail::Capture> history;
  std::optional<detail::Capture> pending;
};

struct Channel {
  Channel(const Profile& profile, double span, double factor)
      : profile(profile), search(profile, span, factor) {}
  const Profile& profile;
  Search search;
  Search::CoarseOverlap coarse_overlap;
  Position cursor = 1;
  std::vector<std::unique_ptr<Session>> sessions;
};

}  // namespace

class Receiver::Impl {
 public:
  Impl(Codec codec, ReceiverConfig config)
      : codec(std::move(codec)), config(config),
        front(config.sample_rate, config.band ? config.sample_rate / 4.0 : config.center_hz),
        wide(config.band.has_value()) {
    if (!this->codec.valid() || config.list_size < 64 || config.list_size > 32768 ||
        (config.mode && *config.mode != Mode::Js16_120 && *config.mode != Mode::Js32_120) ||
        config.max_sessions < 1 || config.max_sessions > 64 ||
        config.max_provisional_sessions < 1 || config.max_provisional_sessions > 64 ||
        !std::isfinite(config.sync_threshold) || config.sync_threshold <= 0.0 ||
        !std::isfinite(config.draft_threshold) || config.draft_threshold <= 0.0) {
      throw std::invalid_argument("Invalid JS16 120 receiver configuration");
    }
    if (wide) {
      set_band(*config.band, config.center_hz);
      return;
    }
    for (const Profile* profile : {&kJs16_120, &kJs32_120}) {
      if (!config.mode || *config.mode == profile->mode) {
        channels.emplace_back(*profile, config.search_span_hz, front.factor());
      }
    }
  }

  void set_band(ReceiveBand band, double marker) {
    if (!wide || !std::isfinite(band.lower_hz) || !std::isfinite(band.upper_hz) ||
        band.lower_hz > band.upper_hz || !std::isfinite(marker)) {
      throw std::invalid_argument("Invalid JS16 120 receive band");
    }
    config.center_hz = marker;
    if (band.lower_hz == config.band->lower_hz && band.upper_hz == config.band->upper_hz &&
        initialized_band) return;

    constexpr double step = 180.0;
    const double minimum = 60.0;
    const double nyquist = config.sample_rate / 2.0;
    const double lower = std::max(band.lower_hz, minimum);
    const double upper = std::min(band.upper_hz, nyquist - minimum);
    std::vector<std::unique_ptr<Impl>> updated;
    for (double edge = minimum; edge <= upper; edge += step) {
      const double right = std::min(edge + step, nyquist - minimum);
      if (right < lower) continue;
      const double center = std::clamp(edge + step / 2, 201.0, nyquist - 201.0);
      const auto old = std::find_if(tiles.begin(), tiles.end(), [edge](const auto& tile) {
        return tile && tile->tile_edge == edge;
      });
      std::unique_ptr<Impl> tile;
      if (old != tiles.end()) {
        tile = std::move(*old);
      } else {
        auto local = config;
        local.band.reset();
        local.center_hz = center;
        local.search_span_hz = std::min(150.0, std::max(center - edge, right - center) + 2.0);
        tile = std::make_unique<Impl>(codec, local);
        tile->parent = this;
        tile->tile_edge = edge;
        tile->time_offset = static_cast<double>(samples_received) / config.sample_rate;
      }
      const bool include_right = right >= upper;
      tile->owned = ReceiveBand{std::max(edge, lower),
                               include_right ? upper : std::nextafter(right, edge)};
      for (auto& channel : tile->channels) {
        std::erase_if(channel.sessions, [&](const auto& session) {
          if (tile->owns(center + session->lock.freq)) return false;
          session->retire(tile->retired_events);
          return true;
        });
      }
      updated.push_back(std::move(tile));
      if (include_right) break;
    }
    for (auto& tile : tiles) {
      if (!tile) continue;
      for (auto& channel : tile->channels) {
        for (const auto& session : channel.sessions) {
          session->retire(tile->retired_events);
        }
      }
      for (auto& event : tile->retired_events) publish(*tile, std::move(event), retired_events);
    }
    tiles = std::move(updated);
    config.band = band;
    initialized_band = true;
  }

  void publish(Impl& tile, ReceiveEvent event, std::vector<ReceiveEvent>& events) {
    if (event.kind == Kind::Sync) tile.turn_ids[event.turn_id] = next_turn_id++;
    const auto id = tile.turn_ids.find(event.turn_id);
    if (id == tile.turn_ids.end()) return;
    event.turn_id = id->second;
    if (event.kind == Kind::Message || event.kind == Kind::Incomplete) tile.turn_ids.erase(id);
    event.seconds += tile.time_offset;
    event.frequency_offset_hz = event.audio_frequency_hz - config.center_hz;
    events.push_back(std::move(event));
  }

  bool owns(double frequency) const {
    return !owned || (frequency >= owned->lower_hz && frequency <= owned->upper_hz);
  }

  std::vector<FrequencyExclusion> band_exclusions(const Search& search) const {
    if (!owned) return {};
    // Retain a coarse FFT bin on either side so the frequency refinement can
    // recover signals whose centers are just inside the tile.
    const double guard = search.bin_hz();
    return {{-config.search_span_hz - 1, owned->lower_hz - config.center_hz - guard},
            {owned->upper_hz - config.center_hz + guard, config.search_span_hz + 1}};
  }

  void feed(std::span<const float> samples, bool final, std::vector<ReceiveEvent>& events) {
    if (!wide) {
      process(front.process(samples), final, events);
      events.insert(events.end(), std::make_move_iterator(retired_events.begin()),
                    std::make_move_iterator(retired_events.end()));
      retired_events.clear();
      return;
    }
    events.insert(events.end(), std::make_move_iterator(retired_events.begin()),
                  std::make_move_iterator(retired_events.end()));
    retired_events.clear();
    for (auto& tile : tiles) {
      std::vector<ReceiveEvent> received;
      tile->feed(samples, final, received);
      for (auto& event : received) publish(*tile, std::move(event), events);
    }
    samples_received += samples.size();
  }

  std::span<const Sample> window(Position pos, Position size) const {
    return std::span(buffer).subspan(pos - base, size);
  }

  void acquire(Channel& channel, Position start, Lock lock) {
    if (parent && !parent->reserve_session(*this, channel.profile.mode,
          config.center_hz + lock.freq, start / kFrontEndRate + time_offset, lock.metric)) {
      return;
    }
    channel.sessions.push_back(std::make_unique<Session>(
        channel.profile, start, lock, config.list_size, next_turn_id++, config.center_hz));
  }

  bool reserve_session(const Impl& source, Mode mode, double frequency, double start,
                       double score) {
    std::size_t count = 0;
    int provisional = 0;
    Impl* owner = nullptr;
    Channel* weakest_channel = nullptr;
    std::size_t weakest_index = 0;
    double weakest_score = score / 1.3;
    for (auto& tile : tiles) {
      for (auto& channel : tile->channels) {
        count += channel.sessions.size();
        for (std::size_t i = 0; i < channel.sessions.size(); ++i) {
          const auto& session = *channel.sessions[i];
          if (!session.has_check) ++provisional;
          // The neighboring filters can estimate slightly different centers
          // for a signal right on a tile boundary.
          if (tile.get() != &source && channel.profile.mode == mode &&
              std::abs(session.start / kFrontEndRate + tile->time_offset - start) < 0.02 &&
              std::abs(tile->config.center_hz + session.lock.freq - frequency) < 0.5) {
            return false;
          }
          if (!session.has_check && session.lock.metric < weakest_score) {
            weakest_score = session.lock.metric;
            owner = tile.get();
            weakest_channel = &channel;
            weakest_index = i;
          }
        }
      }
    }
    if (count < static_cast<std::size_t>(config.max_sessions) &&
        provisional < config.max_provisional_sessions) return true;
    if (!weakest_channel) return false;
    auto& sessions = weakest_channel->sessions;
    sessions[weakest_index]->retire(owner->retired_events);
    sessions.erase(sessions.begin() + weakest_index);
    return true;
  }

  void search(Channel& channel, Position end, bool final) {
    const int history = channel.search.reference_samples() - 1;
    while (end - channel.cursor > history) {
      const Position count = std::min(end - channel.cursor - history, kSearchWindow);
      if (count < kSearchWindow && !final) break;
      const Position from = channel.cursor;
      auto excluded = band_exclusions(channel.search);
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
      std::optional<Search::Window> prepared;
      for (;;) {
        std::size_t active = 0;
        for (const auto& other : channels) active += other.sessions.size();
        if (!parent && active >= static_cast<std::size_t>(config.max_sessions)) break;
        if (!prepared) {
          prepared.emplace(channel.search.prepare(window(from, count + history),
              config.sync_threshold, channel.coarse_overlap, from,
              static_cast<int>(std::min(count, kSearchStride))));
        }
        const auto lock = prepared->scan(excluded);
        if (!lock || lock->pos >= kSearchStride) break;
        const Position start = from + lock->pos;
        if (owns(config.center_hz + lock->freq)) acquire(channel, start, *lock);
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
      search(channel, end, final);
      for (auto it = channel.sessions.begin(); it != channel.sessions.end();) {
        auto* current = it->get();
        if (current->watches_for_replacement()) {
          const int history = channel.search.reference_samples() - 1;
          while (end - current->watch > history) {
            const Position count = std::min(end - current->watch - history, kSearchWindow);
            if (count < kSearchWindow && !final) break;
            const Position from = current->watch;
            auto excluded = band_exclusions(channel.search);
            const double radius = channel.profile.baud();
            const double outside = config.search_span_hz + 1;
            excluded.push_back({-outside, current->lock.freq - radius});
            excluded.push_back({current->lock.freq + radius, outside});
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
                !owns(config.center_hz + hit->freq) ||
                std::abs(hit->freq - current->lock.freq) > channel.profile.baud()) {
              continue;
            }
            current->retire(events);
            *it = std::make_unique<Session>(channel.profile, from + hit->pos, *hit,
                                            config.list_size, next_turn_id++, config.center_hz);
            current = it->get();
            break;
          }
        }
        auto& session = *current;
        bool ended = false;
        while (session.position() + session.ns + 1 <= end && !ended) {
          const auto input = window(session.position() - 1, session.ns + 2);
          if (session.advance(input, codec, config, events)) {
            ended = session.boundary(codec, config.js32_120_recovery, parent != nullptr, events);
          }
        }
        if (ended) {
          it = channel.sessions.erase(it);
          continue;
        }
        if (final) {
          session.retire(events);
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
        if (session->watches_for_replacement()) {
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
  bool wide;
  bool initialized_band = false;
  std::optional<ReceiveBand> owned;
  double tile_edge = 0;
  double time_offset = 0;
  std::uint64_t samples_received = 0;
  std::vector<std::unique_ptr<Impl>> tiles;
  std::unordered_map<std::uint64_t, std::uint64_t> turn_ids;
  Impl* parent = nullptr;
  std::vector<ReceiveEvent> retired_events;
};

Receiver::Receiver(Codec codec, ReceiverConfig config)
    : impl_(std::make_unique<Impl>(std::move(codec), config)) {}
Receiver::~Receiver() = default;
Receiver::Receiver(Receiver&&) noexcept = default;
Receiver& Receiver::operator=(Receiver&&) noexcept = default;

void Receiver::set_band(ReceiveBand band, double marker_hz) {
  if (!impl_ || impl_->finished) throw std::logic_error("JS16 120 receiver already finished");
  impl_->set_band(band, marker_hz);
}

std::vector<ReceiveEvent> Receiver::feed(std::span<const float> mono) {
  if (!impl_ || impl_->finished) throw std::logic_error("JS16 120 receiver already finished");
  if (std::any_of(mono.begin(), mono.end(), [](float value) { return !std::isfinite(value); })) {
    throw std::invalid_argument("JS16 120 receiver needs finite mono samples");
  }
  std::vector<ReceiveEvent> events;
  while (!mono.empty()) {
    const auto count = std::min(mono.size(), static_cast<std::size_t>(impl_->config.sample_rate / 2));
    impl_->feed(mono.first(count), false, events);
    mono = mono.subspan(count);
  }
  return events;
}

std::vector<ReceiveEvent> Receiver::finish() {
  if (!impl_ || impl_->finished) return {};
  impl_->finished = true;
  std::vector<ReceiveEvent> events;
  const std::vector<float> padding((impl_->front.delay() + 3) * impl_->front.decimation());
  impl_->feed(padding, true, events);
  return events;
}

}  // namespace js8core::js16_120
