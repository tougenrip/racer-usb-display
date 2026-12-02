/* Fast frame encoder for RACERTECH USB DISP (34c7:2114) on top of libjpeg-turbo.
 * Each changed 32x8 tile is compressed as its own tiny baseline JPEG (4:4:4, standard tables,
 * ifast DCT like the driver); the scan bytes after SOS are what the screen wants, and a fresh
 * image per tile gives the per-tile DC reset for free.
 * Adaptive quality: the screen is limited to ~18-20 MB/s, so frames where much of the screen
 * changed go out at q_lo; once things settle, tiles sent at q_lo are re-sent at q_hi in batches.
 * Format details: racer-usb-protocol.md */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <jpeglib.h>
#include "racer_enc.h"

#define TW 32
#define TH 8
#define MAX_TILE 1024 /* header length field is 8 bits of 4-byte words */
#define BANDS 8       /* frame is split into horizontal bands encoded in parallel */
#define REFINE_TILES 1024 /* max tiles re-sent at q_hi per frame, so refinement never blocks motion */

/* One horizontal band of tile rows, encoded by its own thread with its own compressor. */
struct band {
    struct jpeg_compress_struct c;
    struct jpeg_error_mgr err;
    unsigned char *jbuf;
    unsigned long jlen;
    unsigned char jfixed[64 * 1024]; /* libjpeg output; one 32x8 tile is a few KB at most */
    uint8_t *out; /* this band's tile packets */
    size_t cap, n, last;
    int row0, row1, fail;
    struct racer_enc *e;
    const uint8_t *src;
    int stride, all, nchg, refine_left;
};

struct racer_enc {
    int w, h;
    /* The screen double-buffers: each frame is drawn into the buffer shown two frames ago, then
     * flipped to. buf[i] mirrors screen buffer i (BGRX, w*h*4); a tile is skipped only if it
     * already matches the buffer about to be drawn into. */
    uint8_t *buf[2];
    int back, full_left; /* back = buffer the next frame goes into; full_left = frames still sent whole */
    uint8_t *chg;        /* per tile: pixels differ from buf[back] this frame */
    uint8_t *qmap[2];    /* per tile: quality the tile in screen buffer i was last sent at (0 = unknown) */
    int q_hi, q_lo, q_set, q_last; /* q_set: quality the compressors use; q_last: last frame's */
    int lut_on;           /* colour table (Night Light) applied to tiles before encoding */
    uint8_t lut[3][256];  /* [0] red, [1] green, [2] blue */
    struct band band[BANDS];
};

struct racer_enc *racer_enc_new(int w, int h, int q_hi, int q_lo)
{
    struct racer_enc *e = calloc(1, sizeof *e);
    e->w = w, e->h = h;
    e->q_hi = q_hi, e->q_lo = q_lo < q_hi ? q_lo : q_hi, e->q_set = e->q_last = q_hi;
    size_t tiles = (size_t)(w / TW) * (h / TH);
    e->chg = malloc(tiles);
    e->qmap[0] = malloc(tiles);
    e->qmap[1] = malloc(tiles);
    e->buf[0] = malloc((size_t)w * h * 4);
    e->buf[1] = malloc((size_t)w * h * 4);
    int rows = h / TH;
    for (int i = 0; i < BANDS; i++) {
        struct band *b = &e->band[i];
        b->e = e;
        b->row0 = rows * i / BANDS, b->row1 = rows * (i + 1) / BANDS;
        b->cap = (size_t)(b->row1 - b->row0) * (w / TW) * (4 + MAX_TILE);
        b->out = malloc(b->cap + 4);
        b->c.err = jpeg_std_error(&b->err);
        jpeg_create_compress(&b->c);
        b->c.image_width = TW;
        b->c.image_height = TH;
        b->c.input_components = 4;
        b->c.in_color_space = JCS_EXT_BGRX; /* evdi / DRM XRGB8888 byte order */
        jpeg_set_defaults(&b->c);
        jpeg_set_quality(&b->c, q_hi, TRUE); /* must match racer_dqt_payload() */
        for (int k = 0; k < 3; k++)
            b->c.comp_info[k].h_samp_factor = b->c.comp_info[k].v_samp_factor = 1;
        b->c.dct_method = JDCT_IFAST;
        b->c.optimize_coding = FALSE;
        b->c.write_JFIF_header = FALSE;
    }
    racer_enc_reset(e);
    return e;
}

