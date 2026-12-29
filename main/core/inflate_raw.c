/*
 * Minimal RFC 1951 raw DEFLATE decompressor (based on Mark Adler's public-domain puff algorithm).
 * Used to extract /meta.json and /projects/P0X.tar from EP-133 .pak / .ppak ZIP archives.
 */
#include "inflate_raw.h"
#include <string.h>

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30
#define MAXCODES (MAXLCODES + MAXDCODES)
#define FIXLCODES 288

typedef struct {
    uint8_t *out;
    size_t outlen;
    size_t outcnt;
    const uint8_t *in;
    size_t inlen;
    size_t incnt;
    int bitbuf;
    int bitcnt;
} puff_state_t;

typedef struct {
    int16_t *count;
    int16_t *symbol;
} huffman_t;

static int bits(puff_state_t *s, int need)
{
    long val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->incnt >= s->inlen) {
            return -1;
        }
        val |= (long)(s->in[s->incnt++]) << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = (int)(val >> need);
    s->bitcnt -= need;
    return (int)(val & ((1L << need) - 1));
}

static int stored(puff_state_t *s)
{
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) return -2;
    uint32_t len = (uint32_t)s->in[s->incnt] | ((uint32_t)s->in[s->incnt + 1] << 8);
    uint32_t nlen = (uint32_t)s->in[s->incnt + 2] | ((uint32_t)s->in[s->incnt + 3] << 8);
    s->incnt += 4;
    if ((len & 0xFFFFU) != ((~nlen) & 0xFFFFU)) return -2;
    if (s->incnt + len > s->inlen) return -2;
    if (s->out != NULL) {
        if (s->outcnt + len > s->outlen) return 1;
        memcpy(s->out + s->outcnt, s->in + s->incnt, len);
    }
    s->incnt += len;
    s->outcnt += len;
    return 0;
}

static int decode(puff_state_t *s, const huffman_t *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        int b = bits(s, 1);
        if (b < 0) return -1;
        code |= b;
        int count = h->count[len];
        if (code - count < first) {
            return h->symbol[index + (code - first)];
        }
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -10;
}

static int construct(huffman_t *h, const int16_t *length, int n)
{
    int16_t offs[MAXBITS + 1];
    for (int len = 0; len <= MAXBITS; len++) h->count[len] = 0;
    for (int sym = 0; sym < n; sym++) h->count[length[sym]]++;
    if (h->count[0] == n) return 0;

    int left = 1;
    for (int len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return left;
    }

    offs[1] = 0;
    for (int len = 1; len < MAXBITS; len++) {
        offs[len + 1] = (int16_t)(offs[len] + h->count[len]);
    }
    for (int sym = 0; sym < n; sym++) {
        if (length[sym] != 0) {
            h->symbol[offs[length[sym]]++] = (int16_t)sym;
        }
    }
    return left;
}

