#!/usr/bin/env python3
"""What does each part of the ghost-line predictor contribute?

    python3 ablate.py ghostline.c FILE...

Builds variants of the source with one idea switched off, then prints the total
compressed size of the files for each. Every result is round-trip checked.
"""
import os, subprocess, sys, tempfile

# column alignment only: the cursor just steps forward, never re-synchronises
NO_RESYNC = ("    int j = a->j, hit = j < n && r[j] == c;\n    if (hit) {",
             "    int j = a->j, hit = j < n && r[j] == c;\n    if (1) {")
# keep simply the last 16 lines: no near-duplicate replacement
PLAIN_CACHE = ("    if (best >= 0 && best_hits * 2 >= line_len) {", "    if (0) {")

VARIANTS = [  # label, source patches, compress options
    ("full design", [], []),
    ("without numeric extrapolation", [], ["--no-extrap"]),
    ("without delimiter resync", [NO_RESYNC], []),
    ("plain last-16-lines cache", [PLAIN_CACHE], []),
    ("all three removed", [NO_RESYNC, PLAIN_CACHE], ["--no-extrap"]),
    ("no ghost lines at all", [], ["--no-ghost"]),
]


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    source, files = open(sys.argv[1]).read(), sys.argv[2:]
    with tempfile.TemporaryDirectory() as tmp:
        for n, (label, patches, opts) in enumerate(VARIANTS):
            text = source
            for old, new in patches:
                if text.count(old) != 1:
                    sys.exit(f"patch for '{label}' no longer matches the source")
                text = text.replace(old, new)
            c_file, exe = os.path.join(tmp, f"v{n}.c"), os.path.join(tmp, f"v{n}")
            with open(c_file, "w") as f:
                f.write(text)
            subprocess.run([os.environ.get("CC", "cc"), "-O3", "-static", "-o", exe, c_file], check=True)
            total = 0
            for name in files:
                with open(name, "rb") as f:
                    data = f.read()
                z = subprocess.run([exe, "c", *opts], input=data, capture_output=True, check=True).stdout
                back = subprocess.run([exe, "d"], input=z, capture_output=True, check=True).stdout
                if back != data:
                    sys.exit(f"ROUND TRIP FAILED: {label} on {name}")
                total += len(z)
            print(f"{label:32s} {total:9d}", flush=True)


if __name__ == "__main__":
    main()
