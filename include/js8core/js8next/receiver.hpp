#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "js8core/js8next/codec.hpp"
#include "js8core/js8next/profile.hpp"

namespace js8core::js8next {

struct ReceiveBand {
  double lower_hz;
  double upper_hz;
};

struct ReceiverConfig {
  int sample_rate = 12000;
  double center_hz = 1500.0;
  std::optional<Mode> mode;  // Empty searches both profiles.
  double search_span_hz = 4.0;
  double sync_threshold = 15.0;
  double draft_threshold = 21.0;
  int list_size = 8192;
  bool previews = true;
  bool slow_recovery = true;
  // Maximum simultaneous preamble locks across both profiles.
  int max_sessions = 8;
  // When set, search signal centers throughout this audio band. center_hz
  // remains the reference for frequency_offset_hz.
  std::optional<ReceiveBand> band;
};

struct ReceiveEvent {
  enum class Kind { Sync, Checked, Erasure, Message, Incomplete, Draft };
  enum class Recovery { None, Replay, Deep, FollowingBlock };
  Kind kind;
  Mode mode;
  std::uint16_t block;
  double seconds;  // Relative to the first input sample, excluding FIR delay.
  // Checked and Draft carry source bytes, which may split a UTF-8 scalar.
  // Message carries a complete, validated UTF-8 turn.
  std::string text;
  double frequency_offset_hz;
  double score;  // Sync correlation metric or checked channel evidence in bits.
  Recovery recovery = Recovery::None;
  // Unique within this Receiver, shared by every event for the same turn.
  std::uint64_t turn_id = 0;
  // Estimated audio center of the acquired signal, independent of the marker.
  double audio_frequency_hz = 0.0;
};

// Streaming OTA/1 receiver. Each instance consumes a single tuned passband.
// Access to the supplied Codec and its copies must be serialized.
class Receiver {
 public:
  explicit Receiver(Codec codec, ReceiverConfig config = {});
  ~Receiver();
  Receiver(Receiver&&) noexcept;
  Receiver& operator=(Receiver&&) noexcept;

  std::vector<ReceiveEvent> feed(std::span<const float> mono);
  // Change the searched audio band between feed calls. The marker is used
  // for the reported frequency offset and does not reset acquisition.
  void set_band(ReceiveBand band, double marker_hz);
  // Drain the FIR and report any incomplete turn. Subsequent calls return
  // no events; feeding audio again requires a new receiver.
  std::vector<ReceiveEvent> finish();

 private:
  class Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace js8core::js8next
