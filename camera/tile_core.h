#ifndef MAPPLE_TILE_CORE_H
#define MAPPLE_TILE_CORE_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

enum { tile_offset_align = 2, tile_buffer_align = 1, tile_limit = 1024,
       tile_stream_limit = 4 * 1024 * 1024 };
struct tile_units {
    const uint8_t *ps[3];
    size_t ps_len[3], sample_len;
};
static inline bool tile_dims(int w, int h)
{
    return w >= 8 && h >= 8 && w <= tile_limit && h <= tile_limit && !(w % 8 || h % 8);
}
/* Operate on visible plane dimensions. The last visible row/column fills
 * both an incomplete edge tile and any space outside the requested rect. */
static inline bool tile_copy(uint8_t *dst, size_t ds, int w, int h,
    const uint8_t *src, size_t ss, size_t sw, size_t sh, int x, int y,
    int rw, int rh, unsigned step, unsigned channel)
{
    if (!dst || !src || !step || channel >= step || w < 1 || h < 1 ||
        w > tile_limit || h > tile_limit) return false;
    if (!sw || !sh || sw > SIZE_MAX / step || ss < sw * step ||
        sh > SIZE_MAX / ss || ds < (size_t)w || ds > SIZE_MAX / (size_t)h ||
        x < 0 || y < 0 || (size_t)x >= sw || (size_t)y >= sh ||
        rw <= 0 || rh <= 0 || rw > w || rh > h) return false;
    size_t cols = sw - (size_t)x, rows = sh - (size_t)y;
    if (cols > (size_t)rw) cols = (size_t)rw;
    if (rows > (size_t)rh) rows = (size_t)rh;
    for (size_t j = 0; j < (size_t)h; j++) {
        const uint8_t *row = src + (y + (j < rows ? j : rows-1)) * ss + (size_t)x * step + channel;
        for (size_t i = 0; i < (size_t)w; i++)
            dst[j * ds + i] = row[(i < cols ? i : cols-1) * step];
    }
    return true;
}
static inline size_t tile_prefix(const uint8_t *p, size_t n)
{
    if (n >= 3 && !p[0] && !p[1]) {
        if (p[2] == 1) return 3;
        if (n >= 4 && !p[2] && p[3] == 1) return 4;
    }
    return 0;
}
/* Only a fresh independent 8-bit IDR picture from our pinned encoder. */
static inline bool tile_split(const uint8_t *p, size_t n, struct tile_units *u,
    uint8_t *sample, size_t room)
{
    bool idr = false;
    memset(u, 0, sizeof *u);
    if (!p || !n || n > tile_stream_limit) return false;
    while (n) {
        size_t prefix = tile_prefix(p,n);
        if (!prefix) return false;
        p += prefix;
        n -= prefix;
        size_t next = 0;
        while (next < n && !tile_prefix(p+next,n-next)) next++;
        size_t len = next;
        while (len && !p[len-1]) len--;
        if (len < 3 || (p[0] & 0x81) || p[1] != 1) return false;
        unsigned type = p[0] >> 1;
        if (type >= 32 && type <= 34) {
            unsigned k = type - 32;
            if (u->ps[k] || len > UINT16_MAX) return false;
            u->ps[k] = p;
            u->ps_len[k] = len;
        } else if (type == 19 || type == 20 || type == 39 || type == 40) {
            if (type == 19 || type == 20) idr = true;
            if (room < len+4) return false;
            room -= len+4;
            if (sample) {
                uint8_t *s = sample + u->sample_len;
                s[0]=len>>24; s[1]=len>>16; s[2]=len>>8; s[3]=len;
                memcpy(s+4,p,len);
            }
            u->sample_len += len+4;
        } else if (type != 35) return false;
        p += next;
        n -= next;
    }
    return idr && u->ps[0] && u->ps[1] && u->ps[2];
}
/* Validate CoreMedia's generated hvcC, including every parameter-set byte. */
static inline bool tile_hvcc(const uint8_t *p, size_t n, const struct tile_units *u)
{
    if (!p || n < 23 || p[0] != 1 || (p[21]&3) != 3) return false;
    unsigned arrays = p[22], seen = 0;
    p += 23; n -= 23;
    while (arrays--) {
        if (n < 3) return false;
        unsigned type = *p & 63, count = (p[1]<<8)|p[2];
        p += 3; n -= 3;
        while (count--) {
            if (n < 2) return false;
            size_t len = (p[0]<<8)|p[1];
            p += 2; n -= 2;
            if (!len || len > n) return false;
            if (type >= 32 && type <= 34) {
                unsigned k = type-32;
                if ((seen & (1u<<k)) || len != u->ps_len[k] || memcmp(p,u->ps[k],len)) return false;
                seen |= 1u<<k;
            }
            p += len; n -= len;
        }
    }
    return !n && seen == 7;
}
#endif
