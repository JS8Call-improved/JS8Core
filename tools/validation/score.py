#!/usr/bin/env python3
"""Decode validation sets and count frames against each set's truth.tsv.

Decode:   score.py decode <js8core-wav-decode-test> <sets dir> <results dir> [set ...]
          [-- <extra decoder options, e.g. --tracking both>]
          Saves <results dir>/<set>.tsv (one line per decoded frame: file, frame hex)
          and prints, per set: frames sent, right, wrong, and for the real-traffic
          sets whole messages sent and complete.
Compare:  score.py compare <sets dir> <results dir A> <results dir B> [set ...]
          Prints, per set and in total: right frames A and B, gained, lost, wrong A and B.

Right = a decoded frame listed in truth.tsv for that file; wrong = any other
decoded frame. Noise-only sets send nothing, so every decode there is wrong.
A real-traffic message is complete when all its frames were decoded.
The decoder mode (A Normal, B Fast, C Turbo, E Slow) comes from sets.txt.
"""
import collections, concurrent.futures, os, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parent
MODES = {"normal": "A", "fast": "B", "turbo": "C", "slow": "E"}


def set_list():
    sets = {}
    for line in open(HERE / "sets.txt"):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        name, gen, seed, *opts = line.split()
        speed = next((o.split("=", 1)[1] for o in opts if o.startswith("speed=")), "normal")
        sets[name] = (MODES[speed], "noise" in opts)
    return sets


def truth(set_dir):
    frames, messages = set(), collections.defaultdict(set)
    for line in open(set_dir / "truth.tsv"):
        c = line.rstrip("\n").split("\t")
        frames.add((c[0], c[1]))
        if len(c) > 6:
            messages[(c[2], c[6])].add((c[0], c[1]))
    return frames, messages


def decode(binary, sets_dir, results, names, extra):
    sets = set_list()
    results.mkdir(parents=True, exist_ok=True)

    def run(job):
        mode, wav = job
        out = subprocess.run([binary, *extra, "--records", mode, str(wav)],
                             capture_output=True, text=True).stdout
        return wav.name, sorted({l.split("\t")[-1] for l in out.splitlines() if l.startswith("RECORD")})

    with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as pool:
        for name in names or sets:
            mode, noise = sets[name]
            set_dir = sets_dir / name
            wavs = sorted(set_dir.glob("*.wav"))
            got = set()
            with open(results / f"{name}.tsv", "w") as out:
                for wav, frames in pool.map(run, [(mode, w) for w in wavs]):
                    for frame in frames:
                        out.write(f"{wav}\t{frame}\n")
                        got.add((wav, frame))
            sent, messages = truth(set_dir)
            if noise:
                print(f"{name}\tfiles {len(wavs)}\twrong {len(got)}", flush=True)
                continue
            line = f"{name}\tsent {len(sent)}\tright {len(got & sent)}\twrong {len(got - sent)}"
            if messages:
                line += f"\tmessages {len(messages)}\tcomplete {sum(f <= got for f in messages.values())}"
            print(line, flush=True)


def load(path):
    return {tuple(l.rstrip("\n").split("\t")) for l in open(path)}


def compare(sets_dir, a, b, names):
    total = collections.Counter()
    print("set\tright A\tright B\tgained\tlost\twrong A\twrong B")
    for name in names or set_list():
        if not (a / f"{name}.tsv").exists() or not (b / f"{name}.tsv").exists():
            continue
        sent, _ = truth(sets_dir / name)
        ga, gb = load(a / f"{name}.tsv"), load(b / f"{name}.tsv")
        row = collections.Counter(right_a=len(ga & sent), right_b=len(gb & sent),
                                  gained=len((gb - ga) & sent), lost=len((ga - gb) & sent),
                                  wrong_a=len(ga - sent), wrong_b=len(gb - sent))
        total.update(row)
        print(name, *(row[k] for k in ("right_a", "right_b", "gained", "lost", "wrong_a", "wrong_b")), sep="\t")
    print("total", *(total[k] for k in ("right_a", "right_b", "gained", "lost", "wrong_a", "wrong_b")), sep="\t")


def main(argv):
    extra = []
    if "--" in argv:
        extra = argv[argv.index("--") + 1:]
        argv = argv[:argv.index("--")]
    if len(argv) >= 4 and argv[0] == "decode":
        decode(argv[1], pathlib.Path(argv[2]), pathlib.Path(argv[3]), argv[4:], extra)
    elif len(argv) >= 4 and argv[0] == "compare":
        compare(pathlib.Path(argv[1]), pathlib.Path(argv[2]), pathlib.Path(argv[3]), argv[4:])
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main(sys.argv[1:])
