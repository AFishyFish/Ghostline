# ghostline: a low-RAM, line-aware compressor (prototype)

**Verdict.** The efficiency justifies the overhead for line-oriented data (logs, CSV, JSON) that is written once and rarely read, where about 1 MiB of RAM is the budget. It does not for data that is read often, or for general files.

## Method

Machine-written text repeats the shape of earlier lines, and some of its numbers move in regular steps.

1. **Line cache.** 16 earlier lines of up to 512 bytes. A near-duplicate replaces its predecessor.
2. **Ghost copy.** Each cached line has a twin in which every number is advanced by its last step (`t=1005` after `t=1000` becomes `t=1010`).
3. **Cursors with resync.** A cursor walks each copy as the current line is coded and jumps to the matching delimiter when field widths differ.
4. **Soft prediction.** The previous line, its ghost and the best-scoring cursor feed a small binary context-mixing coder, alongside five byte contexts and a short-history match model.

The data itself is never transformed, so a bad guess costs bits and cannot corrupt it.

**How new is it?** The coder, counters, mixer and match model are standard PAQ/lpaq techniques, and predicting from the row above is an old record-model idea. The ghost copies, resync and shape-keyed cache are what I added. A brief search did not turn up that combination, which is not proof that it is new.

## Use

    cc -O3 -static -o ghostline ghostline.c          # Linux/POSIX
    ./ghostline c app.log app.gln
    ./ghostline d app.gln app.log
    ./ghostline c < app.log | ./ghostline d > copy.log

| Option | Meaning |
|---|---|
| `-L 14..22` | memory level (default 17). About 117 KB of model state at 14, 404 KB at 17, 2.7 MB at 20 |
| `--fast` | try one yes/no first when a predictor has just been right; full coding only on a miss |
| `--no-ghost`, `--no-extrap`, `--no-match` | switch parts off for comparison |
| `-v` | report sizes, model memory and peak RSS |

Stream: `GLN1`, level, flags, arithmetic-coded body, CRC-32 of the original.

## How it was evaluated

Design choices were made on 7 development files (LogHub Apache, HDFS and Linux samples; an Apache access log; taxis.csv; airports.csv; asyncio source), with a synthetic sensor CSV as an extra check on extrapolation. PPMd's order was chosen on the same 7 files. The code was then frozen and run on 25 other files. The default level is the smallest that beat gzip, bzip2, xz, zstd and brotli on the development total.

### Compression ratio on held-out files (original ÷ compressed, higher is better)

| Compressor | 14 logs, 10.8 MB | 8 CSV/JSON, 3.7 MB | source, docs, binary, 2.6 MB |
|---|--:|--:|--:|
| **ghostline** (default, `-L 17`) | 30.93 | 10.13 | 3.01 |
| ghostline `-L 14` | 23.26 | 9.21 | 2.49 |
| ghostline `-L 20` | 32.92 | 10.22 | 3.37 |
| ghostline `--fast` | 28.04 | 7.74 | 2.84 |
| gzip -9 | 14.85 | 5.05 | 2.60 |
| bzip2 -9 | 21.53 | 7.31 | 2.95 |
| xz -0 | 16.46 | 5.03 | 2.77 |
| xz -9 | 18.23 | 6.94 | 3.18 |
| zstd -19 | 20.04 | 6.32 | 3.03 |
| brotli -11 | 21.60 | 6.64 | 3.18 |
| PPMd 512 KB (7-Zip, order 5) | 22.60 | 7.86 | 3.10 |
| PPMd 16 MB (7-Zip, order 16) | 26.52 | 7.27 | 3.47 |

On 1 MB of random bytes the output grows by 0.16%.

### Speed and peak RAM (the 14 logs joined, single thread, best of 3)

| Compressor | compress MB/s | decompress MB/s | peak RAM, compress (MiB) | peak RAM, decompress (MiB) |
|---|--:|--:|--:|--:|
| **ghostline** (default, `-L 17`) | 1.3 | 1.2 | 1.0 | 1.0 |
| ghostline `-L 14` | 1.2 | 1.1 | 0.7 | 0.7 |
| ghostline `-L 20` | 1.2 | 1.1 | 3.2 | 3.2 |
| ghostline `--fast` | 4.2 | 4.0 | 1.0 | 1.0 |
| gzip -9 | 36.6 | 273.2 | 2.1 | 1.8 |
| bzip2 -9 | 8.4 | 52.3 | 7.9 | 5.1 |
| xz -0 | 75.2 | 243.5 | 4.8 | 2.3 |
| xz -9 | 6.8 | 249.5 | 144.9 | 12.3 |
| zstd -19 | 2.0 | 799.9 | 91.9 | 11.9 |
| brotli -11 | 0.5 | 709.3 | 120.6 | 13.8 |
| PPMd 512 KB (7-Zip, order 5) | 67.5 | 58.5 | 7.5 | 6.5 |
| PPMd 16 MB (7-Zip, order 16) | 52.2 | 39.6 | 22.9 | 22.1 |

Read the RAM columns with care:

- ghostline is statically linked; the other tools are the system's dynamically linked ones. 7-Zip's figures include the whole program.
- Like for like, a minimal static zlib (gzip -9) program used 0.89 MiB to compress and 0.64 MiB to decompress. ghostline used 0.95-0.96 MiB at level 17 and 0.70 MiB at level 14. **At its default level it does not undercut gzip on RAM.** At level 14 it does when compressing, not when decompressing.
- An empty static C program takes 0.57 MiB and `python3 -c pass` 11.2 MiB, which is why the prototype is in C.

## What each part contributes (compressed bytes, held-out files)

| Variant | logs | CSV/JSON | other |
|---|--:|--:|--:|
| full design | 348,394 | 360,880 | 872,802 |
| without numeric extrapolation | 351,159 (+0.8%) | 373,224 (+3.4%) | 872,797 (-0.0%) |
| without delimiter resync | 349,273 (+0.3%) | 374,236 (+3.7%) | 871,498 (-0.1%) |
| plain last-16-lines cache | 343,948 (-1.3%) | 359,706 (-0.3%) | 871,855 (-0.1%) |
| all three removed | 350,254 (+0.5%) | 385,135 (+6.7%) | 869,520 (-0.4%) |
| no ghost lines at all | 422,792 (+21.4%) | 419,411 (+16.2%) | 881,071 (+0.9%) |

- Predicting from earlier lines is what pays: without it, logs grow by 21% and tables by 16%.
- On logs, a stripped-down version (column alignment, plain cache, no extrapolation) does almost as well as the full design.
- Extrapolation matters on regular time series: output is 30-33% smaller on the two temperature files, 19% on sea-ice and 10% on weather. Elsewhere it adds little (at most 8% on any one log, 0.8% on the log total).
- The shape-keyed cache did not hold up: it helped by 0.2% on development files and hurts held-out logs by 1.3%. I left it in so that the code matches the figures.

## Does the efficiency justify the overhead?

**Gain.** Logs come out 14% smaller than the best rival tried (PPMd 16 MB) and 52% smaller than gzip -9. CSV/JSON comes out 22% smaller than the best rival (PPMd 512 KB). File by file it beats every rival on 12 of 14 logs and 6 of 8 tables. Even `-L 14` beats all rivals on CSV/JSON, and all but PPMd 16 MB on logs. On source, documentation and binaries it loses: 6% larger than xz -9 or brotli -11, 15% larger than PPMd 16 MB.

**Cost.** Around 1.2 MB/s in both directions. Compression is slower than zstd -19 (2.0 MB/s) and xz -9 (6.8) but faster than brotli -11 (0.5). Decompression is roughly 35 to 700 times slower than the other tools. Ghost lines themselves add about half again to the run time.

**One-off transfer** (compress, send, decompress; times measured on this machine):

| Beats … end to end when the link is slower than | logs | CSV/JSON |
|---|--:|--:|
| gzip -9 | 22 KB/s | 64 KB/s |
| bzip2 -9 | 9 KB/s | 23 KB/s |
| xz -9 | 15 KB/s | 38 KB/s |
| zstd -19 | 15 KB/s | 48 KB/s |
| brotli -11 | any speed | 1584 KB/s |
| PPMd 512 KB, o5 | 7 KB/s | 17 KB/s |

brotli's row mostly reflects how slow level 11 is to compress.

So it suits slow or metered links and cold archives. Something compressed once and read many times should use zstd or brotli.

## Optimizations

Applied and measured:

- Leave-one-out pruning cut 12 contexts to 5 (and one of 4 weight sets): 2-3% smaller output and about 40% less run time on development files.
- `--fast`: over 3x faster on logs for 10% larger output; on CSV/JSON about 2x faster and 31% larger.

Tried without a worthwhile gain: vectorized clones of the mixer, `-march=native`, a profile-guided build.

Ideas not built:

- Use the plain 16-line cache.
- Turn extrapolation off per stream when numbers show no regular step.
- Keep only the few best cursors after the first bytes of a line.
- A hand-written 16-bit SIMD mixer.
- A build without libc, to get under the C runtime's RAM floor.
- Detect the record separator, for minified JSON or fixed-width binary records.
- Calendar-aware carry for timestamps (59 then 00).

## Limitations

- Largest single file tested was 7 MB (10.8 MB joined). Nothing at GB scale.
- Not compared with log-specific compressors.
- Decompression needs as much RAM and time as compression.
- The checksum is at the end, so damage may be reported only after output has been written. A partial output file is deleted; a pipe may already have received data.
- One thread, no random access, format not stable, not hardened against hostile input.

## Reproducing

    python3 test.py ./ghostline                    # round trips, edge cases, damaged streams
    python3 bench.py ./ghostline FILE...           # needs GNU time; skips missing tools
    python3 ablate.py ghostline.c FILE...          # the contribution table

Test data: [LogHub](https://github.com/logpai/loghub) `*_2k.log` samples, [elastic/examples](https://github.com/elastic/examples) Apache and nginx logs, [seaborn-data](https://github.com/mwaskom/seaborn-data), `vega_datasets` 0.9.0 from PyPI, the Python 3.13 standard library and `/usr/bin/bash`.
