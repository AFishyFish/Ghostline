/*
 * ghostline - a low-memory, line-aware lossless compressor (prototype).
 *
 * Idea: machine-written text repeats the *shape* of earlier lines, and its
 * numbers often move in regular steps. So keep a few earlier lines, plus for
 * each one a "ghost" copy in which every number has already taken its next
 * step. While coding a line, walk a cursor along each copy, re-synchronising on
 * delimiters when field widths differ. What the cursors point at is offered as
 * a *prediction* to a small binary context-mixing coder.
 *
 * Because ghosts only influence probabilities, nothing has to be parsed or
 * reversed: a wrong guess costs bits, never data.
 *
 * The coder, counters, mixer and match model are standard techniques from the
 * PAQ/lpaq family; the ghost-line predictor is the part specific to this tool.
 *
 * Build:  cc -O3 -static -o ghostline ghostline.c        (Linux/POSIX)
 * The model uses integer arithmetic only, so encoder and decoder stay in step
 * across compilers and optimisation levels.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Stream flags, stored in the header so the decoder mirrors the encoder. */
enum { F_MATCH = 1, F_GHOST = 2, F_EXTRAP = 4, F_FAST = 8, F_KNOWN = 15 };

#define NLINES 16   /* cached line shapes                               */
#define LMAX 512    /* bytes remembered per line                        */
#define WINDOW 32   /* how far a delimiter may jump when resyncing      */
#define CLIMIT 15   /* counters stop slowing down after this many hits  */
#define MINLEN 5    /* context length that starts a short-history match */
#define DEFAULT_LEVEL 17
#define MIN_LEVEL 14
#define MAX_LEVEL 22

static int flags = F_MATCH | F_GHOST | F_EXTRAP;
static int level = DEFAULT_LEVEL;

/* ------------------------------------------------------------ errors, I/O */
static const char *created_output;

static void die(const char *msg) {
    fprintf(stderr, "ghostline: %s\n", msg);
    if (created_output) unlink(created_output); /* never leave half a file */
    exit(1);
}

static int ifd = 0, ofd = 1;
static uint8_t ibuf[4096], obuf[4096];
static size_t ilen, ipos, opos;
static uint64_t bytes_in, bytes_out;

static int get_byte(void) {
    if (ipos == ilen) {
        ssize_t r;
        do r = read(ifd, ibuf, sizeof ibuf); while (r < 0 && errno == EINTR);
        if (r < 0) die("read error");
        if (r == 0) return -1;
        ilen = (size_t)r;
        ipos = 0;
        bytes_in += (uint64_t)r;
    }
    return ibuf[ipos++];
}

static void flush_output(void) {
    size_t done = 0;
    while (done < opos) {
        ssize_t r = write(ofd, obuf + done, opos - done);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) die("write error");
        done += (size_t)r;
    }
    bytes_out += opos;
    opos = 0;
}

static void put_byte(int c) {
    obuf[opos++] = (uint8_t)c;
    if (opos == sizeof obuf) flush_output();
}

/* ------------------------------------------------------------------ CRC-32 */
static uint32_t crc_tab[256], crc = 0xFFFFFFFFu;

static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        crc_tab[i] = c;
    }
}

static inline void crc_add(int c) { crc = crc_tab[(crc ^ (uint32_t)c) & 255] ^ (crc >> 8); }

/* ------------------------------------- logistic domain (standard in CM coders) */
static int16_t stretch_tab[4096]; /* inverse of squash */

/* 4096/(1+e^-x) with x = d/256, by interpolation */
static int squash(int d) {
    static const int16_t t[33] = {1,    2,    4,    6,    10,   17,   27,   45,   74,   120,  194,
                                  311,  488,  747,  1102, 1546, 2048, 2550, 2994, 3349, 3608, 3785,
                                  3902, 3976, 4022, 4051, 4069, 4079, 4086, 4090, 4092, 4094, 4095};
    if (d > 2047) d = 2047;
    if (d < -2047) d = -2047;
    int w = d & 127, i = (d >> 7) + 16;
    return (t[i] * (128 - w) + t[i + 1] * w + 64) >> 7;
}

static void logistic_init(void) {
    int next = 0;
    for (int d = -2047; d <= 2047; d++) {
        int v = squash(d);
        while (next <= v) stretch_tab[next++] = (int16_t)d;
    }
    while (next < 4096) stretch_tab[next++] = 2047;
}

