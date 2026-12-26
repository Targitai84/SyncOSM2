/*
 * mm_deflate.c -- small raw-deflate encoder (RFC 1951) for the map cells:
 * LZ77 with hash chains and lazy matching, dynamic Huffman blocks. Any
 * inflate reads it; the build includes zlib inflate only, so this provides compression.
 */

#include <stdlib.h>
#include <string.h>
#include "compat.h"

typedef struct {
    unsigned char *out;
    size_t cap, n;
    unsigned long long bits;
    int nbits;
} bw_t;

static void put_bits(bw_t *w, unsigned v, int n)
{
    w->bits |= (unsigned long long)v << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->n < w->cap) w->out[w->n] = (unsigned char)w->bits;
        w->n++;
        w->bits >>= 8;
        w->nbits -= 8;
    }
}

static unsigned rev(unsigned code, int len)
{
    unsigned r = 0;
    int i;
    for (i = 0; i < len; i++) { r = (r << 1) | (code & 1); code >>= 1; }
    return r;
}

static const unsigned short k_lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
                                            67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const unsigned char k_lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const unsigned short k_dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
                                            1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const unsigned char k_dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

/* length/distance symbol lookup tables (same values as len_sym/dist_sym) */
static unsigned char t_lsym[259], t_dsym[32769];
static int t_tabs_ready;
static void init_tabs(void)
{
    int i;
    if (t_tabs_ready) return;
    for (i = 3; i <= 258; i++) { int s = 28; while (k_lbase[s] > i) s--; t_lsym[i] = (unsigned char)s; }
    for (i = 1; i <= 32768; i++) { int s = 29; while (k_dbase[s] > i) s--; t_dsym[i] = (unsigned char)s; }
    t_tabs_ready = 1;
}

/* ---------------------------------------------------------------- Huffman */

/* Huffman code lengths for freq[0..n-1] (complete code). If the tree is
 * deeper than maxlen, the frequencies are flattened and it is built again. */
static int huff_build(const unsigned *freq, int n, unsigned char *len)
{
    int node_cnt = 0, i, leaves = 0, maxd = 0;
    int heap[640], hn = 0, parent[640];
    unsigned w[640];
    memset(len, 0, (size_t)n);
    for (i = 0; i < n; i++) if (freq[i]) { w[node_cnt] = freq[i]; parent[node_cnt] = -1; heap[hn++] = node_cnt; node_cnt++; leaves++; }
    if (leaves == 0) return 0;
    if (leaves == 1) {
        for (i = 0; i < n; i++) if (freq[i]) len[i] = 1;
        return 1;
    }
    while (hn > 1) {
        int a = 0, b = 1, k;
        if (w[heap[b]] < w[heap[a]]) { a = 1; b = 0; }
        for (k = 2; k < hn; k++) {
            if (w[heap[k]] < w[heap[a]]) { b = a; a = k; }
            else if (w[heap[k]] < w[heap[b]]) b = k;
        }
        w[node_cnt] = w[heap[a]] + w[heap[b]];
        parent[node_cnt] = -1;
        parent[heap[a]] = node_cnt;
        parent[heap[b]] = node_cnt;
        if (a > b) { int t = a; a = b; b = t; }
        heap[a] = node_cnt;
        heap[b] = heap[--hn];
        node_cnt++;
    }
    {
        int leaf = 0;
        for (i = 0; i < n; i++) {
            int d = 0, p;
            if (!freq[i]) continue;
            for (p = leaf; parent[p] >= 0; p = parent[p]) d++;
            len[i] = (unsigned char)(d > 255 ? 255 : d);
            if (d > maxd) maxd = d;
            leaf++;
        }
    }
    return maxd;
}

static void huff_lengths(const unsigned *freq, int n, int maxlen, unsigned char *len)
{
    unsigned f[320];
    int i;
    memcpy(f, freq, (size_t)n * sizeof(unsigned));
    while (huff_build(f, n, len) > maxlen) {
        for (i = 0; i < n; i++) if (f[i]) f[i] = (f[i] + 1) / 2;    /* flatter: shallower tree */
    }
}

static void huff_codes(const unsigned char *len, int n, unsigned *code)
{
    int bl_count[16], next[16], i, b;
    unsigned c = 0;
    memset(bl_count, 0, sizeof(bl_count));
    for (i = 0; i < n; i++) if (len[i]) bl_count[len[i]]++;
    for (b = 1; b < 16; b++) { c = (c + (unsigned)bl_count[b - 1]) << 1; next[b] = (int)c; }
    for (i = 0; i < n; i++) if (len[i]) code[i] = rev((unsigned)next[len[i]]++, len[i]);
}

