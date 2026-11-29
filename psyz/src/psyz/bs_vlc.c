/*
 * BS bitstream -> MDEC run-level codes: the work of DecDCTvlc (libpress.c).
 *
 * Decodes one BS frame (versions 1-3, as used by Resident Evil 2's room backgrounds and STR
 * movies) into the layout PSY-Q's DecDCTvlc writes: word 0 = 0x38000000 | <RL size in 32-bit
 * words>, then 16-bit codes (block = qscale << 10 | DC, then run << 10 | AC ..., 0xFE00 end of
 * block). Taken from the Resident Evil 2 PS2/PC ports (bio2 ps2/src/mock/mdec_core.c), where it
 * was checked against the retail backgrounds.
 *
 * References: PSX-SPX "MDEC" and "CDROM - Video CDs / BS format"; MPEG-1 DCT coefficient table
 * B.14 (the "next" variant: EOB = 10, run 0 / level 1 = 11s).
 */
#include <string.h>

typedef unsigned char  mdec_u8;
typedef unsigned short mdec_u16;
typedef unsigned int   mdec_u32;

int Psyz_BsVlc(const void *bs, void *out);

/* ===================================================================== VLC ===== */

/* MPEG-1 dct_coeff_next: code (without the sign bit), length, run, level */
typedef struct { mdec_u16 code; mdec_u8 len, run, level; } mdec_vlc_ent;

static const mdec_vlc_ent mdec_ac_table[] = {
    /* run 0 */
    {0x3, 2, 0, 1}, {0x4, 4, 0, 2}, {0x5, 5, 0, 3}, {0x6, 7, 0, 4}, {0x26, 8, 0, 5}, {0x21, 8, 0, 6},
    {0xa, 10, 0, 7}, {0x1d, 12, 0, 8}, {0x18, 12, 0, 9}, {0x13, 12, 0, 10}, {0x10, 12, 0, 11},
    {0x1a, 13, 0, 12}, {0x19, 13, 0, 13}, {0x18, 13, 0, 14}, {0x17, 13, 0, 15},
    {0x1f, 14, 0, 16}, {0x1e, 14, 0, 17}, {0x1d, 14, 0, 18}, {0x1c, 14, 0, 19}, {0x1b, 14, 0, 20},
    {0x1a, 14, 0, 21}, {0x19, 14, 0, 22}, {0x18, 14, 0, 23}, {0x17, 14, 0, 24}, {0x16, 14, 0, 25},
    {0x15, 14, 0, 26}, {0x14, 14, 0, 27}, {0x13, 14, 0, 28}, {0x12, 14, 0, 29}, {0x11, 14, 0, 30},
    {0x10, 14, 0, 31}, {0x18, 15, 0, 32}, {0x17, 15, 0, 33}, {0x16, 15, 0, 34}, {0x15, 15, 0, 35},
    {0x14, 15, 0, 36}, {0x13, 15, 0, 37}, {0x12, 15, 0, 38}, {0x11, 15, 0, 39}, {0x10, 15, 0, 40},
    /* run 1 */
    {0x3, 3, 1, 1}, {0x6, 6, 1, 2}, {0x25, 8, 1, 3}, {0xc, 10, 1, 4}, {0x1b, 12, 1, 5},
    {0x16, 13, 1, 6}, {0x15, 13, 1, 7}, {0x1f, 15, 1, 8}, {0x1e, 15, 1, 9}, {0x1d, 15, 1, 10},
    {0x1c, 15, 1, 11}, {0x1b, 15, 1, 12}, {0x1a, 15, 1, 13}, {0x19, 15, 1, 14}, {0x13, 16, 1, 15},
    {0x12, 16, 1, 16}, {0x11, 16, 1, 17}, {0x10, 16, 1, 18},
    /* runs 2-6 */
    {0x5, 4, 2, 1}, {0x4, 7, 2, 2}, {0xb, 10, 2, 3}, {0x14, 12, 2, 4}, {0x14, 13, 2, 5},
    {0x7, 5, 3, 1}, {0x24, 8, 3, 2}, {0x1c, 12, 3, 3}, {0x13, 13, 3, 4},
    {0x6, 5, 4, 1}, {0xf, 10, 4, 2}, {0x12, 12, 4, 3},
    {0x7, 6, 5, 1}, {0x9, 10, 5, 2}, {0x12, 13, 5, 3},
    {0x5, 6, 6, 1}, {0x1e, 12, 6, 2}, {0x14, 16, 6, 3},
    /* runs 7-16 */
    {0x4, 6, 7, 1}, {0x15, 12, 7, 2}, {0x7, 7, 8, 1}, {0x11, 12, 8, 2}, {0x5, 7, 9, 1},
    {0x11, 13, 9, 2}, {0x27, 8, 10, 1}, {0x10, 13, 10, 2}, {0x23, 8, 11, 1}, {0x1a, 16, 11, 2},
    {0x22, 8, 12, 1}, {0x19, 16, 12, 2}, {0x20, 8, 13, 1}, {0x18, 16, 13, 2}, {0xe, 10, 14, 1},
    {0x17, 16, 14, 2}, {0xd, 10, 15, 1}, {0x16, 16, 15, 2}, {0x8, 10, 16, 1}, {0x15, 16, 16, 2},
    /* runs 17-31, level 1 */
    {0x1f, 12, 17, 1}, {0x1a, 12, 18, 1}, {0x19, 12, 19, 1}, {0x17, 12, 20, 1}, {0x16, 12, 21, 1},
    {0x1f, 13, 22, 1}, {0x1e, 13, 23, 1}, {0x1d, 13, 24, 1}, {0x1c, 13, 25, 1}, {0x1b, 13, 26, 1},
    {0x1f, 16, 27, 1}, {0x1e, 16, 28, 1}, {0x1d, 16, 29, 1}, {0x1c, 16, 30, 1}, {0x1b, 16, 31, 1},
};

