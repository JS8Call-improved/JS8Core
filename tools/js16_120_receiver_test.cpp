#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "js8core/engine.hpp"
#include "js8core/js16_120/modulator.hpp"
#include "js8core/js16_120/receiver.hpp"
#include "js8core/js16_120/wire.hpp"
#include "js8core/protocol/submode.hpp"
#include "vectors.inc"

using namespace js8core::js16_120;

namespace {

bool rejects_legacy_turn(const Codec& codec, const Profile& p) {
  const bool js16 = p.mode == Mode::Js16_120;
  const auto& preamble = js16 ? testdata::kJs16_120LegacyPreamble
                             : testdata::kJs32_120LegacyPreamble;
  const auto& slots = js16 ? testdata::kJs16_120LegacySlots
                          : testdata::kJs32_120LegacySlots;
  std::vector<int> tones(std::begin(preamble), std::end(preamble));
  tones.insert(tones.end(), std::begin(slots), std::end(slots));
  auto audio = waveform(p, tones);
  audio.resize(audio.size() + 12000);
  ReceiverConfig config;
  config.mode = p.mode;
  Receiver receiver(codec, config);
  const auto has_text = [](const std::vector<ReceiveEvent>& events) {
    return std::any_of(events.begin(), events.end(), [](const ReceiveEvent& event) {
      using Kind = ReceiveEvent::Kind;
      return event.kind == Kind::Draft || event.kind == Kind::Checked ||
             event.kind == Kind::Message;
    });
  };
  return !has_text(receiver.feed(audio)) && !has_text(receiver.finish());
}

class PullOutput : public js8core::AudioOutput {
 public:
  bool start(const js8core::AudioStreamParams&, js8core::AudioOutputFill callback,
             js8core::AudioErrorHandler) override {
    fill = std::move(callback);
    return true;
  }
  void stop() override { fill = {}; }
  js8core::AudioOutputFill fill;
};

bool engine_loopback(const std::string& text) {
  using namespace js8core;
  PullOutput output;
  EngineConfig config;
  config.tx_output_rate_hz = 12000;
  config.decode_execution = DecodeExecutionMode::Legacy;
  config.js16_120_model_path = JS16_120_MODEL_FILE;
  config.js16_120_receive.emplace();
  config.js16_120_receive->mode = js16_120::Mode::Js16_120;
  std::mutex mutex;
  std::condition_variable cv;
  std::optional<std::string> message;
  std::optional<events::Js880Decoded> fast_burst;
  EngineCallbacks callbacks;
  callbacks.on_event = [&](const events::Variant& event) {
    const auto* received = std::get_if<ReceiveEvent>(&event);
    if (received && received->kind == ReceiveEvent::Kind::Message) {
      std::lock_guard lock(mutex);
      if (std::abs(received->audio_frequency_hz - 2310.0) < 0.1) {
        message = received->text;
      }
      cv.notify_one();
    }
    if (const auto* fast = std::get_if<events::Js880Decoded>(&event); fast && fast->is_final) {
      std::lock_guard lock(mutex);
      fast_burst = *fast;
      cv.notify_one();
    }
  };
  EngineDependencies deps;
  deps.audio_out = &output;
  auto engine = make_engine(config, std::move(callbacks), deps);
  if (!engine->start()) return false;
  engine->set_submodes(0);
  engine->set_rx_search(200, 2500, 900);
  const std::vector<std::uint8_t> fast_payload{'F', 'A', 'S', 'T', ' ', 'F', 'S', 'K'};
  constexpr double fast_hz = 2900.0;
  // Replace a queued fast-FSK burst before pulling any samples. Playback
  // must start with the JS16 turn, not the old modem's RSID.
  if (!engine->transmit_js8_160(fast_payload, fast_hz)) return false;
  if (!engine->transmit_js16_120({text, js16_120::Mode::Js16_120, 2310.0, 0.05})) return false;
  AudioFormat format;
  format.sample_rate = 12000;
  format.channels = 1;
  format.sample_type = SampleType::Int16;
  std::vector<std::int16_t> samples(240000);
  AudioOutputBuffer buffer{std::as_writable_bytes(std::span(samples)), format, {}};
  if (output.fill(buffer) != buffer.data.size() ||
      !std::all_of(samples.begin(), samples.begin() + 600, [](auto sample) { return sample == 0; })) {
    return false;
  }
  engine->stop_transmit();
  if (!engine->submit_capture({std::as_bytes(std::span(samples)), format, {}})) return false;
  {
    std::unique_lock lock(mutex);
    // This checks the full passband through the worker, not real-time speed.
    if (!cv.wait_for(lock, std::chrono::seconds(60), [&] { return message.has_value(); }) ||
        *message != text) {
      return false;
    }
  }

  engine->set_submodes(protocol::kSubmodeMaskJs880);
  engine->set_js8_80_frequency(fast_hz);
  if (!engine->transmit_js16_120({text, js16_120::Mode::Js32_120, 2310.0})) return false;
  // The upstream RSID acquisition window expects some pre-burst capture.
  constexpr double fast_delay = 0.1;
  for (bool is_160 : {false, true}) {
    const bool started = is_160 ? engine->transmit_js8_160(fast_payload, fast_hz, fast_delay)
                               : engine->transmit_js8_80(fast_payload, fast_hz, fast_delay);
    if (!started || output.fill(buffer) != buffer.data.size()) return false;
    engine->stop_transmit();
    if (!engine->submit_capture({std::as_bytes(std::span(samples)), format, {}})) return false;
    std::unique_lock lock(mutex);
    if (!cv.wait_for(lock, std::chrono::seconds(60), [&] { return fast_burst.has_value(); }) ||
        fast_burst->payload != fast_payload || fast_burst->is_160 != is_160) {
      std::fprintf(stderr, "JS8-%d engine loopback payload or mode mismatch\n", is_160 ? 160 : 80);
      return false;
    }
    fast_burst.reset();
  }
  return true;
}

bool js32_120_gap(const Codec& codec) {
  const auto payloads = codec.pack("73 Café 📻", kJs32_120.payload_bytes);
  if (payloads.size() != 2) return false;
  std::vector<int> tones(kJs32_120.preamble.begin(), kJs32_120.preamble.end());
  for (std::size_t i = 0; i < payloads.size(); ++i) {
    const auto block = block_tones(kJs32_120, static_cast<std::uint16_t>(i), payloads[i]);
    tones.insert(tones.end(), block.begin(), block.end());
  }
  auto audio = waveform(kJs32_120, tones);
  const int ns = kJs32_120.symbol_samples(12000);
  std::fill_n(audio.begin() + kPreambleSymbols * ns, kBlockSymbols * ns, 0.0f);
  ReceiverConfig config;
  config.mode = Mode::Js32_120;
  config.list_size = 128;
  Receiver receiver(codec, config);
  auto events = receiver.feed(audio);
  auto tail = receiver.finish();
  events.insert(events.end(), tail.begin(), tail.end());
  bool checked = false;
  bool incomplete = false;
  for (const auto& event : events) {
    using Kind = ReceiveEvent::Kind;
    if (event.kind == Kind::Message) return false;
    if (event.kind == Kind::Checked) {
      if (event.block != 1) return false;
      checked = true;
    }
    if (event.kind == Kind::Incomplete) incomplete = true;
  }
  return checked && incomplete;
}

bool overlapping_turns(const Codec& codec, double offset = 10.0,
                       bool passband = false) {
  std::vector<std::string> texts{"CQ ALPHA TEST 73", "CQ BRAVO TEST 73"};
  std::vector<float> audio(5000, 0.0f);
  for (std::size_t i = 0; i < texts.size(); ++i) {
    const auto& profile = passband && i ? kJs32_120 : kJs16_120;
    const auto payloads = codec.pack(texts[i], profile.payload_bytes);
    std::vector<int> tones(profile.preamble.begin(), profile.preamble.end());
    for (std::size_t j = 0; j < payloads.size(); ++j) {
      const auto block = block_tones(profile, static_cast<std::uint16_t>(j), payloads[j]);
      tones.insert(tones.end(), block.begin(), block.end());
    }
    WaveformConfig wave;
    wave.center_hz = passband ? (i ? 2400.0 : 240.0) : 1500.0 + (i ? offset : -offset);
    wave.amplitude = 0.25;
    const auto samples = waveform(profile, tones, wave);
    audio.resize(std::max(audio.size(), samples.size() + 5000), 0.0f);
    for (std::size_t j = 0; j < samples.size(); ++j) audio[j + 5000] += samples[j];
  }
  ReceiverConfig config;
  if (passband) config.band = ReceiveBand{200, 2500};
  else config.mode = Mode::Js16_120;
  config.search_span_hz = offset + 2;
  config.previews = false;
  Receiver receiver(codec, config);
  const auto first = std::span<const float>(audio).first(
      passband ? std::min<std::size_t>(audio.size(), 20 * 12000) : audio.size() / 2);
  auto events = receiver.feed(first);
  if (passband) receiver.set_band({210, 2490}, 1900);
  auto rest = receiver.feed(std::span<const float>(audio).subspan(first.size()));
  events.insert(events.end(), rest.begin(), rest.end());
  auto tail = receiver.finish();
  events.insert(events.end(), tail.begin(), tail.end());
  std::vector<std::string> messages;
  for (const auto& event : events) {
    if (event.kind != ReceiveEvent::Kind::Message) continue;
    if (passband) {
      const bool js32 = event.mode == Mode::Js32_120;
      const double center = js32 ? 2400.0 : 240.0;
      const double marker = js32 ? 1900.0 : 1500.0;
      if (std::abs(event.audio_frequency_hz - center) > 0.1 ||
          std::abs(event.frequency_offset_hz - (center - marker)) > 0.1) {
        return false;
      }
    }
    messages.push_back(event.text);
  }
  std::sort(messages.begin(), messages.end());
  std::sort(texts.begin(), texts.end());
  return messages == texts;
}

bool rejects_unconfirmed_previews(const Codec& codec, int bad_block) {
  const auto payloads = codec.pack(
      "CQ THIS IS A JS16 120 RECEIVER TEST. COPY THE WHOLE TURN AND CONFIRM THE MESSAGE. 73",
      kJs16_120.payload_bytes);
  if (payloads.size() < 2) return false;
  std::vector<int> tones(kJs16_120.preamble.begin(), kJs16_120.preamble.end());
  for (int block = 0; block <= bad_block; ++block) {
    auto slots = block_tones(kJs16_120, static_cast<std::uint16_t>(block), payloads[block]);
    if (block == bad_block) {
      // Leave plausible data and a strong preamble, but contradict every
      // observed pilot and stop before the affected block can check.
      for (const int pilot : kPilotSlots) slots[pilot] = (slots[pilot] + 8) % kJs16_120.tones;
      slots.resize(kPilotSlots[2] - 1);
    }
    tones.insert(tones.end(), slots.begin(), slots.end());
  }
  WaveformConfig wave;
  wave.center_hz = 1450;
  auto signal = waveform(kJs16_120, tones, wave);
  std::vector<float> audio(12000, 0.0f);
  audio.insert(audio.end(), signal.begin(), signal.end());
  std::uint32_t noise = 42;
  for (float& sample : audio) {
    noise = 1664525u * noise + 1013904223u;
    sample += (static_cast<float>(noise >> 16) / 32768.0f - 1.0f) * 0.02f;
  }
  ReceiverConfig config;
  config.band = ReceiveBand{1300, 1700};
  config.mode = Mode::Js16_120;
  Receiver receiver(codec, config);
  auto events = receiver.feed(audio);
  auto tail = receiver.finish();
  events.insert(events.end(), tail.begin(), tail.end());
  if (bad_block == 0) return events.empty();
  bool checked_first = false;
  for (const auto& event : events) {
    using Kind = ReceiveEvent::Kind;
    if (event.kind == Kind::Checked && event.block == 0) checked_first = true;
    if (event.kind == Kind::Draft && event.block == 1) return false;
  }
  return checked_first;
}

}  // namespace