void racer_enc_free(struct racer_enc *e)
{
    for (int i = 0; i < BANDS; i++) {
        jpeg_destroy_compress(&e->band[i].c);
        free(e->band[i].out);
    }
    free(e->buf[0]);
    free(e->buf[1]);
    free(e->chg);
    free(e->qmap[0]);
    free(e->qmap[1]);
    free(e);
}

/* Screen contents unknown (just powered on): send the next two frames whole, one per buffer. */
void racer_enc_reset(struct racer_enc *e)
{
    e->back = 0;
    e->full_left = 2;
    size_t tiles = (size_t)(e->w / TW) * (e->h / TH);
    memset(e->qmap[0], 0, tiles);
    memset(e->qmap[1], 0, tiles);
}

int racer_enc_quality(const struct racer_enc *e) { return e->q_last; }

void racer_enc_set_lut(struct racer_enc *e, const uint8_t lut[3][256])
{
    e->lut_on = lut != NULL;
    if (lut)
        memcpy(e->lut, lut, sizeof e->lut);
    e->full_left = 2; /* every tile looks different now: resend both screen buffers */
}

/* The 138-byte SetQuantTable payload. The driver writes natural (row-major) order, not zigzag. */
void racer_dqt_payload(uint8_t out[138], int quality)
{
    static const uint8_t base[2][64] = {
        {16, 11, 10, 16, 24, 40, 51, 61, 12, 12, 14, 19, 26, 58, 60, 55, 14, 13, 16, 24, 40, 57,
         69, 56, 14, 17, 22, 29, 51, 87, 80, 62, 18, 22, 37, 56, 68, 109, 103, 77, 24, 35, 55, 64,
         81, 104, 113, 92, 49, 64, 78, 87, 103, 121, 120, 101, 72, 92, 95, 98, 112, 100, 103, 99},
        {17, 18, 24, 47, 99, 99, 99, 99, 18, 21, 26, 66, 99, 99, 99, 99, 24, 26, 56, 99, 99, 99,
         99, 99, 47, 66, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
         99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99}};
    int scale = quality < 50 ? 5000 / quality : 200 - 2 * quality; /* libjpeg's quality scaling */
    for (int t = 0; t < 2; t++) {
        uint8_t *p = out + t * 69;
        p[0] = 0xFF, p[1] = 0xDB, p[2] = 0x00, p[3] = 0x43, p[4] = (uint8_t)t;
        for (int i = 0; i < 64; i++) {
            int q = (base[t][i] * scale + 50) / 100;
            p[5 + i] = (uint8_t)(q < 1 ? 1 : q > 255 ? 255 : q);
        }
    }
}

/* Compress one 32x8 BGRX tile; returns the scan bytes (ending FF D9) via *scan. */
static int encode_tile(struct band *b, const uint8_t *px, int stride, const uint8_t **scan)
{
    JSAMPROW rows[TH];
    for (int y = 0; y < TH; y++)
        rows[y] = (JSAMPROW)(px + (size_t)y * stride);
    /* Always hand libjpeg the full fixed buffer. Passing back the last tile's length as the size
     * made it allocate a bigger buffer for every larger tile and leak the old one (GBs per minute). */
    b->jbuf = b->jfixed, b->jlen = sizeof b->jfixed;
    jpeg_mem_dest(&b->c, &b->jbuf, &b->jlen);
    jpeg_start_compress(&b->c, TRUE);
    jpeg_write_scanlines(&b->c, rows, TH);
    jpeg_finish_compress(&b->c);
    if (b->jbuf != b->jfixed) { /* libjpeg had to grow it: cannot happen for a 32x8 tile */
        free(b->jbuf);
        return -1;
    }
    /* skip to the end of the SOS segment */
    for (unsigned long i = 2; i + 4 <= b->jlen;) {
        unsigned seglen = (unsigned)(b->jbuf[i + 2] << 8 | b->jbuf[i + 3]);
        if (b->jbuf[i + 1] == 0xDA) {
            *scan = b->jbuf + i + 2 + seglen;
            return (int)(b->jlen - (i + 2 + seglen));
        }
        i += 2 + seglen;
    }
    return -1;
}