/* ------------------------------------------------------------------ LZ77 */

#define WSIZE    32768
#define HBITS    15
#define MAXCHAIN 128
#define BLOCK    65536            /* tokens per Huffman block */

static int longest(const unsigned char *in, size_t n, size_t pos, const int *head, const int *prev, int *best_dist)
{
    int best = 0, chain = MAXCHAIN;
    size_t maxlen = n - pos < 258 ? n - pos : 258;
    int cand;
    unsigned h;
    if (maxlen < 3) return 0;
    h = ((unsigned)in[pos] << 10 ^ (unsigned)in[pos + 1] << 5 ^ in[pos + 2]) & ((1u << HBITS) - 1);
    cand = head[h];
    while (cand >= 0 && chain-- > 0) {
        size_t c = (size_t)cand;
        if (pos - c > WSIZE - 1) break;
        if (in[c] == in[pos] && in[c + 1] == in[pos + 1] && in[c + 2] == in[pos + 2] && in[c + best] == in[pos + best]) {
            size_t l = 0;
            while (l < maxlen && in[c + l] == in[pos + l]) l++;
            if ((int)l > best) {
                best = (int)l;
                *best_dist = (int)(pos - c);
                if (l == maxlen) break;
            }
        }
        cand = prev[c & (WSIZE - 1)];
    }
    return best >= 3 ? best : 0;
}

static void insert(const unsigned char *in, size_t n, size_t pos, int *head, int *prev)
{
    unsigned h;
    if (pos + 2 >= n) return;
    h = ((unsigned)in[pos] << 10 ^ (unsigned)in[pos + 1] << 5 ^ in[pos + 2]) & ((1u << HBITS) - 1);
    prev[pos & (WSIZE - 1)] = head[h];
    head[h] = (int)pos;
}

typedef struct { unsigned short lit; unsigned short dist; } tok_t;   /* lit < 256, or length + 256 with dist */

static int len_sym(int l) { return t_lsym[l]; }
static int dist_sym(int d) { return t_dsym[d]; }