/* ----------- adaptive bit counters: 12-bit probability + 4-bit visit count */
#define CNT_INIT 0x8000
static uint32_t rate_tab[16];

static inline int cnt_p(uint16_t v) { return v >> 4; }
static inline int cnt_st(uint16_t v) { return stretch_tab[v >> 4]; }

static inline void cnt_update(uint16_t *v, int bit) {
    int p = *v >> 4, n = *v & 15;
    int diff = (bit ? 4095 : 0) - p; /* step 1/(n+1.5), rounded away from 0 */
    if (diff >= 0) p += (int)(((uint32_t)diff * rate_tab[n] + 65535) >> 16);
    else p -= (int)(((uint32_t)-diff * rate_tab[n] + 65535) >> 16);
    if (n < CLIMIT) n++;
    *v = (uint16_t)((p << 4) | n);
}

/* ----------------------------------------- shared, checksummed context table */
typedef struct {
    uint16_t check;
    uint16_t p[15]; /* binary tree over one nibble */
} Bucket;

static Bucket *buckets;
static uint32_t bucket_mask;

static inline uint32_t mix32(uint32_t h) {
    h ^= h >> 16;
    h *= 0x7FEB352Du;
    h ^= h >> 15;
    h *= 0x846CA68Bu;
    h ^= h >> 16;
    return h;
}

static inline uint32_t hash2(uint32_t a, uint32_t b) { return mix32(a * 0x9E3779B1u ^ (b + 0x7F4A7C15u)); }

static Bucket *find_bucket(uint32_t h) {
    uint16_t check = (uint16_t)((h >> 16) | 1); /* 0 marks an empty bucket */
    uint32_t i = h & bucket_mask;
    if (buckets[i].check == check) return &buckets[i];
    if (buckets[i ^ 1].check == check) return &buckets[i ^ 1];
    if ((buckets[i ^ 1].p[0] & 15) < (buckets[i].p[0] & 15)) i ^= 1; /* evict the less used */
    buckets[i].check = check;
    for (int k = 0; k < 15; k++) buckets[i].p[k] = CNT_INIT;
    return &buckets[i];
}

/* ------------------------------------------------- short-history match model */
static uint8_t *hist;
static uint32_t *match_index;
static uint32_t hist_mask, index_shift, hpos, mptr;
static int mlen, mbyte = -1;
static uint32_t c4, c8, word_hash, mask4; /* rolling byte histories */

static void match_update(int c) {
    hist[hpos & hist_mask] = (uint8_t)c;
    hpos++;
    if (mlen > 0 && hist[mptr & hist_mask] == c) {
        if (mlen < 65535) mlen++;
        mptr++;
    } else {
        mlen = 0;
    }
    uint32_t h = hash2(c4, c8 & (0xFFFFFFFFu >> (8 * (8 - MINLEN)))) >> index_shift;
    if (mlen == 0) {
        uint32_t cand = match_index[h];
        if (cand > 0 && hpos - cand < hist_mask - 64) {
            int l = 0;
            while (l < 32 && (uint32_t)l < cand && hist[(cand - 1 - l) & hist_mask] == hist[(hpos - 1 - l) & hist_mask]) l++;
            if (l >= 2) {
                mlen = l;
                mptr = cand;
            }
        }
    }
    match_index[h] = hpos;
    mbyte = mlen > 0 ? hist[mptr & hist_mask] : -1;
}

/* ------------------------------------------------------------- ghost lines */
typedef struct {
    int j;     /* next expected position in the reference line */
    int score; /* decayed recent accuracy                      */
    int run;   /* consecutive correct predictions              */
    int hits;  /* correct predictions in this line             */
} Cursor;

typedef struct {
    uint8_t lit[LMAX]; /* the line as seen */
    uint8_t ext[LMAX]; /* the same line with each number advanced by its last step */
    int nlit, next;
} Line;

static Line lines[NLINES];
static uint8_t mtf[NLINES]; /* mtf[0] = most recently stored line */
static int nlines;
static Cursor cur_lit[NLINES], cur_ext[NLINES];
static uint8_t line[LMAX]; /* the line being coded */
static int line_len, field;

/* predictions for the next byte: 0 previous line, 1 its ghost, 2 best cursor */
static int gbyte[3] = {-1, -1, -1}, grun[3];

