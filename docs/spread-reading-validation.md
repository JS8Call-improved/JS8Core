# Spread reading for fast fading: validation

A budgeted, report-only decode stage in `src/decoder/legacy_decoder.cpp`
(`spread_stage`, with the reading itself in `attempt_decode`), its switch
`spread_reading` in `DecodeParams` and `EngineConfig`, a regression test
`tools/spread_reading_test.cpp`, and the generators and set list for the test
audio in `tools/validation/`. It reads the tones a second way, used only when
the 21 Costas tones show that the signal's power is spread onto the
neighbouring tones. The ordinary passes and their retries, tracking, tracked
SIC, deep sync, the waveform, the LDPC decoding and the CRC acceptance rule are
unchanged.

## Why

Fast fading (Doppler spread near or above the tone spacing: 6.25 Hz at
Normal, 3.125 Hz at Slow) spreads each tone's power onto its neighbours. JS8
maps bits straight to tone numbers (no Gray code), so a misread neighbour
costs up to 3 bits. On 10 Hz fading at Normal speed, `c4c6f53` decodes
1 of 2,400 test frames.

## The reading

Each tone is scored by its own energy and its two neighbours' energy:

    score(k) = w0 * E(k) + w1 * (E(k-1) + E(k+1))
    w0 = t0 / (1 + t0) / N        w1 = t1 / (1 + t1) / N

- `E` is the squared FFT magnitude. Tone 0's lower neighbour and tone 7's
  upper neighbour are the FFT bins just outside the 8 tones.
- `N` is the mean energy of the Costas-symbol bins more than one tone away
  from the sent Costas tone.
- `t0` is the centre's signal-to-noise ratio and `t1` the neighbours', both
  measured on the 21 Costas tones.
- Bit LLRs come from all 8 tone scores (log-sum-exp for bit one minus bit
  zero), clamped to ±20.

This is the textbook detector for a Rayleigh-faded tone of known spread;
WSJT-X's Q65 fast-fading decoder weights the bins around each tone the same
way (read from a description of that code; nothing copied). With `w1 = 0` it
is the same score as the noncoherent soft reading pass 2 uses
(`docs/soft-likelihood-validation.md`). This change adds the neighbour term.

## Where it runs

In its own stage, after every other decode path for the period: the ordinary
passes with their retries, the tracking stage with tracked SIC, and deep sync
(`decode_with_control`, submodes in the deep sync order I, E, C, B, A). It
takes the candidates that the last ordinary pass of each submode left
undecoded and gives each one only the spread reading.

- **Tracking and tracked SIC.** The stage runs after them and its results are
  not subtracted, so the audio and the candidates they work on are the same
  as with the switch off.
- **Optional decode budget.** Tracking, tracked SIC and deep sync use the
  budget first; the stage gets only what is left. `optional_allowed()` is
  checked before the stage, before each candidate, before each try is
  counted, and before each result is reported; belief propagation and OSD
  get the decode control. `kSpreadBudget` = 64 tries per submode per period.
- **Whole frame.** The ordinary passes demodulate symbols only up to
  `Mode::payload_samples` from the start of the buffer, so a frame that
  starts later has its last symbols left at zero. The stage demodulates the
  whole frame from the candidate's own start and runs only when all 79
  symbols, so all 21 Costas symbols, are inside the received audio. A symbol
  that was not measured is never used as evidence.
- The baseband is rebuilt from the final residual, after ordinary and
  tracked cancellation.
- Frames already decoded by any earlier path, deep sync included, are not
  reported again.

