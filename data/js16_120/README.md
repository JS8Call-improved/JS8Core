# JS16 120 / JS32 120 revision 2 model

`js16_120_model.bin` is the frozen probability model used to compress UTF-8
text on both modes. It contains aggregate word, word-pair, character, and
conditional continuation statistics. The inputs are project-authored
[radio messages](../../tools/js16_120/training.txt),
[message templates](../../tools/js16_120/training_templates.txt), and the frozen
[English subset of the Tatoeba CC0 export](../../tools/js16_120/tatoeba_cc0_en.txt.gz).
The project-authored inputs and generated model are distributed under the
[MIT license](../../LICENSE). The Tatoeba extract is under
[CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/).

`js8core::js16_120::Codec::load()` reads the flat little-endian asset directly.
The loader accepts the revision 2 model version and checks the frozen asset's
byte length and CRC-32. Use the SHA-256 below to verify the published file.

## Use JS16 120 and JS32 120

The modem is enabled by default (`-DJS8CORE_WITH_JS16_120=ON`; pass `OFF` to
disable it). The enabled build installs the model under
`share/js8core/js16_120/` and `LICENSE` and `NOTICE` under `share/js8core/`.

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

## On-air compatibility

Both stations must use **JS16/JS32 wire revision 2**. Previous JS16 120 / JS32 120
builds that used the ByteFSK OTA/1 v6 model cannot exchange text with this
revision. The revision 2 preambles identify the new mode at acquisition,
including when the receiver emits provisional text. Block checks use
CRC-32/ISO-HDLC over `BFS\x02`, the tone count (one byte), the block sequence
(two bytes, big-endian), and the payload. Pilot tones, symbol timing, block
sizes, and tree mapping are unchanged. This revision applies only to JS16
120 and JS32 120.

ASCII letters use one normalized character model, with a separate arithmetic
subdivision for case inside each letter's interval. This preserves the exact
text without encoding lowercase letters as raw byte escapes. Case prediction
and language context both reset at each block; non-ASCII bytes use the escape
path.

To implement a compatible peer, use the exact asset and source coder in
[`codec.cpp`](../../src/js16_120/codec.cpp), the preambles and profile parameters
in [`profile.hpp`](../../include/js8core/js16_120/profile.hpp), and the CRC and
tone mapping in [`wire.cpp`](../../src/js16_120/wire.cpp). The
[`codec_vectors.inc`](../../tools/js16_120/codec_vectors.inc) vectors pin
cumulative distributions, payloads, and decoded bytes. The independently
generated [`vectors.inc`](../../tools/js16_120/vectors.inc) vectors pin the
channel CRC and tone mapping.

## Regenerate

All inputs are in the source tree. The generator requires Python 3.10+ and
does not access the network. Its docstring specifies the binary layout.

```sh
python3 tools/js16_120/gen_model_bin.py data/js16_120/js16_120_model.bin
python3 tools/js16_120/gen_vectors_inc.py tools/js16_120/vectors.inc
cmake --build build --target js16_120-gen-codec-vectors
build/js16_120-gen-codec-vectors data/js16_120/js16_120_model.bin \
    > tools/js16_120/codec_vectors.inc
```

The Tatoeba input was taken from the December 12, 2026
[Sentences (CC0) export](https://tatoeba.org/en/downloads)
([archive URL](https://downloads.tatoeba.org/exports/sentences_CC0.tar.bz2)).
The archive's SHA-256 was
`ae6e37fc11f0a3ca98905f83c610a7006fa4d3ba22f012fc72cabc190a411b9f`.
The extract contains 38,064 unique English sentences. The extract retained
`eng` rows with text of 5–200 characters, normalized curly quotes and em
dashes, uppercased the text, discarded rows with remaining non-ASCII
characters, and reduced punctuation to the training alphabet. The sorted,
deduplicated extract omits sentence IDs and timestamps. The weekly
archive URL changes contents; use the checked-in extract to reproduce this
revision.

| File | Bytes | SHA-256 |
|---|---:|---|
| `tatoeba_cc0_en.txt.gz` | 891,905 | `6c79ce21dc1fc911bcfced24d7b976aabd9a294b9b8530bb08b938807d4f20a8` |
| `js16_120_model.bin` | 6,836,718 | `2a70667f8f785e3af6efabc13cd321da4ed64928f4d58f6549cacd6508a1a635` |

## Airtime comparison

Total blocks needed to send the 80 original
[benchmark messages](../../tools/js16_120/airtime_samples.txt), using the
default payload size for each profile. The samples are separate from the
training inputs. `js16_120-codec-test` round-trips these messages and checks
the revision 2 block budgets.

| Messages | JS16 120 v6 → rev. 2 | JS32 120 v6 → rev. 2 |
|---|---:|---:|
| 67 uppercase / numeric | 99 → 103 | 84 → 83 |
| 13 mixed-case / UTF-8 | 115 → 29 | 100 → 27 |
| All 80 | 214 → 132 | 184 → 110 |
