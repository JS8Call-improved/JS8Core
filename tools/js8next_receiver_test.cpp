#include <algorithm>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "js8core/js8next/modulator.hpp"
#include "js8core/js8next/receiver.hpp"
#include "js8core/js8next/wire.hpp"

using namespace js8core::js8next;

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
  const auto collect = [&](const std::vector<ReceiveEvent>& events) {
    for (const auto& event : events) {
      using Kind = ReceiveEvent::Kind;
      if (event.kind == Kind::Message) messages.push_back(event.text);
      if (event.kind == Kind::Checked) ++checked;
      if (event.kind == Kind::Draft) ++drafts;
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
      !receiver.finish().empty()) {
    std::fprintf(stderr, "Receiver: %zu messages, %d/%d checks, %d drafts, %d erasures\n",
                 messages.size(), checked, blocks, drafts, erasures);
    return 1;
  }
}