/* Box-average a tile in place with block size b (2, 4, 8...) to shrink its coded size. */
static void soften(uint8_t *t, int b)
{
    for (int by = 0; by < TH; by += b)
        for (int bx = 0; bx < TW; bx += b)
            for (int ch = 0; ch < 3; ch++) {
                int sum = 0, bh = b < TH ? b : TH;
                for (int y = by; y < by + bh; y++)
                    for (int x = bx; x < bx + b; x++) sum += t[(y * TW + x) * 4 + ch];
                for (int y = by; y < by + bh; y++)
                    for (int x = bx; x < bx + b; x++) t[(y * TW + x) * 4 + ch] = (uint8_t)(sum / (b * bh));
            }
}

/* Phase 1 thread body: find the band's tiles whose pixels differ from the buffer about to be
 * drawn into, and bring that buffer's mirror up to date (bands never share tiles). */
static void *diff_band(void *arg)
{
    struct band *b = arg;
    struct racer_enc *e = b->e;
    int cols = e->w / TW;
    b->nchg = 0;
    for (int ty = b->row0; ty < b->row1; ty++)
        for (int tx = 0; tx < cols; tx++) {
            const uint8_t *src = b->src + (size_t)ty * TH * b->stride + (size_t)tx * TW * 4;
            uint8_t *old = e->buf[e->back] + ((size_t)ty * TH * e->w + (size_t)tx * TW) * 4;
            int same = !b->all;
            for (int y = 0; y < TH && same; y++)
                same = !memcmp(src + (size_t)y * b->stride, old + (size_t)y * e->w * 4, TW * 4);
            e->chg[ty * cols + tx] = !same;
            if (same)
                continue;
            b->nchg++;
            for (int y = 0; y < TH; y++)
                memcpy(old + (size_t)y * e->w * 4, src + (size_t)y * b->stride, TW * 4);
        }
    return NULL;
}

/* Phase 2 thread body: encode changed tiles, plus (at q_hi) tiles this buffer only has at a
 * lower quality, up to the band's refinement budget. */
static void *encode_band(void *arg)
{
    struct band *b = arg;
    struct racer_enc *e = b->e;
    int cols = e->w / TW;
    uint8_t *qmap = e->qmap[e->back];
    b->n = 0, b->last = (size_t)-1, b->fail = 0;
    for (int ty = b->row0; ty < b->row1; ty++)
        for (int tx = 0; tx < cols; tx++) {
            int t = ty * cols + tx;
            if (!e->chg[t]) {
                if (qmap[t] >= e->q_set || b->refine_left <= 0)
                    continue;
                b->refine_left--;
            }
            qmap[t] = (uint8_t)e->q_set;
            const uint8_t *src = b->src + (size_t)ty * TH * b->stride + (size_t)tx * TW * 4;
            int sstride = b->stride;
            uint8_t tinted[TW * TH * 4];
            if (e->lut_on) { /* BGRX: byte 0 blue, 1 green, 2 red */
                for (int y = 0; y < TH; y++)
                    for (int x = 0; x < TW; x++) {
                        const uint8_t *p = src + (size_t)y * b->stride + x * 4;
                        uint8_t *q = tinted + (y * TW + x) * 4;
                        q[0] = e->lut[2][p[0]], q[1] = e->lut[1][p[1]], q[2] = e->lut[0][p[2]], q[3] = 0;
                    }
                src = tinted, sstride = TW * 4;
            }

            const uint8_t *scan;
            int len = encode_tile(b, src, sstride, &scan);
            if (len > MAX_TILE) { /* ponytail: very noisy tiles get blurred until they fit; fine for desktop content */
                uint8_t tmp[TW * TH * 4];
                for (int y = 0; y < TH; y++) memcpy(tmp + y * TW * 4, src + (size_t)y * sstride, TW * 4);
                for (int bs = 2; len > MAX_TILE && bs <= 32; bs *= 2) {
                    soften(tmp, bs);
                    len = encode_tile(b, tmp, TW * 4, &scan);
                }
            }
            size_t padded = ((size_t)len + 3) & ~(size_t)3;
            if (len < 2 || b->n + 4 + padded > b->cap) {
                b->fail = 1;
                return NULL;
            }
            uint32_t hdr = 0xD0000001u | ((uint32_t)(len - 1) & 0x3FC) | (((uint32_t)t << 10) & 0x3FFFC00);
            memcpy(b->out + b->n, &hdr, 4); /* little-endian host */
            memcpy(b->out + b->n + 4, scan, (size_t)len);
            memset(b->out + b->n + 4 + len, 0, padded - (size_t)len);
            b->last = b->n;
            b->n += 4 + padded;
        }
    return NULL;
}