static inline int is_digit(int c) { return c >= '0' && c <= '9'; }
static inline int is_word(int c) { return is_digit(c) || (unsigned)((c | 32) - 'a') < 26 || c >= 128; }

/* Move a cursor past the actual byte c, re-synchronising on delimiters. */
static void align_step(const uint8_t *r, int n, Cursor *a, int c) {
    int j = a->j, hit = j < n && r[j] == c;
    if (hit) {
        j++;
    } else if (is_word(c)) { /* current field is longer: wait at the delimiter */
        if (j < n && is_word(r[j])) j++;
    } else if (j < n) { /* current field is shorter: jump to this delimiter */
        int span = n - j < WINDOW ? n - j : WINDOW;
        const uint8_t *f = memchr(r + j, c, (size_t)span);
        if (f) j = (int)(f - r) + 1;
        else if (!is_word(r[j])) j++;
    }
    a->j = j;
    a->score += (hit << 8) - (a->score >> 5);
    a->run = hit ? a->run + 1 : 0;
    a->hits += hit;
}

/* Build the ghost of the finished line: each number v that lines up with a
 * number u in the reference line r becomes v + (v - u), keeping zero padding. */
static int extrapolate(const uint8_t *r, int rn, uint8_t *out) {
    Cursor a = {0, 0, 0, 0};
    int i = 0, o = 0;
    while (i < line_len) {
        if (!is_digit(line[i])) {
            if (r) align_step(r, rn, &a, line[i]);
            if (o < LMAX) out[o++] = line[i];
            i++;
            continue;
        }
        int s = i;
        while (i < line_len && is_digit(line[i])) i++;
        int w = i - s, rs = a.j, re = a.j, have = r && a.j < rn && is_digit(r[a.j]);
        if (have) {
            while (rs > 0 && is_digit(r[rs - 1])) rs--;
            while (re < rn && is_digit(r[re])) re++;
        }
        if (r)
            for (int k = s; k < i; k++) align_step(r, rn, &a, line[k]);
        if (have && w <= 18 && re - rs <= 18) {
            int64_t v = 0, u = 0;
            for (int k = s; k < i; k++) v = v * 10 + (line[k] - '0');
            for (int k = rs; k < re; k++) u = u * 10 + (r[k] - '0');
            int64_t nv = v + (v - u);
            if (nv < 0) nv = v;
            char digits[24];
            int nd = 0;
            do {
                digits[nd++] = (char)('0' + nv % 10);
                nv /= 10;
            } while (nv);
            while (nd < w) digits[nd++] = '0';
            while (nd > 0 && o < LMAX) out[o++] = (uint8_t)digits[--nd];
        } else {
            for (int k = s; k < i && o < LMAX; k++) out[o++] = line[k];
        }
    }
    return o;
}

/* Cache the finished line. A near-duplicate replaces its predecessor, so the
 * cache holds NLINES different line shapes, not merely the last NLINES lines. */
static void end_line(void) {
    int best = -1, best_hits = 0;
    for (int i = 0; i < nlines; i++) {
        int s = mtf[i];
        int h = cur_lit[s].hits > cur_ext[s].hits ? cur_lit[s].hits : cur_ext[s].hits;
        if (h > best_hits) {
            best_hits = h;
            best = s;
        }
    }
    uint8_t ext[LMAX];
    int next = 0;
    if (flags & F_EXTRAP)
        next = extrapolate(best >= 0 ? lines[best].lit : NULL, best >= 0 ? lines[best].nlit : 0, ext);

    int slot, i;
    if (best >= 0 && best_hits * 2 >= line_len) {
        slot = best; /* same shape as a cached line */
    } else if (nlines < NLINES) {
        slot = nlines;
        mtf[nlines] = (uint8_t)nlines;
        nlines++;
    } else {
        slot = mtf[NLINES - 1]; /* least recently stored */
    }
    for (i = 0; mtf[i] != slot; i++) {}
    memmove(mtf + 1, mtf, (size_t)i);
    mtf[0] = (uint8_t)slot;

    memcpy(lines[slot].lit, line, (size_t)line_len);
    lines[slot].nlit = line_len;
    memcpy(lines[slot].ext, ext, (size_t)next);
    lines[slot].next = next;
    memset(cur_lit, 0, sizeof cur_lit);
    memset(cur_ext, 0, sizeof cur_ext);
    line_len = 0;
    field = 0;
}