static void write_block(bw_t *w, const tok_t *t, int nt, int final)
{
    unsigned lf[286], df[30], cf[19], lcode[286], dcode[30], ccode[19];
    unsigned char ll[286], dl[30], cl[19], all[316];
    int i, hlit, hdist, hclen, nall, rle[2 * 316 + 8], rlen = 0;
    static const unsigned char order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    memset(lf, 0, sizeof(lf));
    memset(df, 0, sizeof(df));
    for (i = 0; i < nt; i++) {
        if (t[i].dist == 0) lf[t[i].lit]++;
        else { lf[257 + len_sym(t[i].lit - 256)]++; df[dist_sym(t[i].dist)]++; }
    }
    lf[256] = 1;
    huff_lengths(lf, 286, 15, ll);
    huff_lengths(df, 30, 15, dl);
    {   /* at least one distance code (some inflaters want two) */
        int nd = 0;
        for (i = 0; i < 30; i++) if (dl[i]) nd++;
        if (nd == 0) { dl[0] = 1; dl[1] = 1; }
        else if (nd == 1) { if (dl[0]) dl[1] = 1; else dl[0] = 1; }
    }
    huff_codes(ll, 286, lcode);
    huff_codes(dl, 30, dcode);
    for (hlit = 286; hlit > 257 && !ll[hlit - 1]; hlit--) { }
    for (hdist = 30; hdist > 1 && !dl[hdist - 1]; hdist--) { }
    nall = 0;
    for (i = 0; i < hlit; i++) all[nall++] = ll[i];
    for (i = 0; i < hdist; i++) all[nall++] = dl[i];
    /* run-length code the lengths: 16 repeat prev 3-6, 17 zeros 3-10, 18 zeros 11-138 */
    memset(cf, 0, sizeof(cf));
    for (i = 0; i < nall;) {
        int v = all[i], run = 1;
        while (i + run < nall && all[i + run] == v) run++;
        if (v == 0 && run >= 3) {
            int r = run > 138 ? 138 : run;
            if (r >= 11) { rle[rlen++] = 18; rle[rlen++] = r - 11; cf[18]++; }
            else { rle[rlen++] = 17; rle[rlen++] = r - 3; cf[17]++; }
            i += r;
        } else if (v != 0 && run >= 4) {
            int r = run - 1 > 6 ? 6 : run - 1;
            rle[rlen++] = v; rle[rlen++] = -1; cf[v]++;
            rle[rlen++] = 16; rle[rlen++] = r - 3; cf[16]++;
            i += 1 + r;
        } else {
            rle[rlen++] = v; rle[rlen++] = -1; cf[v]++;
            i++;
        }
    }
    huff_lengths(cf, 19, 7, cl);
    huff_codes(cl, 19, ccode);
    for (hclen = 19; hclen > 4 && !cl[order[hclen - 1]]; hclen--) { }

    put_bits(w, final ? 1 : 0, 1);
    put_bits(w, 2, 2);
    put_bits(w, (unsigned)(hlit - 257), 5);
    put_bits(w, (unsigned)(hdist - 1), 5);
    put_bits(w, (unsigned)(hclen - 4), 4);
    for (i = 0; i < hclen; i++) put_bits(w, cl[order[i]], 3);
    for (i = 0; i < rlen; i += 2) {
        int s = rle[i];
        put_bits(w, ccode[s], cl[s]);
        if (s == 16) put_bits(w, (unsigned)rle[i + 1], 2);
        else if (s == 17) put_bits(w, (unsigned)rle[i + 1], 3);
        else if (s == 18) put_bits(w, (unsigned)rle[i + 1], 7);
    }
    for (i = 0; i < nt; i++) {
        if (t[i].dist == 0) put_bits(w, lcode[t[i].lit], ll[t[i].lit]);
        else {
            int l = t[i].lit - 256, ls = len_sym(l), ds = dist_sym(t[i].dist);
            put_bits(w, lcode[257 + ls], ll[257 + ls]);
            if (k_lext[ls]) put_bits(w, (unsigned)(l - k_lbase[ls]), k_lext[ls]);
            put_bits(w, dcode[ds], dl[ds]);
            if (k_dext[ds]) put_bits(w, (unsigned)(t[i].dist - k_dbase[ds]), k_dext[ds]);
        }
    }
    put_bits(w, lcode[256], ll[256]);
}

/* returns the compressed size, or 0 if out is too small */
size_t mm_deflate(const unsigned char *in, size_t n, unsigned char *out, size_t cap)
{
    static MM_TLS int *head, *prev;
    static MM_TLS tok_t *tok;
    bw_t w;
    size_t pos = 0, k;
    int nt = 0;
    if (!head) {
        head = (int *)malloc(sizeof(int) << HBITS);
        prev = (int *)malloc(sizeof(int) * WSIZE);
        tok = (tok_t *)malloc(sizeof(tok_t) * (BLOCK + 2));
        if (!head || !prev || !tok) return 0;
    }
    init_tabs();
    memset(head, 0xFF, sizeof(int) << HBITS);
    memset(&w, 0, sizeof(w));
    w.out = out;
    w.cap = cap;
    while (pos < n) {
        int d1 = 0, l1 = longest(in, n, pos, head, prev, &d1);
        if (l1) {
            int d2 = 0, l2;
            insert(in, n, pos, head, prev);
            l2 = pos + 1 < n ? longest(in, n, pos + 1, head, prev, &d2) : 0;
            if (l2 > l1 + 1) {       /* lazy: a longer match one byte later */
                tok[nt].lit = in[pos]; tok[nt].dist = 0; nt++;
                pos++;
            } else {
                tok[nt].lit = (unsigned short)(256 + l1); tok[nt].dist = (unsigned short)d1; nt++;
                for (k = 1; k < (size_t)l1; k++) insert(in, n, pos + k, head, prev);
                pos += (size_t)l1;
            }
        } else {
            insert(in, n, pos, head, prev);
            tok[nt].lit = in[pos]; tok[nt].dist = 0; nt++;
            pos++;
        }
        if (nt >= BLOCK) { write_block(&w, tok, nt, pos >= n); nt = 0; }
    }
    if (nt || n == 0) write_block(&w, tok, nt, 1);
    else if (pos >= n && nt == 0 && n > 0) { /* last block already final */ }
    if (w.nbits) put_bits(&w, 0, 8 - w.nbits);
    return w.n <= cap ? w.n : 0;
}
