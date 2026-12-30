#!/usr/bin/env python3
"""Compare ghostline with common compressors on your own files.

    python3 bench.py ./ghostline FILE... [--json results.json]

For every file: compressed size, with a byte-exact round trip check.
For speed and peak RAM: compress and decompress all the files joined together,
best of three. Needs GNU time (/usr/bin/time); tools not installed are skipped.
"""
import json, math, os, re, shutil, subprocess, sys, tempfile, time

TIME = "/usr/bin/time"


def stream_tool(comp, dec):
    return {"comp": lambda src, z: (comp + [src], z), "dec": lambda z, out: (dec + [z], out),
            "size": os.path.getsize, "exe": comp[0]}


def ghostline(binary, *opts):
    return {"comp": lambda src, z: ([binary, "c", "--force", *opts, src, z], None),
            "dec": lambda z, out: ([binary, "d", "--force", z, out], None),
            "size": os.path.getsize, "exe": binary}


def ppmd(mem, order):
    def packed_size(z):  # payload only, without the .7z container
        info = subprocess.run(["7z", "l", "-slt", z], check=True, capture_output=True, text=True).stdout
        return int(re.findall(r"^Packed Size = (\d+)", info, re.M)[-1])

    def comp(src, z):
        if os.path.exists(z):
            os.remove(z)
        return ["7z", "a", "-t7z", "-mmt=1", f"-m0=PPMd:mem={mem}:o={order}", z, src], os.devnull

    return {"comp": comp, "dec": lambda z, out: (["7z", "x", "-so", z], out), "size": packed_size, "exe": "7z"}


def measure(cmd, stdout):
    """Run cmd; return (wall seconds, peak RSS in KiB)."""
    with tempfile.NamedTemporaryFile("r") as report, open(stdout or os.devnull, "wb") as sink:
        start = time.perf_counter()
        subprocess.run([TIME, "-f", "%M", "-o", report.name, *cmd], stdout=sink, stderr=subprocess.PIPE, check=True)
        seconds = time.perf_counter() - start
        kib = report.read().split()[-1]
    return seconds, int(kib)


def same(a, b):
    with open(a, "rb") as f, open(b, "rb") as g:
        return f.read() == g.read()


def main():
    args = sys.argv[1:]
    out_json = None
    if "--json" in args:
        i = args.index("--json")
        out_json = args[i + 1]
        del args[i:i + 2]
    if len(args) < 2:
        sys.exit(__doc__)
    binary, files = os.path.abspath(args[0]), args[1:]
    tools = {
        "ghostline (default, L17)": ghostline(binary),
        "ghostline -L 14": ghostline(binary, "-L", "14"),
        "ghostline -L 20": ghostline(binary, "-L", "20"),
        "ghostline --fast": ghostline(binary, "--fast"),
        "  without extrapolation": ghostline(binary, "--no-extrap"),
        "  without ghost lines": ghostline(binary, "--no-ghost"),
        "gzip -9": stream_tool(["gzip", "-9", "-c"], ["gzip", "-d", "-c"]),
        "bzip2 -9": stream_tool(["bzip2", "-9", "-c"], ["bzip2", "-d", "-c"]),
        "xz -0": stream_tool(["xz", "-0", "-T1", "-c"], ["xz", "-d", "-T1", "-c"]),
        "xz -9": stream_tool(["xz", "-9", "-T1", "-c"], ["xz", "-d", "-T1", "-c"]),
        "zstd -19": stream_tool(["zstd", "-19", "--single-thread", "-q", "-c"], ["zstd", "-d", "-q", "-c"]),
        "brotli -11": stream_tool(["brotli", "-q", "11", "-c"], ["brotli", "-d", "-c"]),
        "PPMd 512 KB, o5": ppmd("512k", 5),
        "PPMd 16 MB, o16": ppmd("16m", 16),
    }
    sizes_in = [os.path.getsize(f) for f in files]
    results = {}
    with tempfile.TemporaryDirectory() as tmp:
        z, out, joined = (os.path.join(tmp, n) for n in ("z.7z", "out", "joined"))
        with open(joined, "wb") as f:
            for name in files:
                with open(name, "rb") as g:
                    shutil.copyfileobj(g, f)
        total_mb = os.path.getsize(joined) / 1e6
        for label, tool in tools.items():
            if not shutil.which(tool["exe"]):
                continue
            sizes = []
            for src in files:
                measure(*tool["comp"](src, z))
                sizes.append(tool["size"](z))
                measure(*tool["dec"](z, out))
                if not same(src, out):
                    sys.exit(f"ROUND TRIP FAILED: {label} on {src}")
            runs = []
            for _ in range(3):  # best of three; RAM is the largest seen
                c_s, c_kib = measure(*tool["comp"](joined, z))
                d_s, d_kib = measure(*tool["dec"](z, out))
                runs.append((c_s, d_s, c_kib, d_kib))
            c_s, d_s = min(r[0] for r in runs), min(r[1] for r in runs)
            c_kib, d_kib = max(r[2] for r in runs), max(r[3] for r in runs)
            if not same(joined, out):
                sys.exit(f"ROUND TRIP FAILED: {label} on the joined file")
            results[label] = {
                "out": sum(sizes), "ratio": sum(sizes_in) / sum(sizes), "sizes": sizes,
                "geomean": math.exp(sum(math.log(i / o) for i, o in zip(sizes_in, sizes)) / len(sizes)),
                "c_s": c_s, "d_s": d_s, "c_mbs": total_mb / c_s, "d_mbs": total_mb / d_s,
                "c_mib": c_kib / 1024, "d_mib": d_kib / 1024,
            }
    print(f"{len(files)} files, {sum(sizes_in)} bytes")
    print(f"{'compressor':26s} {'bytes':>9s} {'ratio':>6s} {'geomean':>7s} {'comp MB/s':>9s} {'dec MB/s':>8s} {'comp MiB':>8s} {'dec MiB':>7s}")
    for label, r in results.items():
        print(f"{label:26s} {r['out']:9d} {r['ratio']:6.2f} {r['geomean']:7.2f} {r['c_mbs']:9.2f} {r['d_mbs']:8.2f} {r['c_mib']:8.1f} {r['d_mib']:7.1f}")
    if out_json:
        with open(out_json, "w") as f:
            json.dump({"files": [os.path.basename(f) for f in files], "sizes_in": sizes_in, "results": results}, f, indent=1)


if __name__ == "__main__":
    main()