static void ghost_predict(void) {
    int best = -1;
    gbyte[0] = gbyte[1] = gbyte[2] = -1;
    grun[0] = grun[1] = grun[2] = 0;
    for (int i = 0; i < nlines; i++) {
        int s = mtf[i];
        const Line *l = &lines[s];
        const Cursor *a = &cur_lit[s];
        if (a->j < l->nlit) {
            if (i == 0) gbyte[0] = l->lit[a->j], grun[0] = a->run;
            if (a->score > best) best = a->score, gbyte[2] = l->lit[a->j], grun[2] = a->run;
        }
        a = &cur_ext[s];
        if (a->j < l->next) {
            if (i == 0) gbyte[1] = l->ext[a->j], grun[1] = a->run;
            if (a->score > best) best = a->score, gbyte[2] = l->ext[a->j], grun[2] = a->run;
        }
    }
}

static void ghost_update(int c) {
    for (int i = 0; i < nlines; i++) {
        int s = mtf[i];
        align_step(lines[s].lit, lines[s].nlit, &cur_lit[s], c);
        if (flags & F_EXTRAP) align_step(lines[s].ext, lines[s].next, &cur_ext[s], c);
    }
    if (line_len < LMAX) line[line_len++] = (uint8_t)c;
    if (!is_word(c) && field < 63) field++; /* delimiters seen so far */
    if (c == '\n' || line_len == LMAX) end_line();
}

/* ----------------------------------------------------- contexts and mixing */
#define NCTX 5 /* hashed byte contexts             */
#define NREL 4 /* three ghosts and the match model */
#define NI (1 + NCTX + NREL)
#define NSET 3 /* first-layer weight sets          */

static uint32_t ctx[NCTX];
static Bucket *bkt[NCTX];

/* how often a predictor's expected bit is right, by confidence */
static uint16_t rel[NREL][2][8][2];
static int32_t w_c0[256][NI], w_c1[256][NI], w_field[64][NI];
static int32_t w_final[64][NSET + 1];
static uint16_t apm[256][33];
static uint32_t nbits;

static int c0 = 1, node = 1, bitpos; /* partial byte, nibble-tree node, bit index */

/* values carried from predict() to update() */
static int x[NI], y[NSET + 1], pr_set[NSET], pr_final, apm_i;
static int32_t *wp[NSET], *wf;
static uint16_t *relp[NREL], *apm_row;

static inline int run_bucket(int r) { return r < 4 ? r : r < 8 ? 4 : r < 16 ? 5 : r < 32 ? 6 : 7; }

static void model_init(void) {
    for (int k = 0; k < NI; k++) {
        for (int r = 0; r < 256; r++) w_c0[r][k] = w_c1[r][k] = 8192;
        for (int r = 0; r < 64; r++) w_field[r][k] = 8192;
    }
    for (int r = 0; r < 64; r++)
        for (int k = 0; k <= NSET; k++) w_final[r][k] = k < NSET ? 65536 / NSET : 0;
    for (int r = 0; r < 256; r++)
        for (int j = 0; j < 33; j++) apm[r][j] = (uint16_t)(squash((j - 16) * 128) * 16);
    for (int g = 0; g < NREL; g++)
        for (int b = 0; b < 2; b++)
            for (int r = 0; r < 8; r++) rel[g][b][r][0] = rel[g][b][r][1] = CNT_INIT;
}

/* Called at byte boundaries, only for bytes that are coded bit by bit.
 * The set was chosen by leave-one-out tests; more contexts crowd a small table. */
static void model_prepare(void) {
    ctx[0] = hash2(0, 0);                           /* order 0 */
    ctx[1] = hash2(c4 & 0xFF, 1);                   /* order 1 */
    ctx[2] = hash2(c4 & 0xFFFF, 2);                 /* order 2 */
    ctx[3] = hash2(hash2(word_hash, c4 & 0xFF), 3); /* current word */
    ctx[4] = hash2(mask4, 4);                       /* order 4, digits read as '0' */
}

static int dot_product(const int32_t *w, const int *in, int n) {
    int32_t sum = 0;
    for (int i = 0; i < n; i++) sum += (w[i] * in[i]) >> 8;
    sum >>= 8;
    return sum > 2047 ? 2047 : sum < -2047 ? -2047 : sum;
}

