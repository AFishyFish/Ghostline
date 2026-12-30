#!/usr/bin/env python3
"""Losslessness and error-handling tests.   python3 test.py ./ghostline [--quick]

Every input is generated here, so no data files are needed. Exit status 0 means
all checks passed. Also usable on a sanitizer build:
  cc -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all ghostline.c
"""
import os, random, subprocess, sys, tempfile

BIN = os.path.abspath(sys.argv[1])
QUICK = "--quick" in sys.argv
ENV = dict(os.environ, ASAN_OPTIONS="exitcode=99", UBSAN_OPTIONS="exitcode=98:print_stacktrace=1")
CHECKS = 0
FAILURES = []


def check(ok, what):
    global CHECKS
    CHECKS += 1
    if not ok:
        FAILURES.append(what)
        print("FAIL:", what)


def run(args, data=None):
    p = subprocess.run([BIN, *args], input=data, capture_output=True, env=ENV, timeout=600)
    if p.returncode not in (0, 1, 2) or b"Sanitizer" in p.stderr or b"runtime error" in p.stderr:
        check(False, f"crash or sanitizer report: {args} rc={p.returncode} {p.stderr[:400]!r}")
    return p


def roundtrip(name, data, opts=()):
    c = run(["c", *opts], data)
    check(c.returncode == 0, f"compress {name} {opts}: {c.stderr[:200]!r}")
    d = run(["d"], c.stdout)
    check(d.returncode == 0 and d.stdout == data, f"round trip {name} {opts}: {d.stderr[:200]!r}")
    return c.stdout


def log_like(rng, lines, shapes):
    words = ["open", "close", "read", "write", "user", "job", "error", "ok", "node", "disk"]
    forms = []
    for _ in range(shapes):
        parts = []
        for _ in range(rng.randint(1, 8)):
            parts.append(rng.choice(["W", "N", "Z", "H"] + words))
        forms.append((rng.choice([" ", ",", ": ", "\t", "|"]), parts))
    counter, out = 0, []
    for i in range(lines):
        sep, parts = rng.choice(forms)
        row = []
        for p in parts:
            if p == "W":
                row.append(rng.choice(words))
            elif p == "N":
                row.append(str(rng.randrange(10 ** rng.randint(1, 22))))
            elif p == "Z":
                counter += rng.choice([0, 1, 1, 1, -3])
                row.append("%05d" % max(counter, 0))
            elif p == "H":
                row.append("%x-%d.%d" % (rng.getrandbits(32), i, rng.randrange(100)))
            else:
                row.append(p)
        out.append(sep.join(row) + rng.choice(["\n", "\n", "\n", "\r\n", ""]))
    return "".join(out).encode()


def fixed_cases():
    rng = random.Random(1)
    yield "empty", b""
    for b in (0, 10, 48, 97, 255):
        yield f"one byte {b}", bytes([b])
    yield "two bytes", b"\n\n"
    yield "every byte value", bytes(range(256)) * 20
    yield "only newlines", b"\n" * 5000
    yield "zeros without newline", bytes(100_000)
    for n in (510, 511, 512, 513, 514, 5120):
        yield f"line length {n}", (b"x" * (n - 1) + b"\n") * 5 + b"tail"
        yield f"digit line length {n}", (b"7" * (n - 1) + b"\n") * 5
    yield "huge digit runs", b"".join(b"id " + b"9" * k + b"\n" for k in (17, 18, 19, 20, 100, 1000)) * 4
    yield "18-digit extremes", (b"v=999999999999999999\nv=000000000000000000\n" * 50)
    yield "falling counter", "".join(f"left {n} of {n * 7}\n" for n in range(1500, -1, -7)).encode()
    yield "rollover", "".join(f"t={n:03d};u={n}\n" for n in range(950, 1100)).encode()
    yield "identical lines", b"2026-01-01 00:00:00 INFO heartbeat ok\n" * 3000
    yield "many shapes", log_like(rng, 1500, 90)
    yield "utf-8", ("żółć 東京 Ωμέγα naïve café – " * 40 + "\n").encode() * 30
    yield "random bytes", bytes(rng.getrandbits(8) for _ in range(100_000))
    yield "random with newlines", bytes(rng.choice(b"01\n ,:ab\xff\x00") for _ in range(60_000))


def main():
    rng = random.Random(2)
    variants = [(), ("--fast",), ("--no-ghost",), ("--no-extrap",), ("--no-match",),
                ("--no-ghost", "--no-match"), ("--fast", "--no-ghost"), ("-L", "14"), ("-L", "22", "--fast")]

    for name, data in fixed_cases():
        for opts in variants[:2] if QUICK else variants:
            z = roundtrip(name, data, opts)
        if name == "random bytes":
            z = run(["c"], data).stdout
            check(len(z) <= len(data) * 1.02 + 32, f"expansion on random data too large: {len(data)} -> {len(z)}")

    # many small randomly structured inputs
    for i in range(60 if QUICK else 600):
        data = log_like(rng, rng.randint(0, 60), rng.randint(1, 30))
        roundtrip(f"fuzz {i}", data, rng.choice(variants))

    # one larger input at the smallest level: exercises table eviction and history wrap-around
    big = log_like(rng, 20_000, 40)
    roundtrip("large, tiny memory", big, ("-L", "14"))

    # damaged streams must be rejected (or still decode to exactly the original)
    original = log_like(random.Random(3), 8, 3)
    for opts in ((), ("--fast",)):
        z = run(["c", *opts], original).stdout
        for n in range(len(z)):
            p = run(["d"], z[:n])
            check(p.returncode == 1, f"truncation to {n} of {len(z)} accepted {opts}")
        for i in range(0, len(z) * 8, 7 if QUICK else 1):
            bad = bytearray(z)
            bad[i // 8] ^= 1 << (i % 8)
            p = run(["d"], bytes(bad))
            check(p.returncode == 1 or p.stdout == original, f"bit flip {i} gave wrong output with rc=0 {opts}")
        check(run(["d"], z + b"x").returncode == 1, "trailing data accepted")
        for i in range(20 if QUICK else 200):
            junk = z[:6] + bytes(rng.getrandbits(8) for _ in range(rng.randint(0, 80)))
            check(run(["d"], junk).returncode == 1, f"garbage stream {i} accepted")
    check(run(["d"], b"not a stream at all").returncode == 1, "bad magic accepted")

    # file handling
    with tempfile.TemporaryDirectory() as tmp:
        src, z, out = (os.path.join(tmp, n) for n in ("src", "src.gln", "out"))
        with open(src, "wb") as f:
            f.write(original)
        check(run(["c", src, z]).returncode == 0, "compress to file")
        check(run(["d", z, out]).returncode == 0 and open(out, "rb").read() == original, "decompress to file")
        check(run(["d", z, out]).returncode == 1, "overwrote an existing file without --force")
        check(run(["d", "--force", z, out]).returncode == 0, "--force")
        check(run(["c", "--force", src, src]).returncode == 1 and open(src, "rb").read() == original,
              "input == output must be refused and leave the input intact")
        with open(z, "r+b") as f:
            f.seek(-1, os.SEEK_END)
            last = f.read(1)[0]
            f.seek(-1, os.SEEK_END)
            f.write(bytes([last ^ 1]))
        os.remove(out)
        check(run(["d", z, out]).returncode == 1 and not os.path.exists(out), "partial output left after error")
        check(run(["c", "-L", "99", src]).returncode == 1, "bad level accepted")

    print(f"{CHECKS} checks, {len(FAILURES)} failures")
    sys.exit(1 if FAILURES else 0)


if __name__ == "__main__":
    main()