int main() {
  const auto codec = Codec::load(JS16_120_MODEL_FILE);
  const std::string text = "CQ THIS IS A JS16 120 RECEIVER TEST. COPY THE WHOLE TURN. 73";
  std::vector<float> audio(2719, 0.0f);
  std::vector<std::string> expected;
  int blocks = 0;
  for (const Profile* p : {&kJs16_120, &kJs32_120}) {
    if (!rejects_legacy_turn(codec, *p)) {
      std::fprintf(stderr, "%s receiver published text from a legacy turn\n", p->name.data());
      return 1;
    }
    const auto payloads = codec.pack(text, p->payload_bytes);
    std::vector<int> tones(p->preamble.begin(), p->preamble.end());
    for (std::size_t i = 0; i < payloads.size(); ++i) {
      const auto block = block_tones(*p, static_cast<std::uint16_t>(i), payloads[i]);
      tones.insert(tones.end(), block.begin(), block.end());
    }
    blocks += static_cast<int>(payloads.size());
    WaveformConfig wave;
    wave.center_hz += p->mode == Mode::Js16_120 ? 1.5 : -1.5;
    wave.phase_rad = 0.72;
    wave.drift_hz_per_s = 0.001;
    const auto samples = waveform(*p, tones, wave);
    audio.insert(audio.end(), samples.begin(), samples.end());
    if (p->mode == Mode::Js16_120) audio.resize(audio.size() + 12000, 0.0f);
    expected.push_back(text);
  }

  Receiver receiver(codec);
  std::vector<std::string> messages;
  int checked = 0;
  int drafts = 0;
  int erasures = 0;
  bool event_identity_ok = true;
  std::map<std::uint64_t, double> identities;
  std::map<std::pair<std::uint64_t, std::uint16_t>, std::vector<std::string>> previews;
  const auto collect = [&](const std::vector<ReceiveEvent>& events) {
    for (const auto& event : events) {
      using Kind = ReceiveEvent::Kind;
      if (event.turn_id == 0) event_identity_ok = false;
      const auto [it, inserted] = identities.emplace(event.turn_id, event.audio_frequency_hz);
      if (!inserted && it->second != event.audio_frequency_hz) event_identity_ok = false;
      if (inserted != (event.kind == Kind::Sync)) event_identity_ok = false;
      if (event.kind == Kind::Message) {
        const double expected_hz = event.mode == Mode::Js16_120 ? 1501.5 : 1498.5;
        if (std::abs(event.audio_frequency_hz - expected_hz) > 0.1) event_identity_ok = false;
      }
      if (event.kind == Kind::Message) messages.push_back(event.text);
      const auto block = std::pair{event.turn_id, event.block};
      if (event.kind == Kind::Checked) {
        ++checked;
        for (const auto& draft : previews[block]) {
          if (!event.text.starts_with(draft)) event_identity_ok = false;
        }
        previews.erase(block);
      }
      if (event.kind == Kind::Draft) {
        ++drafts;
        previews[block].push_back(event.text);
      }
      if (event.kind == Kind::Erasure) ++erasures;
    }
  };
  auto remaining = std::span<const float>(audio);
  while (!remaining.empty()) {
    const auto count = std::min<std::size_t>(remaining.size(), 2039);
    collect(receiver.feed(remaining.first(count)));
    remaining = remaining.subspan(count);
  }
  collect(receiver.finish());
  if (messages != expected || checked != blocks || drafts == 0 || erasures != 0 ||
      !event_identity_ok || identities.size() < 2 ||
      !receiver.finish().empty()) {
    std::fprintf(stderr, "Receiver: %zu messages, %d/%d checks, %d drafts, %d erasures\n",
                 messages.size(), checked, blocks, drafts, erasures);
    return 1;
  }
  if (!engine_loopback("CQ JS16 TEST 73")) {
    std::fputs("Engine audio loopback or modem handoff failed\n", stderr);
    return 1;
  }
  if (!js32_120_gap(codec)) {
    std::fputs("JS32 120 receiver accepted or lost track across an erased block\n", stderr);
    return 1;
  }
  if (!overlapping_turns(codec)) {
    std::fputs("JS16 120 overlapping turns failed\n", stderr);
    return 1;
  }
  if (!overlapping_turns(codec, 75.0)) {
    std::fputs("JS16 120 wide-span overlapping turns failed\n", stderr);
    return 1;
  }
  if (!overlapping_turns(codec, 0.0, true)) {
    std::fputs("JS16 120 passband overlapping turns failed\n", stderr);
    return 1;
  }
  if (!rejects_unconfirmed_previews(codec, 0) || !rejects_unconfirmed_previews(codec, 1)) {
    std::fputs("JS16 120 published unconfirmed speculation\n", stderr);
    return 1;
  }
}