/* 16-bit lookahead table: len(5) << 11 | run(5) << 6 | level(6); 0 = invalid */
#define VLC_EOB 0xFFFF
#define VLC_ESC 0xFFFE
static mdec_u16 mdec_ac_lut[65536];
static int mdec_lut_ready;

static void mdec_build_lut(void)
{
    unsigned i, j;
    memset(mdec_ac_lut, 0, sizeof mdec_ac_lut);
    for (i = 0; i < sizeof mdec_ac_table / sizeof mdec_ac_table[0]; i++) {
        const mdec_vlc_ent *e = &mdec_ac_table[i];
        unsigned shift = 16 - e->len, base = (unsigned)e->code << shift;
        mdec_u16 v = (mdec_u16)((e->len << 11) | (e->run << 6) | e->level);
        for (j = 0; j < (1u << shift); j++)
            mdec_ac_lut[base + j] = v;
    }
    for (j = 0; j < (1u << 14); j++) mdec_ac_lut[(0x2u << 14) + j] = VLC_EOB; /* 10 */
    for (j = 0; j < (1u << 10); j++) mdec_ac_lut[(0x1u << 10) + j] = VLC_ESC; /* 000001 */
    mdec_lut_ready = 1;
}

/* --- bit reader: 16-bit little-endian words, most significant bit first --- */
typedef struct {
    const mdec_u16 *p;
    mdec_u32 buf;  /* left-aligned */
    int bits;
} mdec_bits;

static void br_fill(mdec_bits *b)
{
    while (b->bits <= 16) {
        b->buf |= (mdec_u32)(*b->p++) << (16 - b->bits);
        b->bits += 16;
    }
}
static mdec_u32 br_peek(mdec_bits *b, int n) { br_fill(b); return b->buf >> (32 - n); }
static void br_skip(mdec_bits *b, int n) { b->buf <<= n; b->bits -= n; }
static mdec_u32 br_get(mdec_bits *b, int n) { mdec_u32 v; if (!n) return 0; v = br_peek(b, n); br_skip(b, n); return v; }

/* MPEG-1 DC size VLCs (luminance / chrominance), used by BS v3 */
static int dc_size_luma(mdec_bits *b)
{
    mdec_u32 v = br_peek(b, 7);
    if ((v >> 5) == 0x0) { br_skip(b, 2); return 1; }   /* 00 */
    if ((v >> 5) == 0x1) { br_skip(b, 2); return 2; }   /* 01 */
    if ((v >> 4) == 0x4) { br_skip(b, 3); return 0; }   /* 100 */
    if ((v >> 4) == 0x5) { br_skip(b, 3); return 3; }   /* 101 */
    if ((v >> 4) == 0x6) { br_skip(b, 3); return 4; }   /* 110 */
    if ((v >> 3) == 0xE) { br_skip(b, 4); return 5; }   /* 1110 */
    if ((v >> 2) == 0x1E) { br_skip(b, 5); return 6; }  /* 11110 */
    if ((v >> 1) == 0x3E) { br_skip(b, 6); return 7; }  /* 111110 */
    if (v == 0x7E) { br_skip(b, 7); return 8; }         /* 1111110 */
    return -1;
}

