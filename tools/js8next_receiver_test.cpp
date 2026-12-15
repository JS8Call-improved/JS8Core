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
#include "js8core/js8next/modulator.hpp"
#include "js8core/js8next/receiver.hpp"
#include "js8core/js8next/wire.hpp"

using namespace js8core::js8next;

namespace {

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
  config.js8next_model_path = JS8NEXT_MODEL_FILE;
  config.js8next_receive.emplace();
  config.js8next_receive->mode = js8next::Mode::Normal;
  std::mutex mutex;
  std::condition_variable cv;
  std::optional<std::string> message;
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
  };
  EngineDependencies deps;
  deps.audio_out = &output;
  auto engine = make_engine(config, std::move(callbacks), deps);
  if (!engine->start()) return false;
  engine->set_submodes(0);
  engine->set_rx_search(200, 2500, 900);
  if (!engine->transmit_js8next({text, js8next::Mode::Normal, 2310.0, 0.05})) return false;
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
  std::unique_lock lock(mutex);
  return cv.wait_for(lock, std::chrono::seconds(15), [&] { return message.has_value(); }) &&
         *message == text;
}

bool slow_gap(const Codec& codec) {
  const auto payloads = codec.pack("73 Café 📻", kSlow.payload_bytes);
  if (payloads.size() != 2) return false;
  std::vector<int> tones(kSlow.preamble.begin(), kSlow.preamble.end());
  for (std::size_t i = 0; i < payloads.size(); ++i) {
    const auto block = block_tones(kSlow, static_cast<std::uint16_t>(i), payloads[i]);
    tones.insert(tones.end(), block.begin(), block.end());
  }
  auto audio = waveform(kSlow, tones);
  const int ns = kSlow.symbol_samples(12000);
  std::fill_n(audio.begin() + kPreambleSymbols * ns, kBlockSymbols * ns, 0.0f);
  ReceiverConfig config;
  config.mode = Mode::Slow;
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
    const auto& profile = passband && i ? kSlow : kNormal;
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
  else config.mode = Mode::Normal;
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
      const bool slow = event.mode == Mode::Slow;
      const double center = slow ? 2400.0 : 240.0;
      const double marker = slow ? 1900.0 : 1500.0;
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
      "CQ THIS IS A JS8NEXT RECEIVER TEST. COPY THE WHOLE TURN AND CONFIRM THE MESSAGE. 73",
      kNormal.payload_bytes);
  if (payloads.size() < 2) return false;
  std::vector<int> tones(kNormal.preamble.begin(), kNormal.preamble.end());
  for (int block = 0; block <= bad_block; ++block) {
    auto slots = block_tones(kNormal, static_cast<std::uint16_t>(block), payloads[block]);
    if (block == bad_block) {
      // Leave plausible data and a strong preamble, but contradict every
      // observed pilot and stop before the affected block can check.
      for (const int pilot : kPilotSlots) slots[pilot] = (slots[pilot] + 8) % kNormal.tones;
      slots.resize(kPilotSlots[2] - 1);
    }
    tones.insert(tones.end(), slots.begin(), slots.end());
  }
  WaveformConfig wave;
  wave.center_hz = 1450;
  auto signal = waveform(kNormal, tones, wave);
  std::vector<float> audio(12000, 0.0f);
  audio.insert(audio.end(), signal.begin(), signal.end());
  std::uint32_t noise = 42;
  for (float& sample : audio) {
    noise = 1664525u * noise + 1013904223u;
    sample += (static_cast<float>(noise >> 16) / 32768.0f - 1.0f) * 0.02f;
  }
  ReceiverConfig config;
  config.band = ReceiveBand{1300, 1700};
  config.mode = Mode::Normal;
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
  const auto codec = Codec::load(JS8NEXT_MODEL_FILE);
  const std::string text = "CQ THIS IS A JS8NEXT RECEIVER TEST. COPY THE WHOLE TURN. 73";
  std::vector<float> audio(2719, 0.0f);
  std::vector<std::string> expected;
  int blocks = 0;
  for (const Profile* p : {&kNormal, &kSlow}) {
    const auto payloads = codec.pack(text, p->payload_bytes);
    std::vector<int> tones(p->preamble.begin(), p->preamble.end());
    for (std::size_t i = 0; i < payloads.size(); ++i) {
      const auto block = block_tones(*p, static_cast<std::uint16_t>(i), payloads[i]);
      tones.insert(tones.end(), block.begin(), block.end());
    }
    blocks += static_cast<int>(payloads.size());
    WaveformConfig wave;
    wave.center_hz += p->mode == Mode::Normal ? 1.5 : -1.5;
    wave.phase_rad = 0.72;
    wave.drift_hz_per_s = 0.001;
    const auto samples = waveform(*p, tones, wave);
    audio.insert(audio.end(), samples.begin(), samples.end());
    if (p->mode == Mode::Normal) audio.resize(audio.size() + 12000, 0.0f);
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
        const double expected_hz = event.mode == Mode::Normal ? 1501.5 : 1498.5;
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
  if (!engine_loopback("CQ JS8NEXT TEST 73")) {
    std::fputs("JS8Next engine audio loopback failed\n", stderr);
    return 1;
  }
  if (!slow_gap(codec)) {
    std::fputs("JS8Next Slow receiver accepted or lost track across an erased block\n", stderr);
    return 1;
  }
  if (!overlapping_turns(codec)) {
    std::fputs("JS8Next overlapping turns failed\n", stderr);
    return 1;
  }
  if (!overlapping_turns(codec, 75.0)) {
    std::fputs("JS8Next wide-span overlapping turns failed\n", stderr);
    return 1;
  }
  if (!overlapping_turns(codec, 0.0, true)) {
    std::fputs("JS8Next passband overlapping turns failed\n", stderr);
    return 1;
  }
  if (!rejects_unconfirmed_previews(codec, 0) || !rejects_unconfirmed_previews(codec, 1)) {
    std::fputs("JS8Next published unconfirmed speculation\n", stderr);
    return 1;
  }
}
