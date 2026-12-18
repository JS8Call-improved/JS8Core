#!/usr/bin/env python3
"""Generate the compact runtime model for the JS16 120 v6 source coder.

The authoritative tables remain the shipped ``model.gz`` and ``speech.gz`` (see
FORMAT.md). This script expands them once, at development time, into a flat
little-endian binary that the C++ library loads without gzip or JSON:

    u32 = little-endian 32-bit
    u64 = little-endian 64-bit
    str = u32 length, then UTF-8 bytes

    "J8NXMDL1" u32 version
    str alphabet
    u64 lex_total
    u32 string_count; str ...
    u32 train_count;  u32 string_id ...
    u32 lex_count;    (u32 key_id, u32 n, n x (u8 byte, u32 count)) ...
    u32 tail_count;   (same encoding) ...
    u32 pair_count;   (u32 a_id, u32 b_id, u32 n) ...
    u32 speech_count; (u32 key_id, u32 n, n x (u32 word_id, u32 weight)) ...

Usage:
    python3 tools/js16_120/gen_model_bin.py MODEL_GZ SPEECH_GZ OUT_BIN
"""
import gzip
import json
import struct
import sys


def main() -> int:
    if len(sys.argv) != 4:
        print(__doc__, file=sys.stderr)
        return 2
    model_path, speech_path, out_path = sys.argv[1:]
    words, pairs, train = json.loads(gzip.decompress(open(model_path, "rb").read()))
    speech_lines = gzip.decompress(open(speech_path, "rb").read()).splitlines()

    alphabet = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,?!'/-+():;@&=%#*$[]<>_\""

    # Rebuild the exact LEX and TAIL counters from v5codec.py.
    lex = {}
    tail = {}
    for word, n in words.items():
        for i, c in enumerate(word + " "):
            lex.setdefault(word[:i], {})
            lex[word[:i]][c] = lex[word[:i]].get(c, 0) + n
            for k in range(1, min(i, 4) + 1):
                key = word[i - k:i]
                tail.setdefault(key, {})
                tail[key][c] = tail[key].get(c, 0) + min(n, 20000)
    lex_total = sum(lex[""].values())

    # speech.gz: key \t JSON list of [word, weight].
    speech = {}
    for line in speech_lines:
        if not line:
            continue
        key, payload = line.split(b"\t", 1)
        speech[key.decode()] = json.loads(payload)

    pool = {}
    ordered = []

    def intern(text):
        if text not in pool:
            pool[text] = len(ordered)
            ordered.append(text)
        return pool[text]

    train_ids = [intern(s) for s in train]
    lex_items = []
    for key, counts in lex.items():
        lex_items.append((intern(key), [(ord(c), v) for c, v in counts.items()]))
    tail_items = []
    for key, counts in tail.items():
        tail_items.append((intern(key), [(ord(c), v) for c, v in counts.items()]))
    pair_items = [(intern(a), intern(b), n) for a, b, n in pairs]
    speech_items = []
    for key, entries in speech.items():
        speech_items.append(
            (intern(key), [(intern(w), int(n)) for w, n in entries])
        )

    out = bytearray()

    def u32(v):
        out.extend(struct.pack("<I", v))

    def u64(v):
        out.extend(struct.pack("<Q", v))

    def string(text):
        data = text.encode()
        u32(len(data))
        out.extend(data)

    out.extend(b"J8NXMDL1")
    u32(1)
    string(alphabet)
    u64(lex_total)

    u32(len(ordered))
    for text in ordered:
        string(text)

    u32(len(train_ids))
    for i in train_ids:
        u32(i)

    u32(len(lex_items))
    for key, counts in lex_items:
        u32(key)
        u32(len(counts))
        for symbol, value in counts:
            out.append(symbol)
            u32(value)

    u32(len(tail_items))
    for key, counts in tail_items:
        u32(key)
        u32(len(counts))
        for symbol, value in counts:
            out.append(symbol)
            u32(value)

    u32(len(pair_items))
    for a, b, n in pair_items:
        u32(a)
        u32(b)
        u32(n)

    u32(len(speech_items))
    for key, entries in speech_items:
        u32(key)
        u32(len(entries))
        for word, weight in entries:
            u32(word)
            u32(weight)

    open(out_path, "wb").write(out)

    symbols = set()
    for text in ordered:
        symbols.update(text)
    print(f"wrote {out_path}: {len(out)} bytes")
    print(f"  strings={len(ordered)} lex={len(lex_items)} tail={len(tail_items)} "
          f"pairs={len(pair_items)} speech={len(speech_items)}")
    print(f"  vocabulary symbols: {''.join(sorted(symbols))!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
