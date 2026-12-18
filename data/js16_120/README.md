# JS16 120 v6 model

`js16_120_model.bin` is the compact runtime form of the ByteFSK OTA/1 v6 source
model. It is generated from the frozen `model.gz` and `speech.gz` tables that
accompany the ByteFSK OTA/1 specification, so every implementation can produce
byte-identical CDFs.

The runtime never parses gzip or JSON. `js8core::js16_120::Codec::load()` reads
the flat little-endian asset directly; the format is documented in
`tools/js16_120/gen_model_bin.py`.

## Use JS16 120 and JS32 120

The modem is enabled by default (`-DJS8CORE_WITH_JS16_120=ON`; pass `OFF` to
disable it). The enabled build installs the model and its notices under
`share/js8core/js16_120/` by default.

Set `EngineConfig::js16_120_model_path` to the installed model file (or the
copy in this directory) and call `Js8Engine::transmit_js16_120()` with a UTF-8
message and a JS16 120 or JS32 120 profile. A turn starts independently of
the JS8 slot clock and uses the same audio output and rig PTT as JS8.

To listen on the shared capture stream, set `EngineConfig::js16_120_receive`.
The engine searches the receive range (200–2500 Hz by default); use
`Js8Engine::set_rx_search()` to change the range and marker. Leave
`ReceiverConfig::mode` empty to search both profiles. Standalone receivers
can set `ReceiverConfig::band` for passband search, or omit it for a narrow
search around `center_hz`.

The engine emits `js16_120::ReceiveEvent` through `on_event`. Use `turn_id` to
associate events for a turn and `audio_frequency_hz` for its measured center.
`Sync` follows pilot or CRC confirmation, and carries the preamble end time.
`Draft` is provisional and replaces the previous draft for the same block;
an empty draft clears it. A checked block, erasure, or incomplete turn
supersedes any draft. `Checked` and `Draft` carry fragment bytes that may end
within a UTF-8 character. `Message` carries complete UTF-8 text.

## Regenerate

```sh
python3 tools/js16_120/gen_model_bin.py \
    path/to/bytefsk/model.gz \
    path/to/bytefsk/speech.gz \
    data/js16_120/js16_120_model.bin
```

Frozen source tables (ByteFSK OTA/1):

| File | SHA-256 |
|---|---|
| `model.gz` | `4e90f08bb9c348a0a0f6d98b41c6eaa966cb8982071713cdcee7bf8f6709e40f` |
| `speech.gz` | `4a5e6a954e7a068d06d2069934b6a73146687fa0efb7911e6845c53451f6e4fd` |

Generated asset:

| File | SHA-256 |
|---|---|
| `js16_120_model.bin` | `077210ab2dc7c18610ab3892a82eb70b2671b78229844b00a35ad9ef367c83dd` |

## Licensing

The model asset is a derived database, distributed under the same terms as the
reference tables:

- English word frequencies are adapted from Robyn Speer's `wordfreq` 3.1.1.
  The adapted frequency data are under
  [CC BY-SA 4.0](licenses/CC-BY-SA-4.0); see
  [wordfreq notices](licenses/wordfreq-notices.md) for the source corpora and
  attribution, including OpenSubtitles.
- English pair counts were filtered from Grant Jenks' WordSegment 1.3.1 data,
  derived from Peter Norvig's Google Web Trillion Word Corpus data
  (<https://norvig.com/ngrams/>).
- Conditional weights in `speech.gz` were derived from PocketSphinx 5.1.1
  `en-us.lm.bin`. The [PocketSphinx license](licenses/POCKETSPHINX-LICENSE)
  applies to that data.

Keep these notices with the asset. The JS8Core source code is licensed
separately; these terms apply to the model data, not to the C++ implementation.
