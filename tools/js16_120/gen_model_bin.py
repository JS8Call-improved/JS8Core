#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the JS8Core JS16/JS32 120 revision 2 model from radio and CC0 text.

J8NXMDL1 followed by u32 format version 2; length-prefixed alphabet; u64
lexical total; string pool; character n-gram, LEX, and TAIL prefix counts;
word-pair counts; and conditional continuation weights. Each section starts
with its u32 record count. Strings are u32 byte length plus ASCII bytes. All
integers are little-endian. LEX and TAIL records have a u32 key ID and a u32
count of (u8 symbol, u32 count) entries. Pair records are three u32s (two
word IDs and a count). Continuation records have a u32 context ID and a u32
count of (u32 word ID, u32 weight) entries.
"""

import argparse
from collections import Counter, defaultdict
import gzip
import hashlib
from itertools import product
from pathlib import Path
import re
import struct
import zlib

ALPHABET = ' ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.,?!\'/-+():;@&=%#*$[]<>_"'
HERE = Path(__file__).resolve().parent
TOKEN = re.compile(r"[A-Z]+(?:'[A-Z]+)*")


def training_lines(path):
    lines = (line.strip() for line in path.read_text(encoding="ascii").splitlines())
    return [line for line in lines if line and not line.startswith("#")]


def radio_templates(path):
    for line in training_lines(path):
        parts = re.split(r"\{([^{}]+)\}", line)
        choices = [[part] if i % 2 == 0 else part.split("|") for i, part in enumerate(parts)]
        for expansion in product(*choices):
            yield "".join(expansion)


def build_model(destination):
    ng = defaultdict(Counter)
    words = Counter()
    pairs = Counter()
    continuations = defaultdict(Counter)

    def observe(message, weight):
        if set(message) - set(ALPHABET):
            raise ValueError(f"training message outside the codec alphabet: {message!r}")
        # The reserved prefix keeps message starts separate from the same
        # character sequence occurring inside a message.
        for i, symbol in enumerate(message[:6]):
            ng["\x01" + message[:i]][symbol] += weight
        for i, symbol in enumerate(message):
            for length in range(min(i, 5) + 1):
                ng[message[i - length:i]][symbol] += weight

        # Word contexts do not cross sentence boundaries or bridge callsigns.
        for sentence in re.split(r"[.?!]", message):
            history = []
            for token in sentence.split():
                word = token.strip(",;:()\"'")
                if not TOKEN.fullmatch(word):
                    history.clear()
                    continue
                words[word] += weight
                if history:
                    pairs[history[-1], word] += weight
                for length in range(1, len(history) + 1):
                    continuations[" ".join(history[-length:])][word] += weight
                history = [*history[-1:], word]

    with gzip.open(HERE / "tatoeba_cc0_en.txt.gz", "rt", encoding="ascii") as corpus:
        for sentence in corpus:
            observe(sentence.rstrip("\n"), 1)
    for message in training_lines(HERE / "training.txt"):
        observe(message, 12)
    for message in radio_templates(HERE / "training_templates.txt"):
        observe(message, 1)

    # Very rare entries add little predictive mass and dominate the size of
    # the serialized tables.
    ng = {key: counts for key, counts in ng.items() if counts.total() >= 3}
    words = {word: count for word, count in words.items() if count >= 2}
    pairs = {(a, b): n for (a, b), n in pairs.items() if n >= 3}
    lex = defaultdict(Counter)
    tail = defaultdict(Counter)
    for word, count in words.items():
        for i, symbol in enumerate(word + " "):
            lex[word[:i]][symbol] += count
            for length in range(1, min(i, 4) + 1):
                tail[word[i - length:i]][symbol] += min(count, 20000)

    # Reserve probability mass for the base predictor, especially when a
    # context has only a handful of observations.
    weights = {}
    for key, counts in continuations.items():
        support = counts.total()
        if support >= 4:
            weights[key] = {
                word: 800000 * count // (support + 12)
                for word, count in counts.items() if count >= 2
            }
    weights = {key: entries for key, entries in weights.items() if entries}

    strings = set(ng) | lex.keys() | tail.keys() | weights.keys() | words.keys()
    strings.update(word for pair in pairs for word in pair)
    strings.update(word for entries in weights.values() for word in entries)
    ordered = sorted(strings)
    ids = {text: index for index, text in enumerate(ordered)}

    out = bytearray(b"J8NXMDL1")

    def u32(*values):
        out.extend(struct.pack("<" + "I" * len(values), *values))

    def string(text):
        data = text.encode("ascii")
        u32(len(data))
        out.extend(data)

    u32(2)
    string(ALPHABET)
    out.extend(struct.pack("<Q", lex[""].total()))
    u32(len(ordered))
    for text in ordered:
        string(text)

    for table in (ng, lex, tail):
        u32(len(table))
        for key, counts in sorted(table.items()):
            u32(ids[key], len(counts))
            for symbol, count in sorted(counts.items()):
                out.append(ord(symbol))
                u32(count)

    u32(len(pairs))
    for (first, second), count in sorted(pairs.items()):
        u32(ids[first], ids[second], count)

    u32(len(weights))
    for key, entries in sorted(weights.items()):
        u32(ids[key], len(entries))
        for word, weight in sorted(entries.items()):
            u32(ids[word], weight)

    destination.write_bytes(out)
    print(f"{len(out)} bytes, CRC-32 {zlib.crc32(out):08x}, "
          f"SHA-256 {hashlib.sha256(out).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path)
    args = parser.parse_args()
    build_model(args.destination)


if __name__ == "__main__":
    main()