| Gate | Value |
|---|---|
| Switch | `DecodeParams::spread_reading`, `EngineConfig::spread_reading` (default on) |
| Tries | `kSpreadBudget` = 64 per submode per period |
| Frame in the received audio | all 79 symbols |
| Spread shown on the Costas tones | `t1` at least `kSpreadMinShare` = 0.2 of `t0` |
| Signal | `t0` at least `kSpreadMinSignal` = 4 |
| Costas tones read right by the spread reading | at least `kSpreadMinSync` = 9 of 21 |
| OSD limits | discrepancy at most `kSpreadOsdMaxDiscrepancy` = 0.060, runner-up gap at least `kSpreadOsdMinRunnerUpGap` = 0.00375 (shares of the reading's total \|LLR\|) |

- Belief propagation runs first. If it fails, ordered statistics decoding
  runs on the same reading, with its own limits (below).
- Both results must pass the last try's checks: CRC, hard-error limits, a
  readable frame, and no different frame nearby.

## How the limits were picked

- **Signal minimum, Costas gate, tries.** Set on an earlier version of this
  branch, where the reading ran inside each ordinary attempt, on the older
  test audio: with no signal minimum the reading ran 17 times on 1,600
  noise-only files, always with `t0` below 4, and decoded nothing; at 4 it
  ran 0 times. On `rs_crowd_d` a budget of 16 kept 226 of 392 gained frames,
  32 kept 367, 64 kept 391. These were not re-measured with the stage.
- **OSD limits.** A test copy logged every OSD answer, before its limits, on
  the 48 real-traffic sets and the four noise-only sets: 23,222 from the
  spread stage and 311,012 from the last try. An answer within the limits
  whose hard errors pass reaches the CRC check; if it is not the sent frame,
  it has about a 1 in 4,096 chance of passing as a wrong frame (a "chance"
  below). Rule: the most right frames with no more chances per right frame
  than the last try at its own limits (0.065, 0.0025). Picked on the
  even-numbered files of each set (grid: discrepancy 0.020 to 0.100 in steps
  of 0.005, gap 0 to 0.02 in steps of 0.00125), checked on the odd-numbered
  files:

| OSD answers within the limits | Files | Right frames | Chances | Chances per right frame | Expected wrong (chances / 4,096) | Wrong frames seen |
|---|---|---:|---:|---:|---:|---:|
| Last try, 0.065 / 0.0025 | all | 33,901 | 39,865 | 1.176 | 9.73 | 6 |
| Spread stage, last try's limits | all | 2,026 | 4,364 | 2.154 | 1.07 | 2 |
| Spread stage, 0.085 / 0.00375 (limits of the earlier version) | all | 1,711 | 2,017 | 1.179 | 0.49 | 2 |
| Spread stage, 0.060 / 0.00375 | even (picked) | 868 | 999 | 1.151 | 0.24 | 2 |
| Spread stage, 0.060 / 0.00375 | odd (check) | 843 | 969 | 1.149 | 0.24 | 0 |
| Spread stage, 0.060 / 0.00375 | all | 1,711 | 1,968 | 1.150 | 0.48 | 2 |

  The two wrong frames seen are the two new wrong frames in the results
  below (discrepancy 0.040 and 0.023, runner-up gap 0.0041 and 0.0039 of the
  total \|LLR\|). A larger gap limit refuses both, at a cost in right
  answers; not chosen, because the rule above does not pick it:

| Spread stage, discrepancy 0.060, gap at least | Right frames | Chances | Chances per right frame | Wrong frames seen |
|---|---:|---:|---:|---:|
| 0.00375 (built) | 1,711 | 1,968 | 1.150 | 2 |
| 0.0045 | 1,531 | 1,238 | 0.809 | 0 |
| 0.005 | 1,410 | 864 | 0.613 | 0 |

## Regression test

`tools/spread_reading_test.cpp` (`js8core-spread-reading-test`, in CTest and
the CI build list). It builds a Normal-speed frame in code through a 10 Hz
Gaussian-Doppler fading channel (32 paths, seed 2) with white noise, and
checks:

- the spread stage decodes the frame;
- with the optional budget denied, no frame is reported;
- with `spread_reading` off, the other attempts and retries do not decode it;
- noise alone gives no frame;
- the same frame without fading decodes with the optional budget denied.

The random draws are made in the test from the raw 32-bit output of
`std::mt19937`, which the C++ standard fixes: uniform values from one word,
Gaussian values by the Box-Muller method. Seed 2 is the lowest of seeds 1 to
20 that decodes only with the spread reading at amplitudes 700, 1000 and 1500
(9 of the 20 seeds do, rechecked with the stage); the test uses 1000.

## Test audio

All sets are made by the two generators in `tools/validation/`
(`js8core-real-gen`, `js8core-synth-gen`; build targets in `CMakeLists.txt`,
not built by default) from the seeds in `tools/validation/sets.txt`.
`tools/validation/make_sets.sh` makes them and checks each against
`tools/validation/sets.sha256`; `tools/validation/score.py` decodes and
counts them. See `tools/validation/README.md`. Random draws come from raw
`std::mt19937` words only, not from the standard distributions, whose output
differs between standard libraries; the hashes were made on Ubuntu 24.04
x86-64 (GCC 13.3, glibc 2.39), and another math library can round a rare
`sin`, `cos`, `exp` or `log` result differently. The audio is also published as zip files, one per set:

    https://github.com/RobBobbins/JS8Core/releases/tag/spread-validation-audio

**Fast-fading sets.** JS8 audio through the ITU-R F.1487 two-path
(Watterson) model. 25 files per level at 0, -4, -8 and -12 dB (signal in
2,500 Hz), 4 frames of random text per file at random frequencies and start
times, so 100 frames per level and 400 per set.

| Set | Speed | Channel | Use |
|---|---|---|---|
| `itu_hm_s` | Normal | High-latitude moderate (10 Hz, 3 ms) | Tuning (earlier version) |
| `itu_ld_s` | Normal | Low-latitude disturbed (10 Hz, 6 ms) | Tuning (earlier version) |
| `itu_hd_s` | Normal | High-latitude disturbed (30 Hz, 7 ms) | Test |
| `itu_hm_f`, `itu_hm_g` | Normal | High-latitude moderate | Test |
| `itu_ld_f`, `itu_ld_g` | Normal | Low-latitude disturbed | Test |
| `bhm_f`, `bld_f` | Fast | 10 Hz, as above | Test |
| `chm_f`, `cld_f` | Turbo | 10 Hz, as above | Test |
| `noise4`, `bnoise`, `cnoise`, `enoise` | Normal, Fast, Turbo, Slow | Noise only | Test |

The frame text in these sets is random characters. About a third of random
frames are not readable by any unpacker, and the stage, like the last try
and the other retries, refuses unreadable frames. Real JS8 frames are always
readable.

**48 real-traffic sets**: 700 messages (100 each of heartbeat, CQ, contact
reply, directed short text, relay, ragchew and weather report, from 40
stations), built into frames by `build_message_frames` and sent at all four
speeds and 8 levels (-6 to -27 dB). Kinds: no fading, ITU mid-latitude
disturbed fading (1 Hz, 2 ms), crowded band; each as made, with drift up to
0.25 Hz/s (`_d`), clock off by up to 1 s (`_c`), and both (`_dc`). 718,880
frames, 268,800 messages. A message counts only when every one of its frames
is decoded.

These sets replace the audio of the earlier versions of this branch, which
came from generators whose random draws used the standard distributions.
Counts below are not comparable with the earlier tables.

Limits of this audio: the generators use JS8Core's own message builder and
modulator, so the audio is not independent of JS8Core.

Each file was decoded with `js8core-wav-decode-test --records` (modes B and
C added to the test program in this branch; `tools/wav_tracking_test.py`,
which checked that mode `B` is refused, now checks `X`). Right frames are frames that
were sent; wrong frames are decoded frames that were not sent. Test program
defaults otherwise.

## Results on the fast-fading sets

Right frames, all four levels together, tracking disabled. Wrong frames: 0
in every row, both builds.

| Sets | Frames | `c4c6f53` | This branch |
|---|---:|---:|---:|
| Normal, 10 Hz, tuning (`itu_hm_s`, `itu_ld_s`) | 800 | 0 | 208 |
| Normal, 10 Hz, test (`_f`, `_g`) | 1,600 | 1 | 368 |
| Normal, 30 Hz (`itu_hd_s`) | 400 | 0 | 0 |
| Fast, 10 Hz (`bhm_f`, `bld_f`) | 800 | 171 | 378 |
| Turbo, 10 Hz (`chm_f`, `cld_f`) | 800 | 559 | 559 |
| Noise only (`noise4`, `bnoise`, `cnoise`, 400 files each; `enoise`, 100 files) | 1,300 files | 0 wrong | 0 wrong |

By level, all six Normal 10 Hz sets (600 frames per level): 0 dB 0 → 224,
-4 dB 1 → 197, -8 dB 0 → 121, -12 dB 0 → 34. Fast 10 Hz (200 frames per
level): 0 dB 64 → 122, -4 dB 54 → 118, -8 dB 46 → 101, -12 dB 7 → 37.

- With `--tracking both`: Normal the same as above; Fast 173 → 380; Turbo
  565 in both builds; 0 wrong.
- With `--deep-sync`: Normal the same; Fast 171 → 378; Turbo 581 in both
  builds; 0 wrong.
- With `--adaptive-sic`: the same as without it; 0 wrong.

## Results on the 48 sets, tracking disabled

| Speed | Right frames, `c4c6f53` | This branch | Whole messages, `c4c6f53` | This branch | Wrong frames |
|---|---:|---:|---:|---:|---:|
| Normal | 105,084 | 105,084 (+0.00%) | 37,535 | 37,535 (+0.00%) | 0 → 0 |
| Fast | 90,569 | 90,569 (+0.00%) | 31,281 | 31,281 (+0.00%) | 2 → 2 |
| Turbo | 62,512 | 62,512 (+0.00%) | 20,525 | 20,525 (+0.00%) | 1 → 1 |
| Slow | 108,281 | 109,594 (+1.21%) | 38,477 | 38,800 (+0.84%) | 1 → 3 |
| **All** | **366,446** of 718,880 | **367,759 (+0.36%)** | **127,818** of 268,800 | **128,141 (+0.25%)** | **4 → 6** |

- 1,313 right frames decoded only by this branch, all Slow; 0 decoded only
  by `c4c6f53`.
- The gain is all on the six Slow sets with drift: `rs_flat_d` +311 frames,
  `rs_flat_dc` +275, `rs_fade_dc` +195, `rs_crowd_dc` +189, `rs_fade_d` +176,
  `rs_crowd_d` +167.
- Two new wrong frames, both from the stage's OSD step: `rs_flat_d`,
  `S-15_390.wav`, `79446a4c78464875762d7a38`, and `rs_fade_dc`,
  `S-12_388.wav`, `362b71554256364339723834`. The step's 1,968 chances on
  these sets and the noise-only sets give 0.48 wrong frames expected (table
  above); the last try's 39,865 give 9.73, with 6 seen.

## Results with tracking on

The 12 sets with both drift and clock offset (`_dc`), decoded with
`--tracking both`:

| Speed | Right frames, `c4c6f53` | This branch | Whole messages, `c4c6f53` | This branch | Wrong frames |
|---|---:|---:|---:|---:|---:|
| Normal | 26,045 | 26,045 (+0.00%) | 9,285 | 9,285 (+0.00%) | 0 → 0 |
| Fast | 22,502 | 22,502 (+0.00%) | 7,754 | 7,754 (+0.00%) | 1 → 1 |
| Turbo | 15,328 | 15,328 (+0.00%) | 4,986 | 4,986 (+0.00%) | 0 → 0 |
| Slow | 21,853 | 22,440 (+2.69%) | 7,444 | 7,587 (+1.92%) | 0 → 1 |
| **All** | **85,728** of 179,720 | **86,315 (+0.68%)** | **29,469** of 67,200 | **29,612 (+0.49%)** | **1 → 2** |

587 right frames gained (all Slow), 0 lost. The new wrong frame is the
`rs_fade_dc` one above.

## Optional decode budget

Crowded audio under the engine's optional-work limit: a test program that
decodes each file like the engine, with a deadline 250 ms after the start of
the decode (`optional_decode_budget_ms`) and the production defaults
(tracking both, tracked SIC, adaptive SIC, deep sync). 100 files per crowded
real-traffic set (30 of `crowd60`), 8 decodes at a time, the spread stage off
and on, each run twice to show the run-to-run difference that timing alone
makes.

| Set | Files | Right, off (run 1, 2) | Right, on (run 1, 2) | Files with optional work cut by the deadline, off / on (run 1) | Mean decode ms, off / on (run 1) |
|---|---:|---|---|---|---|
| `rn_crowd` (Normal) | 100 | 3,877, 3,874 | 3,875, 3,876 | 85 / 84 | 580 / 590 |
| `rf_crowd` (Fast) | 100 | 1,774, 1,773 | 1,774, 1,773 | 62 / 60 | 226 / 220 |
| `rt_crowd` (Turbo) | 100 | 681, 679 | 680, 678 | 5 / 5 | 104 / 106 |
| `rs_crowd` (Slow) | 100 | 4,779, 4,778 | 4,779, 4,779 | 95 / 96 | 1,264 / 1,256 |
| `crowd60` (Normal, 60 stations) | 30 | 219, 220 | 223, 224 | 28 / 27 | 370 / 363 |
| **All** | 430 | **11,330, 11,324** | **11,331, 11,330** | | |

- Wrong frames: 0 in every run.
- Right frames decoded with the stage off but not on: 6 in run 1, 6 in run
  2. Between the two runs with the stage off: 10 in run 1 not in run 2, 4 in
  run 2 not in run 1. The differences are the size that timing alone makes.

## Processor time

Per file (one file = one transmit period), one decoder process at a time, 5
files per program start, pinned to one CPU, the two builds taking turns batch
by batch. User-space instruction counts (Linux `perf_event_open`) do not
depend on other load on the machine.

| Set (files) | Speed | Instructions, tracking off | Processor time, tracking off | Instructions, `--tracking both` | Processor time per file, this branch, tracking off |
|---|---|---:|---:|---:|---:|
| `crowd60`, 60 stations per file (30) | Normal | 1.02 | 1.02 | 1.02 | 0.386 s |
| `bcrowd`, 37 stations per file (30) | Fast | 1.01 | 1.02 | 1.01 | 0.319 s |
| `ccrowd`, 19 stations per file (30) | Turbo | 1.01 | 0.99 | 1.01 | 0.164 s |
| `ecrowd`, 60 stations per file (30) | Slow | 1.02 | 1.00 | 1.02 | 0.928 s |
| `rn_flat`, 4 stations per file (20) | Normal | 1.05 | 1.05 | 1.04 | 0.071 s |
| `noise4`, noise only (20) | Normal | 1.12 | 1.13 | 1.10 | 0.029 s |

Ratios to `c4c6f53`. The added work is the stage: one baseband rebuild per
submode with candidates left and one whole-frame demodulation per candidate the ordinary passes
left (how it splits between the two was not measured). As a ratio it is
largest where the rest of the decode is cheapest (noise only: 26 ms to 29 ms
per 15 s period).
Both builds decode the same right frames and no wrong frames on these sets,
with and without tracking.

## The repository's own checks

The checks in `.github/workflows/ci.yml` and
`.github/workflows/desktop-interoperability.yml`, run on Linux:

- Build, Debug and Release: 0 warnings.
- CTest, Debug and Release: 41 of 41 tests pass, including
  `js8core-spread-reading` and `js8core-wav-tracking-tool`.
- Reference decode counts (`kReference` in `tools/wav_decode_test.cpp`),
  modes A and E, Debug and Release: pass.
- Coherent likelihood WAV regression, Debug and Release: pass.
- Tracking checks on the reference recordings (`--tracking both`, plain,
  with `--wrap`, and with `--tracked-sic --deep-sync`, modes A and E), Debug
  and Release: pass.
- Package smoke test, Debug and Release: pass.
- Desktop comparison (`tools/reference/compare_wav_results.py`, 3 Hz,
  0.15 s, 6 dB, quality 0.30, `--adaptive-sic --deep-sync` records,
  `--expected-core-only tools/reference/expected_core_only.tsv`): PASS, 8 WAV
  files and all 30 expected records matched.

## Not tested

- Fast-fading sets at Slow speed.
- Tracking on for the 36 sets without both drift and clock offset.
- Live on-air audio with this branch alone.
- Speed on a phone.