static void train(int32_t *restrict w, const int *restrict in, int n, int err) {
    for (int i = 0; i < n; i++) {
        int32_t v = w[i] + ((in[i] * err + (1 << 14)) >> 15);
        w[i] = v > (1 << 19) ? 1 << 19 : v < -(1 << 19) ? -(1 << 19) : v;
    }
}

/* Probability that the next bit is 1, scaled to 1..65535. */
static int predict(void) {
    if (bitpos == 0 || bitpos == 4) {
        node = 1;
        for (int i = 0; i < NCTX; i++) bkt[i] = find_bucket(mix32(ctx[i] + (uint32_t)c0 * 0x2C9277B5u));
    }
    int n = 0;
    x[n++] = 256; /* bias */
    for (int i = 0; i < NCTX; i++) x[n++] = cnt_st(bkt[i]->p[node - 1]);

    int agree = 0;
    for (int g = 0; g < NREL; g++) {
        int e = g < 3 ? gbyte[g] : mbyte;
        int run = g < 3 ? grun[g] : mlen;
        relp[g] = NULL;
        if (e >= 0 && ((e + 256) >> (8 - bitpos)) == c0) { /* still consistent with this byte */
            relp[g] = &rel[g][(e >> (7 - bitpos)) & 1][run_bucket(run)][is_digit(e)];
            x[n++] = cnt_st(*relp[g]);
            agree |= 1 << g;
        } else {
            x[n++] = 0;
        }
    }

    int rb = run_bucket(grun[2]);
    int state = agree | ((rb < 2 ? 0 : rb < 4 ? 1 : rb < 6 ? 2 : 3) << 4);
    wp[0] = w_c0[c0];
    wp[1] = w_c1[c4 & 255];
    wp[2] = w_field[field];
    wf = w_final[state];
    for (int s = 0; s < NSET; s++) {
        y[s] = dot_product(wp[s], x, NI);
        pr_set[s] = squash(y[s]);
    }
    y[NSET] = 256;
    pr_final = squash(dot_product(wf, y, NSET + 1));

    /* final refinement: adaptive probability map on the partial byte */
    int v = stretch_tab[pr_final] + 2048, j = v >> 7, f = v & 127;
    apm_row = apm[c0];
    apm_i = j + (f >> 6);
    int refined = (apm_row[j] * (128 - f) + apm_row[j + 1] * f) >> 7;

    int p = (pr_final * 16 + refined) >> 1;
    return p < 1 ? 1 : p > 65535 ? 65535 : p;
}

static void update(int bit) {
    for (int i = 0; i < NCTX; i++) cnt_update(&bkt[i]->p[node - 1], bit);
    for (int g = 0; g < NREL; g++)
        if (relp[g]) cnt_update(relp[g], bit);

    int lr = 6 + (int)((24 * 4096u) / (4096u + nbits)); /* learn fast early on */
    if (nbits < 0x7FFFFFFF) nbits++;
    for (int s = 0; s < NSET; s++) {
        int e = (bit << 12) - pr_set[s];
        if (e > 1 || e < -1) train(wp[s], x, NI, e * lr);
    }
    int e = (bit << 12) - pr_final;
    if (e > 1 || e < -1) train(wf, y, NSET + 1, e * lr);

    apm_row[apm_i] = (uint16_t)(apm_row[apm_i] + (((bit << 16) - bit - apm_row[apm_i]) >> 6));

    node = node * 2 + bit;
    c0 = c0 * 2 + bit;
    bitpos++;
}

/* ------------------------------------------------ binary arithmetic coder */
static uint32_t x1 = 0, x2 = 0xFFFFFFFFu, xcode;
static int decoding;

static int code_bit(int bit, int p16) {
    uint32_t xmid = x1 + (uint32_t)(((uint64_t)(x2 - x1) * (uint32_t)p16) >> 16);
    if (decoding) bit = xcode <= xmid;
    if (bit) x2 = xmid;
    else x1 = xmid + 1;
    while (((x1 ^ x2) & 0xFF000000u) == 0) {
        if (decoding) {
            int c = get_byte();
            if (c < 0) die("truncated input");
            xcode = (xcode << 8) | (uint32_t)c;
        } else {
            put_byte((int)(x2 >> 24));
        }
        x1 <<= 8;
        x2 = (x2 << 8) | 255;
    }
    return bit;
}

