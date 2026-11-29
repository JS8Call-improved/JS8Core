# Validation audio for the spread reading

The test audio behind `docs/spread-reading-validation.md`: two generators, the
list of sets with their seeds, a script that makes the sets and checks them
against published hashes, and a script that decodes and counts them.

| File | What it is |
|---|---|
| `real_gen.cpp` | Real-traffic generator: one list of 700 messages (heartbeats, CQs, replies, short directed text, relays, ragchew, weather reports) from 40 stations, built into frames by JS8Core's own message builder, sent at one speed per set |
| `synth_gen.cpp` | Generator for random-frame sets: 4 frames per file at set levels, fading, noise only, or crowded |
| `sets.txt` | Every set used in the validation: name, generator, seed, options |
| `sets.sha256` | One hash per set: sha256 of the sorted `sha256sum` list of its files |
| `make_sets.sh` | Makes the sets and checks each against `sets.sha256` |
| `score.py` | Decodes sets with `js8core-wav-decode-test` and counts right and wrong frames against each set's `truth.tsv`; compares two result folders |

Both generators use JS8Core's own modulation path (`legacy_encode`, the
Costas arrays, the varicode frame builder), so the audio is not independent
of JS8Core. Fading is the ITU-R F.1487 two-path (Watterson) model: two paths
of equal average power, each a complex Gaussian gain with a Gaussian Doppler
spectrum (spread = 2 sigma), the second path delayed. Noise is white Gaussian;
levels use the 2500 Hz reference bandwidth.

## Making the sets

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target js8core-real-gen js8core-synth-gen js8core-wav-decode-test
JOBS=4 tools/validation/make_sets.sh build sets            # every set
tools/validation/make_sets.sh build sets itu_hm_s noise4   # some sets
```

Each line of output ends in `same` when the set matches `sets.sha256`.
All sets together are 45 GB (the 48 real-traffic sets; the others are
under 140 MB each). On a 24-core x86-64 PC, four at a time, they took
24 minutes.

Random draws come from raw `std::mt19937` words only (uniform from one
word, Gaussian by Box-Muller), never from the standard distributions,
whose output differs between standard libraries. The hashes were made on
Ubuntu 24.04 x86-64 with GCC 13.3 and glibc 2.39. Sample values also go
through `sin`, `cos`, `exp` and `log`; another math library can round a
rare result differently in the last bit, which can change a hash without
changing the decodes in any measurable way.

The same audio is also published as zip files, one per set, on
https://github.com/RobBobbins/JS8Core/releases/tag/spread-validation-audio.
Each zip holds one folder named after its set. The 12 Slow real-traffic sets
(`rs_*`) are in two parts each (`.part1.zip`, `.part2.zip`, each with the
set's `truth.tsv`); unzip both into the same folder. To check a set after
unzipping, compare this with the set's line in `sets.sha256`:

```sh
cd sets/rn_flat && LC_ALL=C ls | LC_ALL=C sort | xargs sha256sum | sha256sum
```

## Decoding and counting

```sh
python3 tools/validation/score.py decode build/js8core-wav-decode-test sets results/base rn_flat rn_fade
python3 tools/validation/score.py decode build/js8core-wav-decode-test sets results/trk rn_flat_dc -- --tracking both
python3 tools/validation/score.py compare sets results/base results/other
```

The decode mode (Normal A, Fast B, Turbo C, Slow E) comes from `sets.txt`.
A right frame is a decoded frame that `truth.tsv` lists for that file; any
other decoded frame is wrong. Noise-only sets send nothing, so every decode
there is wrong.