static int codes(puff_state_t *s, const huffman_t *lencode, const huffman_t *distcode)
{
    static const int16_t lens[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const int16_t lext[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const int16_t dists[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const int16_t dext[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    for (;;) {
        int symbol = decode(s, lencode);
        if (symbol < 0) return symbol;
        if (symbol < 256) {
            if (s->out != NULL) {
                if (s->outcnt >= s->outlen) return 1;
                s->out[s->outcnt] = (uint8_t)symbol;
            }
            s->outcnt++;
        } else if (symbol > 256) {
            symbol -= 257;
            if (symbol >= 29) return -10;
            int ex = bits(s, lext[symbol]);
            if (ex < 0) return -1;
            int len = lens[symbol] + ex;
            symbol = decode(s, distcode);
            if (symbol < 0) return symbol;
            if (symbol >= 30) return -10;
            ex = bits(s, dext[symbol]);
            if (ex < 0) return -1;
            size_t dist = (size_t)(dists[symbol] + ex);
            if (dist > s->outcnt) return -11;
            if (s->out != NULL) {
                if (s->outcnt + (size_t)len > s->outlen) return 1;
                while (len--) {
                    s->out[s->outcnt] = s->out[s->outcnt - dist];
                    s->outcnt++;
                }
            } else {
                s->outcnt += (size_t)len;
            }
        } else {
            break;
        }
    }
    return 0;
}

static int fixed(puff_state_t *s)
{
    int16_t lencnt[MAXBITS + 1], lensym[FIXLCODES];
    int16_t distcnt[MAXBITS + 1], distsym[MAXDCODES];
    int16_t lengths[FIXLCODES];

    int sym = 0;
    for (; sym < 144; sym++) lengths[sym] = 8;
    for (; sym < 256; sym++) lengths[sym] = 9;
    for (; sym < 280; sym++) lengths[sym] = 7;
    for (; sym < FIXLCODES; sym++) lengths[sym] = 8;
    huffman_t lencode = { lencnt, lensym };
    construct(&lencode, lengths, FIXLCODES);

    for (sym = 0; sym < MAXDCODES; sym++) lengths[sym] = 5;
    huffman_t distcode = { distcnt, distsym };
    construct(&distcode, lengths, MAXDCODES);

    return codes(s, &lencode, &distcode);
}

static int dynamic(puff_state_t *s)
{
    static const int16_t order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    int nlen = bits(s, 5) + 257;
    int ndist = bits(s, 5) + 1;
    int ncode = bits(s, 4) + 4;
    if (nlen < 257 || nlen > MAXLCODES || ndist < 1 || ndist > MAXDCODES) return -3;

    int16_t lengths[MAXCODES];
    int idx = 0;
    for (; idx < ncode; idx++) {
        int b = bits(s, 3);
        if (b < 0) return -1;
        lengths[order[idx]] = (int16_t)b;
    }
    for (; idx < 19; idx++) lengths[order[idx]] = 0;

    int16_t lencnt[MAXBITS + 1], lensym[MAXLCODES];
    int16_t distcnt[MAXBITS + 1], distsym[MAXDCODES];
    huffman_t lencode = { lencnt, lensym };
    huffman_t distcode = { distcnt, distsym };

    int err = construct(&lencode, lengths, 19);
    if (err != 0) return -4;

    idx = 0;
    while (idx < nlen + ndist) {
        int symbol = decode(s, &lencode);
        if (symbol < 0) return symbol;
        if (symbol < 16) {
            lengths[idx++] = (int16_t)symbol;
        } else {
            int16_t len = 0;
            int rep = 0;
            if (symbol == 16) {
                if (idx == 0) return -5;
                len = lengths[idx - 1];
                int ex = bits(s, 2);
                if (ex < 0) return -1;
                rep = 3 + ex;
            } else if (symbol == 17) {
                int ex = bits(s, 3);
                if (ex < 0) return -1;
                rep = 3 + ex;
            } else {
                int ex = bits(s, 7);
                if (ex < 0) return -1;
                rep = 11 + ex;
            }
            if (idx + rep > nlen + ndist) return -6;
            while (rep--) lengths[idx++] = len;
        }
    }

    if (lengths[256] == 0) return -9;
    err = construct(&lencode, lengths, nlen);
    if (err && (err < 0 || nlen != lencode.count[0] + lencode.count[1])) return -7;
    err = construct(&distcode, lengths + nlen, ndist);
    if (err && (err < 0 || ndist != distcode.count[0] + distcode.count[1])) return -8;

    return codes(s, &lencode, &distcode);
}

int inflate_raw(uint8_t *dest, size_t *dest_len, const uint8_t *source, size_t source_len)
{
    if (!dest_len || !source) return -1;
    puff_state_t s = {
        .out = dest,
        .outlen = *dest_len,
        .outcnt = 0,
        .in = source,
        .inlen = source_len,
        .incnt = 0,
        .bitbuf = 0,
        .bitcnt = 0,
    };

    int last = 0, err = 0;
    do {
        last = bits(&s, 1);
        if (last < 0) return -1;
        int type = bits(&s, 2);
        if (type < 0) return -1;
        if (type == 0) err = stored(&s);
        else if (type == 1) err = fixed(&s);
        else if (type == 2) err = dynamic(&s);
        else err = -1;
        if (err != 0) break;
    } while (!last);

    if (err == 0) {
        *dest_len = s.outcnt;
    }
    return err;
}