/* -------------------------------------------------------- one byte at a time */
static uint16_t fast_tab[NREL][8][2][64];

/* Encodes c, or (when decoding) returns the next byte. */
static int code_byte(int c) {
    if (flags & F_GHOST) ghost_predict();

    if (flags & F_FAST) { /* optional shortcut: one decision for a confident guess */
        int e = -1, run = 0, src = 0;
        for (int g = 0; g < NREL; g++) {
            int ge = g < 3 ? gbyte[g] : mbyte;
            int gr = g < 3 ? grun[g] : mlen;
            if (ge >= 0 && gr > run) e = ge, run = gr, src = g;
        }
        if (e >= 0) {
            uint16_t *f = &fast_tab[src][run_bucket(run)][is_digit(e)][field];
            if (*f == 0) *f = CNT_INIT;
            int hit = code_bit(!decoding && c == e, cnt_p(*f) * 16 + 8);
            cnt_update(f, hit);
            if (hit) return e;
        }
    }

    model_prepare();
    c0 = 1;
    for (bitpos = 0; bitpos < 8;) {
        int p = predict();
        update(code_bit(decoding ? 0 : (c >> (7 - bitpos)) & 1, p));
    }
    return c0 & 255;
}

/* Bring all histories up to date; identical for encoder and decoder. */
static void advance(int c) {
    if (flags & F_GHOST) ghost_update(c);
    uint32_t top = c4 >> 24;
    c4 = (c4 << 8) | (uint32_t)c;
    c8 = (c8 << 8) | top;
    mask4 = (mask4 << 8) | (uint32_t)(is_digit(c) ? '0' : c);
    word_hash = (unsigned)((c | 32) - 'a') < 26 ? (word_hash + (uint32_t)(c | 32) + 1) * 2654435761u : 0;
    if (flags & F_MATCH) match_update(c);
}

/* ------------------------------------------------------------------- driver */
static size_t table_bytes(void) { return (size_t)1 << level; }
static size_t history_bytes(void) { return (size_t)1 << level; }
static size_t index_bytes(void) { return (size_t)1 << (level - 1); }

static void allocate(void) {
    size_t total = table_bytes() + history_bytes() + index_bytes();
    void *m = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) die("out of memory");
    buckets = m;
    bucket_mask = (uint32_t)(table_bytes() / sizeof(Bucket)) - 1;
    hist = (uint8_t *)m + table_bytes();
    hist_mask = (uint32_t)history_bytes() - 1;
    match_index = (uint32_t *)(hist + history_bytes());
    index_shift = 32;
    for (size_t n = index_bytes() / 4; n > 1; n >>= 1) index_shift--;
}

/* Working state the coder touches: model tables plus I/O buffers. */
static size_t model_bytes(void) {
    size_t n = table_bytes() + sizeof stretch_tab + sizeof crc_tab + sizeof ibuf + sizeof obuf;
    n += sizeof rel + sizeof w_c0 + sizeof w_c1 + sizeof w_field + sizeof w_final + sizeof apm;
    if (flags & F_MATCH) n += history_bytes() + index_bytes();
    if (flags & F_GHOST) n += sizeof lines + sizeof line + sizeof cur_lit + sizeof cur_ext;
    if (flags & F_FAST) n += sizeof fast_tab;
    return n;
}