/* Run fn on every band in parallel (band 0 on this thread). */
static void run_bands(struct racer_enc *e, void *(*fn)(void *))
{
    pthread_t th[BANDS];
    int started[BANDS] = {0};
    for (int i = 1; i < BANDS; i++) /* ponytail: threads per frame; a pool if spawn cost ever shows */
        started[i] = !pthread_create(&th[i], NULL, fn, &e->band[i]);
    fn(&e->band[0]);
    for (int i = 1; i < BANDS; i++) {
        if (started[i])
            pthread_join(th[i], NULL);
        else
            fn(&e->band[i]); /* couldn't start a thread: do it here */
    }
}

size_t racer_encode_frame(struct racer_enc *e, const uint8_t *bgrx, int stride, int force_all,
                          uint8_t *out, size_t cap)
{
    int all = force_all || e->full_left > 0, nchg = 0, tiles = (e->w / TW) * (e->h / TH);
    for (int i = 0; i < BANDS; i++) {
        struct band *b = &e->band[i];
        b->src = bgrx, b->stride = stride, b->all = all;
        b->refine_left = REFINE_TILES / BANDS;
    }
    run_bands(e, diff_band);
    for (int i = 0; i < BANDS; i++)
        nchg += e->band[i].nchg;
    /* big change (more than 1/16 of the screen) = motion: send it small and fast */
    int q = !all && nchg * 16 > tiles ? e->q_lo : e->q_hi;
    if (q != e->q_set) {
        for (int i = 0; i < BANDS; i++)
            jpeg_set_quality(&e->band[i].c, q, TRUE);
        e->q_set = q;
    }
    run_bands(e, encode_band);

    size_t n = 0, last = (size_t)-1;
    for (int i = 0; i < BANDS; i++) {
        struct band *b = &e->band[i];
        if (b->fail || n + b->n + 128 > cap)
            return 0;
        if (b->last != (size_t)-1)
            last = n + b->last;
        memcpy(out + n, b->out, b->n);
        n += b->n;
    }
    if (last == (size_t)-1)
        return 0; /* nothing sent, so the screen doesn't flip either */
    e->q_last = q;
    out[last + 3] |= 0x08; /* end-of-frame flag */
    e->back ^= 1;
    if (e->full_left > 0)
        e->full_left--;
    do { /* at least one end word, even if already 128-aligned: the screen hangs without it */
        static const uint8_t pad[4] = {0xFF, 0xD9, 0xFF, 0xFF};
        memcpy(out + n, pad, 4);
        n += 4;
    } while (n % 128);
    return n;
}