static int dc_size_chroma(mdec_bits *b)
{
    mdec_u32 v = br_peek(b, 8);
    if ((v >> 6) == 0x0) { br_skip(b, 2); return 0; }   /* 00 */
    if ((v >> 6) == 0x1) { br_skip(b, 2); return 1; }   /* 01 */
    if ((v >> 6) == 0x2) { br_skip(b, 2); return 2; }   /* 10 */
    if ((v >> 5) == 0x6) { br_skip(b, 3); return 3; }   /* 110 */
    if ((v >> 4) == 0xE) { br_skip(b, 4); return 4; }   /* 1110 */
    if ((v >> 3) == 0x1E) { br_skip(b, 5); return 5; }  /* 11110 */
    if ((v >> 2) == 0x3E) { br_skip(b, 6); return 6; }  /* 111110 */
    if ((v >> 1) == 0x7E) { br_skip(b, 7); return 7; }  /* 1111110 */
    if (v == 0xFE) { br_skip(b, 8); return 8; }         /* 11111110 */
    return -1;
}

static int dc_diff(mdec_bits *b, int size)
{
    int v;
    if (size == 0)
        return 0;
    v = (int)br_get(b, size);
    if (!(v & (1 << (size - 1))))
        v -= (1 << size) - 1;
    return v;
}

/*
 *  Decodes one BS frame into RL codes at out (16-bit units, word 0 = MDEC command).
 *  The frame length comes from the BS header: halfword 0 is the RL size in 32-bit words, which
 *  is also how many codes the real DecDCTvlc emits (it pads the last word with 0xFE00).
 *  Returns the number of 32-bit words written including the command word, or -1 on a bad stream.
 */
int Psyz_BsVlc(const void *bs, void *out)
{
    const mdec_u16 *h = (const mdec_u16 *)bs;
    mdec_u16 *o = (mdec_u16 *)out + 2;
    unsigned rl_words = h[0], q = h[2], ver = h[3];
    unsigned total = rl_words * 2, n = 0;
    int pred[3] = { 0, 0, 0 }; /* v3 DC predictors: Cr, Cb, Y */
    mdec_bits b;

    if (!mdec_lut_ready)
        mdec_build_lut();
    if (h[1] != 0x3800 || ver < 1 || ver > 3)
        return -1;
    b.p = h + 4;
    b.buf = 0;
    b.bits = 0;

    while (n < total) {
        int blk;
        for (blk = 0; blk < 6 && n < total; blk++) {
            int dc, k = 0;
            if (ver == 3) {
                int comp = blk < 2 ? blk : 2;
                int size = comp == 2 ? dc_size_luma(&b) : dc_size_chroma(&b);
                if (size < 0)
                    goto done; /* end-of-frame / padding */
                pred[comp] += dc_diff(&b, size) * 4;
                dc = pred[comp];
            } else {
                dc = (int)br_get(&b, 10);
                if (dc & 0x200)
                    dc -= 0x400;
            }
            o[n++] = (mdec_u16)((q << 10) | (dc & 0x3FF));
            for (;;) {
                mdec_u16 v;
                int run, level;
                if (n >= total)
                    goto done;
                v = mdec_ac_lut[br_peek(&b, 16)];
                if (v == VLC_EOB) {
                    br_skip(&b, 2);
                    o[n++] = 0xFE00;
                    break;
                }
                if (v == VLC_ESC) {
                    br_skip(&b, 6);
                    run = (int)br_get(&b, 6);
                    level = (int)br_get(&b, 10);
                    if (level & 0x200)
                        level -= 0x400;
                } else if (v == 0) {
                    goto done; /* zero padding: the header's RL size is rounded up */
                } else {
                    br_skip(&b, v >> 11);
                    run = (v >> 6) & 0x1F;
                    level = v & 0x3F;
                    if (br_get(&b, 1))
                        level = -level;
                }
                k += run + 1;
                if (k > 63)
                    goto done; /* corrupt or padding */
                o[n++] = (mdec_u16)((run << 10) | (level & 0x3FF));
            }
        }
    }
done:
    while (n < total)
        o[n++] = 0xFE00;
    ((mdec_u32 *)out)[0] = 0x38000000u | rl_words;
    return (int)rl_words + 1;
}