static long peak_rss_kib(void) {
    char buf[4096];
    int fd = open("/proc/self/status", O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    const char *p = strstr(buf, "VmHWM:");
    return p ? atol(p + 6) : -1;
}

/* Stream: "GLN1", level, flags, arithmetic-coded body, CRC-32 (little endian). */
static const uint8_t magic[4] = {'G', 'L', 'N', '1'};

static void compress(void) {
    for (int i = 0; i < 4; i++) put_byte(magic[i]);
    put_byte(level);
    put_byte(flags);
    allocate();
    model_init();
    int c;
    while ((c = get_byte()) >= 0) {
        crc_add(c);
        code_bit(1, 65535); /* "another byte follows": length need not be known */
        code_byte(c);
        advance(c);
    }
    code_bit(0, 65535);
    for (int i = 3; i >= 0; i--) put_byte((int)(x1 >> (8 * i)));
    crc ^= 0xFFFFFFFFu;
    for (int i = 0; i < 4; i++) put_byte((int)(crc >> (8 * i)));
    flush_output();
}

static void decompress(void) {
    for (int i = 0; i < 4; i++)
        if (get_byte() != magic[i]) die("not a ghostline stream");
    level = get_byte();
    flags = get_byte();
    if (level < MIN_LEVEL || level > MAX_LEVEL || flags < 0 || (flags & ~F_KNOWN)) die("bad header");
    allocate();
    model_init();
    decoding = 1;
    for (int i = 0; i < 4; i++) {
        int c = get_byte();
        if (c < 0) die("truncated input");
        xcode = (xcode << 8) | (uint32_t)c;
    }
    while (code_bit(0, 65535)) {
        int c = code_byte(0);
        crc_add(c);
        put_byte(c);
        advance(c);
    }
    uint32_t stored = 0;
    for (int i = 0; i < 4; i++) {
        int c = get_byte();
        if (c < 0) die("truncated input");
        stored |= (uint32_t)c << (8 * i);
    }
    if (get_byte() >= 0) die("trailing data after stream");
    if (stored != (crc ^ 0xFFFFFFFFu)) die("checksum mismatch (corrupt input)");
    flush_output();
}

static void usage(void) {
    fputs("usage: ghostline c|d [options] [INPUT [OUTPUT]]   (default: stdin to stdout)\n"
          "  -v            report sizes and memory on stderr\n"
          "  --force       overwrite OUTPUT\n"
          "compression only (the decoder reads these from the stream):\n"
          "  -L N          memory level 14..22: 2^N-byte context table (default 17)\n"
          "  --fast        one-decision shortcut for confidently predicted bytes\n"
          "  --no-match    ablation: disable the short-history match model\n"
          "  --no-ghost    ablation: disable ghost lines\n"
          "  --no-extrap   ablation: keep ghost lines, without numeric extrapolation\n",
          stderr);
    exit(2);
}

int main(int argc, char **argv) {
    const char *in = NULL, *out = NULL;
    int force = 0, verbose = 0;
    if (argc < 2 || (strcmp(argv[1], "c") && strcmp(argv[1], "d"))) usage();
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-L") && i + 1 < argc) {
            char *end;
            long v = strtol(argv[++i], &end, 10);
            if (*end || v < MIN_LEVEL || v > MAX_LEVEL) die("level must be 14..22");
            level = (int)v;
        } else if (!strcmp(a, "--fast")) flags |= F_FAST;
        else if (!strcmp(a, "--no-match")) flags &= ~F_MATCH;
        else if (!strcmp(a, "--no-ghost")) flags &= ~(F_GHOST | F_EXTRAP);
        else if (!strcmp(a, "--no-extrap")) flags &= ~F_EXTRAP;
        else if (!strcmp(a, "--force")) force = 1;
        else if (!strcmp(a, "-v")) verbose = 1;
        else if (a[0] == '-' && a[1]) usage();
        else if (!in) in = a;
        else if (!out) out = a;
        else usage();
    }
    for (int n = 0; n < 16; n++) rate_tab[n] = (uint32_t)(131072 / (2 * n + 3));
    logistic_init();
    crc_init();

    struct stat si, so;
    if (in && strcmp(in, "-")) {
        ifd = open(in, O_RDONLY);
        if (ifd < 0) die("cannot open input");
    }
    if (out && strcmp(out, "-")) {
        if (!stat(out, &so)) {
            if (S_ISREG(so.st_mode)) {
                if (!fstat(ifd, &si) && si.st_dev == so.st_dev && si.st_ino == so.st_ino)
                    die("input and output are the same file");
                if (!force) die("output exists (use --force)");
            }
        }
        ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (ofd < 0) die("cannot create output");
        if (!fstat(ofd, &so) && S_ISREG(so.st_mode)) created_output = out;
    }

    if (argv[1][0] == 'c') compress();
    else decompress();
    if (close(ofd)) die("write error");

    if (verbose)
        fprintf(stderr, "in=%llu out=%llu model_bytes=%zu peak_rss_kib=%ld\n", (unsigned long long)bytes_in,
                (unsigned long long)bytes_out, model_bytes(), peak_rss_kib());
    return 0;
}