#ifdef RACER_ENC_TEST
/* Writes the colour-bar frame for the Python cross-check and times a full-frame encode. */
#include <time.h>
#include <unistd.h>
int main(int argc, char **argv)
{
    int w = 1920, h = 1080;
    static const uint8_t bars[8][3] = {{255, 255, 255}, {255, 255, 0}, {0, 255, 255}, {0, 255, 0},
                                       {255, 0, 255}, {255, 0, 0}, {0, 0, 255}, {0, 0, 0}};
    uint8_t *img = malloc((size_t)w * h * 4), *out = malloc(8 << 20);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint8_t *c = bars[x * 8 / w];
            uint8_t *p = img + ((size_t)y * w + x) * 4;
            p[0] = c[2], p[1] = c[1], p[2] = c[0], p[3] = 0; /* BGRX */
        }
    struct racer_enc *e = racer_enc_new(w, h, 95, 95);
    size_t n = racer_encode_frame(e, img, w * 4, 1, out, 8 << 20);
    FILE *f = fopen(argc > 1 ? argv[1] : "bars_c.bin", "wb");
    fwrite(out, 1, n, f);
    fclose(f);
    if (argc > 2) { /* same bars through a colour table (red halved, blue removed) for the Python check */
        uint8_t lut[3][256];
        for (int v = 0; v < 256; v++)
            lut[0][v] = (uint8_t)(v / 2), lut[1][v] = (uint8_t)v, lut[2][v] = 0;
        struct racer_enc *t = racer_enc_new(w, h, 95, 95);
        racer_enc_set_lut(t, lut);
        size_t tn = racer_encode_frame(t, img, w * 4, 0, out, 8 << 20);
        f = fopen(argv[2], "wb");
        fwrite(out, 1, tn, f);
        fclose(f);
        /* the table forces both screen buffers to be resent, then nothing until something changes */
        size_t a = racer_encode_frame(t, img, w * 4, 0, out, 8 << 20), b = racer_encode_frame(t, img, w * 4, 0, out, 8 << 20);
        racer_enc_set_lut(t, NULL);
        size_t c = racer_encode_frame(t, img, w * 4, 0, out, 8 << 20);
        if (!tn || !a || b || !c) {
            printf("FAIL colour table resend: %zu %zu %zu %zu bytes\n", tn, a, b, c);
            return 1;
        }
        printf("ok  colour table: frame resent to both buffers when it changes, then skipped\n");
        racer_enc_free(t);
    }
    /* timing: noisy full frame */
    for (size_t i = 0; i < (size_t)w * h * 4; i++) img[i] = (uint8_t)((i * 2654435761u) >> 13);
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    size_t m = racer_encode_frame(e, img, w * 4, 1, out, 8 << 20);
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("bars frame %zu bytes; noise frame %zu bytes in %.1f ms\n", n, m,
           (b.tv_sec - a.tv_sec) * 1e3 + (b.tv_nsec - a.tv_nsec) / 1e6);
    size_t r1 = racer_encode_frame(e, img, w * 4, 0, out, 8 << 20);
    size_t r2 = racer_encode_frame(e, img, w * 4, 0, out, 8 << 20);
    printf("noise repeated: %zu bytes (other buffer still had bars), then %zu bytes\n", r1, r2);
    racer_enc_free(e);

    /* Double-buffer check on a 64x8 screen (2 tiles): count tiles per frame. */
    e = racer_enc_new(64, 8, 95, 95);
    uint8_t small[64 * 8 * 4];
    memset(small, 0x40, sizeof small);
    int expect[] = {2, 2, 0, 1, 1, 0}; /* reset: 2 whole frames; then tile 1 changes before frame 3 */
    for (int f = 0; f < 6; f++) {
        if (f == 3)
            for (int y = 0; y < 8; y++) memset(small + y * 256 + 128, 0xC0, 128);
        size_t len = racer_encode_frame(e, small, 64 * 4, 0, out, 8 << 20);
        int tiles = 0;
        for (size_t p = 0; len && p < len && memcmp(out + p, "\xff\xd9\xff\xff", 4); tiles++) {
            uint32_t hdr;
            memcpy(&hdr, out + p, 4);
            p += 4 + (hdr & 0x3FC) + 4;
        }
        if (tiles != expect[f]) {
            printf("FAIL double-buffer frame %d: %d tiles, expected %d\n", f, tiles, expect[f]);
            return 1;
        }
    }
    printf("ok  double-buffer: changed tile sent to both screen buffers, then skipped\n");
    racer_enc_free(e);

    /* Leak check: re-encode full frames, alternating two pictures whose tiles compress to
     * different sizes (what leaked libjpeg buffers before). Resident memory must stay flat. */
    {
        uint8_t *a = malloc((size_t)w * h * 4), *b2 = malloc((size_t)w * h * 4);
        for (size_t i = 0; i < (size_t)w * h * 4; i++)
            a[i] = (uint8_t)((i * 2654435761u) >> 13), b2[i] = (uint8_t)(i / 4 % 7 * 30);
        e = racer_enc_new(w, h, 95, 60);
        long rss0 = 0, rss1 = 0, pg = sysconf(_SC_PAGESIZE) / 1024;
        for (int f = 0; f < 200; f++) {
            racer_encode_frame(e, f & 1 ? b2 : a, w * 4, 1, out, 8 << 20);
            if (f == 9 || f == 199) { /* after warm-up, and at the end */
                FILE *st = fopen("/proc/self/statm", "r");
                long size, res;
                if (fscanf(st, "%ld %ld", &size, &res) == 2)
                    *(f == 9 ? &rss0 : &rss1) = res * pg;
                fclose(st);
            }
        }
        racer_enc_free(e);
        free(a), free(b2);
        if (rss1 - rss0 > 20 * 1024) {
            printf("FAIL leak: resident memory grew %ld KB over 190 frames\n", rss1 - rss0);
            return 1;
        }
        printf("ok  no leak: resident memory grew %ld KB over 190 full frames\n", rss1 - rss0);
    }

    /* Adaptive quality on the same 2-tile screen: a change is "big" here, so it goes out at q_lo
     * to both buffers, then gets re-sent at q_hi to both, then nothing. */
    e = racer_enc_new(64, 8, 95, 60);
    memset(small, 0x40, sizeof small);
    int at[][2] = {{2, 95}, {2, 95}, {0, 0}, {1, 60}, {1, 60}, {1, 95}, {1, 95}, {0, 0}}; /* tiles, quality */
    for (int f = 0; f < 8; f++) {
        if (f == 3)
            for (int y = 0; y < 8; y++) memset(small + y * 256 + 128, 0xC0, 128);
        size_t len = racer_encode_frame(e, small, 64 * 4, 0, out, 8 << 20);
        int tiles = 0;
        for (size_t p = 0; len && p < len && memcmp(out + p, "\xff\xd9\xff\xff", 4); tiles++) {
            uint32_t hdr;
            memcpy(&hdr, out + p, 4);
            p += 4 + (hdr & 0x3FC) + 4;
        }
        if (tiles != at[f][0] || (tiles && racer_enc_quality(e) != at[f][1])) {
            printf("FAIL adaptive frame %d: %d tiles at q%d, expected %d at q%d\n", f, tiles,
                   racer_enc_quality(e), at[f][0], at[f][1]);
            return 1;
        }
    }
    printf("ok  adaptive: change sent at q60 to both buffers, then refined at q95 to both\n");
    racer_enc_free(e);

    /* The tables libjpeg encodes with must equal what SetQuantTable tells the screen. */
    for (int q = 10; q <= 100; q += 5) {
        uint8_t dqt[138];
        racer_dqt_payload(dqt, q);
        e = racer_enc_new(64, 8, q, q);
        for (int t = 0; t < 2; t++)
            for (int i = 0; i < 64; i++) /* libjpeg keeps quantval in natural order too */
                if (e->band[0].c.quant_tbl_ptrs[t]->quantval[i] != dqt[t * 69 + 5 + i]) {
                    printf("FAIL quality %d table %d entry %d: libjpeg %u, payload %u\n", q, t, i,
                           e->band[0].c.quant_tbl_ptrs[t]->quantval[i], dqt[t * 69 + 5 + i]);
                    return 1;
                }
        racer_enc_free(e);
    }
    printf("ok  quant tables match SetQuantTable payload at quality 10-100\n");
    return 0;
}
#endif
