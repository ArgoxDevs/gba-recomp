/* The PPU, a scanline at a time: text backgrounds, affine backgrounds, bitmap modes 3-5, sprites (regular and affine), windows,
   alpha blending, brightness and mosaic. Output: a 240x160 XRGB frame (`ppu_frame`). Written from the hardware description, not from another emulator. */
#include "gba_sys.h"
#include <stdio.h>
#include <string.h>

uint32_t ppu_frame[160][240];

#define TRANSPARENT 0x8000u /* bit 15 of a layer pixel: nothing here */
#define OBJ 4
#define BACKDROP 5

static uint16_t bg_line[4][240 + 16]; /* 8 pixels of margin on each side: the tiles are drawn whole */
static uint16_t obj_col[240];
static uint8_t obj_pri[240], obj_semi[240], obj_win[240];
static int obj_any, obj_any_semi, obj_any_win; /* what the sprites of this line left */
static uint32_t rgb_lut[0x8000];
static int32_t aff_x[2], aff_y[2]; /* the internal reference points of BG2 and BG3 */

static inline u32 pal16(u32 i) { return ((const uint16_t *)rt_pal)[i] & 0x7FFF; }
static uint32_t to_rgb(u32 c) { return ((c & 31) * 255 / 31) << 16 | (((c >> 5) & 31) * 255 / 31) << 8 | (((c >> 10) & 31) * 255 / 31); }
static u32 reg(u32 off) { return io_get16(off); }

/* a write to BG2X, BG2Y, BG3X or BG3Y (off: 0x28..0x2E, 0x38..0x3E) counts from the next line on, also in the middle of the picture */
void ppu_affine_write(u32 off) {
    int32_t *a = off & 4 ? aff_y : aff_x;
    off &= ~3u;
    a[(off >> 4) - 2] = (int32_t)((reg(off) | (reg(off + 2) << 16)) << 4) >> 4;
}
static void load_affine(void) { for (u32 off = 0x28; off < 0x40; off += off == 0x2C ? 12 : 4) ppu_affine_write(off); }

/* VRAM is 96 KB: offsets 0x18000..0x1FFFF mirror 0x10000..0x17FFF */
static inline u32 vram_off(u32 o) { o &= 0x1FFFF; return o >= 0x18000 ? o - 0x8000 : o; }

/* The 8 pixels of a row of a tile (at `o` in VRAM) as palette indexes, the first one in the lowest byte; 0 = transparent. */
static inline u64 tile_row(u32 o, int pal256, int flip) {
    u64 v;
    if (pal256) {
        if (o >= 0x18000) return 0;
        memcpy(&v, rt_vram + o, 8);
    } else {
        u32 w;
        if (o >= 0x18000) return 0;
        memcpy(&w, rt_vram + o, 4);
        if (!w) return 0;
        v = w; /* spread the 8 nibbles, one to a byte */
        v = (v | v << 16) & 0x0000FFFF0000FFFFull;
        v = (v | v << 8) & 0x00FF00FF00FF00FFull;
        v = (v | v << 4) & 0x0F0F0F0F0F0F0F0Full;
    }
    if (flip && v) {
        v = (v & 0x00FF00FF00FF00FFull) << 8 | (v >> 8 & 0x00FF00FF00FF00FFull);
        v = (v & 0x0000FFFF0000FFFFull) << 16 | (v >> 16 & 0x0000FFFF0000FFFFull);
        v = v << 32 | v >> 32;
    }
    return v;
}

static void text_bg(int n, int y) {
    u32 cnt = reg(0x08 + n * 2);
    u32 cbase = ((cnt >> 2) & 3) * 0x4000, sbase = ((cnt >> 8) & 0x1F) * 0x800, size = cnt >> 14;
    int pal256 = (cnt >> 7) & 1;
    u32 hofs = reg(0x10 + n * 4) & 0x1FF, vofs = reg(0x12 + n * 4) & 0x1FF;
    u32 sy = (y + vofs) & ((size & 2) ? 511 : 255), wmask = (size & 1) ? 63 : 31; /* in tiles */
    u32 row = sbase + ((sy >> 3) & 31) * 64;
    if (sy & 256) row += size == 3 ? 0x1000 : 0x800;
    uint16_t *out = bg_line[n] + 8 - (hofs & 7);
    for (int i = 0; i < 31; i++, out += 8) {
        u32 tx = ((hofs >> 3) + i) & wmask;
        u32 e = *(const uint16_t *)(rt_vram + vram_off(row + (tx & 31) * 2 + ((tx & 32) ? 0x800 : 0)));
        u32 ty = (e & 0x800) ? 7 - (sy & 7) : sy & 7, tile = e & 0x3FF;
        u64 px = tile_row(cbase + (pal256 ? tile * 64 + ty * 8 : tile * 32 + ty * 4), pal256, e & 0x400);
        if (!px) continue; /* the line starts transparent */
        const uint16_t *pal = (const uint16_t *)rt_pal + (pal256 ? 0 : (e >> 12) * 16);
        for (int k = 0; k < 8; k++, px >>= 8) if (px & 255) out[k] = pal[px & 255] & 0x7FFF;
    }
}

static void affine_bg(int n, int back) { /* back: lines above this one where the mosaic takes the picture from */
    uint16_t *out = bg_line[n] + 8;
    int k = n - 2;
    u32 cnt = reg(0x08 + n * 2), pb = 0x20 + k * 0x10;
    u32 cbase = ((cnt >> 2) & 3) * 0x4000, sbase = ((cnt >> 8) & 0x1F) * 0x800, size = cnt >> 14;
    int wrap = (cnt >> 13) & 1;
    int32_t pa = (int16_t)reg(pb), pc = (int16_t)reg(pb + 4);
    int32_t dim = 128 << size;
    int32_t x = aff_x[k] - back * (int16_t)reg(pb + 2), y = aff_y[k] - back * (int16_t)reg(pb + 6);
    for (int i = 0; i < 240; i++, x += pa, y += pc) {
        int32_t tx = x >> 8, ty = y >> 8;
        if ((u32)tx >= (u32)dim || (u32)ty >= (u32)dim) {
            if (!wrap) continue;
            tx &= dim - 1; ty &= dim - 1;
        }
        u32 tile = rt_vram[vram_off(sbase + (ty >> 3) * (dim >> 3) + (tx >> 3))];
        u32 o = cbase + tile * 64 + (ty & 7) * 8 + (tx & 7);
        u32 col = o < 0x18000 ? rt_vram[o] : 0;
        if (col) out[i] = pal16(col);
    }
}

static void bitmap_bg(int mode, int y, u32 dispcnt) {
    uint16_t *out = bg_line[2] + 8;
    u32 frame = (dispcnt & 0x10) ? 0xA000 : 0;
    if (mode == 3) {
        const uint16_t *p = (const uint16_t *)rt_vram + y * 240;
        for (int x = 0; x < 240; x++) out[x] = p[x] & 0x7FFF;
    } else if (mode == 4) {
        const uint8_t *p = rt_vram + frame + y * 240;
        for (int x = 0; x < 240; x++) if (p[x]) out[x] = pal16(p[x]);
    } else if (y < 128) {
        const uint16_t *p = (const uint16_t *)(rt_vram + frame) + y * 160;
        for (int x = 0; x < 160; x++) out[x] = p[x] & 0x7FFF;
    }
}

/* the horizontal mosaic of a background: every block of `size` pixels takes the colour of its first one */
static void mosaic_line(uint16_t *p, int size) {
    for (int x = 0; x < 240; x += size) for (int k = 1; k < size && x + k < 240; k++) p[x + k] = p[x];
}

static const uint8_t obj_w[4][4] = {{8, 16, 32, 64}, {16, 32, 32, 64}, {8, 8, 16, 32}, {0, 0, 0, 0}};
static const uint8_t obj_h[4][4] = {{8, 16, 32, 64}, {8, 8, 16, 32}, {16, 32, 32, 64}, {0, 0, 0, 0}};

static inline void obj_pixel(int sx, u32 col, const uint16_t *pal, int om, int pri) {
    if (om == 2) { obj_win[sx] = 1; obj_any_win = 1; return; }
    if (pri >= obj_pri[sx]) return; /* among the sprites of a priority the first one wins */
    obj_pri[sx] = (uint8_t)pri;
    obj_semi[sx] = om == 1;
    obj_col[sx] = pal[col] & 0x7FFF;
    obj_any |= 1 << pri;
    obj_any_semi |= om == 1;
}

static void objs(int y, u32 dispcnt) {
    obj_any = obj_any_semi = obj_any_win = 0;
    if (!(dispcnt & 0x1000)) return;
    memset(obj_pri, 255, sizeof obj_pri);
    memset(obj_win, 0, sizeof obj_win);
    int mode = dispcnt & 7, one_d = (dispcnt >> 6) & 1;
    int mh = ((reg(0x4C) >> 8) & 15) + 1, mv = (reg(0x4C) >> 12) + 1; /* the size of the mosaic of the sprites */
    for (int i = 0; i < 128; i++) {
        const uint16_t *o = (const uint16_t *)rt_oam + i * 4;
        u32 a0 = o[0], a1 = o[1], a2 = o[2];
        int affine = (a0 >> 8) & 1, dbl = (a0 >> 9) & 1;
        if (!affine && dbl) continue; /* disabled */
        int om = (a0 >> 10) & 3, shape = a0 >> 14, sz = a1 >> 14;
        if (om == 3 || shape == 3) continue;
        int w = obj_w[shape][sz], h = obj_h[shape][sz];
        int bw = w, bh = h; /* the box on screen */
        if (affine && dbl) { bw *= 2; bh *= 2; }
        int ox = a1 & 511, ry = (y - (int)(a0 & 255)) & 255;
        if (ox >= 256) ox -= 512;
        if (ry >= bh || ox >= 240 || ox + bw <= 0) continue;
        int pal256 = (a0 >> 13) & 1, pri = (a2 >> 10) & 3;
        u32 tile = a2 & 0x3FF, stride = one_d ? (u32)(w >> 3) << pal256 : 32;
        const uint16_t *pal = (const uint16_t *)rt_pal + 256 + (pal256 ? 0 : (a2 >> 12) * 16);
        int mosaic = ((a0 >> 12) & 1) && (mh > 1 || mv > 1);
        if (mosaic) { ry -= y % mv; if (ry < 0) ry = 0; }
        if (!affine && !mosaic) {
            int ty = (a1 & 0x2000) ? h - 1 - ry : ry, flip = (a1 >> 12) & 1;
            for (int cx = 0; cx < w; cx += 8) {
                int sx = ox + cx;
                if (sx <= -8 || sx >= 240) continue;
                u32 t = (tile + (ty >> 3) * stride + ((u32)((flip ? w - 8 - cx : cx) >> 3) << pal256)) & 0x3FF;
                if (mode >= 3 && t < 512) continue;
                u64 px = tile_row(0x10000 + t * 32 + ((ty & 7) << (2 + pal256)), pal256, flip);
                for (int k = 0; px; k++, px >>= 8) if ((px & 255) && (u32)(sx + k) < 240) obj_pixel(sx + k, px & 255, pal, om, pri);
            }
            continue;
        }
        const int16_t *p = (const int16_t *)rt_oam + ((a1 >> 9) & 31) * 16;
        int32_t pa = p[3], pb = p[7], pc = p[11], pd = p[15];
        int from = ox < 0 ? -ox : 0, to = ox + bw > 240 ? 240 - ox : bw, dy = ry - bh / 2;
        for (int bx = from; bx < to; bx++) {
            int mx = mosaic ? bx - (ox + bx) % mh : bx, tx, ty;
            if (mx < 0) mx = 0;
            if (affine) {
                int dx = mx - bw / 2;
                tx = ((pa * dx + pb * dy) >> 8) + w / 2; ty = ((pc * dx + pd * dy) >> 8) + h / 2;
            } else { tx = (a1 & 0x1000) ? w - 1 - mx : mx; ty = (a1 & 0x2000) ? h - 1 - ry : ry; }
            if ((u32)tx >= (u32)w || (u32)ty >= (u32)h) continue;
            u32 t = (tile + (ty >> 3) * stride + ((u32)(tx >> 3) << pal256)) & 0x3FF, col;
            if (mode >= 3 && t < 512) continue;
            if (pal256) {
                u32 off = 0x10000 + t * 32 + (ty & 7) * 8 + (tx & 7);
                col = off < 0x18000 ? rt_vram[off] : 0;
            } else {
                col = rt_vram[0x10000 + t * 32 + (ty & 7) * 4 + ((tx & 7) >> 1)];
                col = (tx & 1) ? col >> 4 : col & 15;
            }
            if (col) obj_pixel(ox + bx, col, pal, om, pri);
        }
    }
}

/* the pixels x1..x2 of a window (registers WINxH and WINxV), if the line is inside it, get the layers `en` */
static void window_span(uint8_t *we, int y, u32 h, u32 v, u32 en) {
    int x1 = h >> 8, x2 = h & 255, y1 = v >> 8, y2 = v & 255;
    if (x2 > 240 || x1 > x2) x2 = 240;
    if (y2 > 160 || y1 > y2) y2 = 160;
    if (y >= y1 && y < y2 && x1 < x2) memset(we + x1, (int)en, x2 - x1);
}

static inline u32 blend(u32 a, u32 b, u32 eva, u32 evb) {
    u32 r = (a & 31) * eva + (b & 31) * evb, g = ((a >> 5) & 31) * eva + ((b >> 5) & 31) * evb, l = ((a >> 10) & 31) * eva + ((b >> 10) & 31) * evb;
    r >>= 4; g >>= 4; l >>= 4;
    return (r > 31 ? 31 : r) | (g > 31 ? 31 : g) << 5 | (l > 31 ? 31 : l) << 10;
}
static inline u32 brighter(u32 c, u32 k) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r + ((31 - r) * k >> 4)) | (g + ((31 - g) * k >> 4)) << 5 | (b + ((31 - b) * k >> 4)) << 10;
}
static inline u32 darker(u32 c, u32 k) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    return (r - (r * k >> 4)) | (g - (g * k >> 4)) << 5 | (b - (b * k >> 4)) << 10;
}

/* The layers that show on this line, from the front to the back: BG n = n, OBJ + 8 * priority = the sprites of a priority. */
static int layer_order(u32 dc, u32 shown, int *ord) {
    int n = 0;
    for (u32 p = 0; p < 4; p++) {
        if (obj_any & (1 << p)) ord[n++] = OBJ + 8 * p;
        for (int l = 0; l < 4; l++) if ((shown & dc & (0x100u << l)) && (reg(0x08 + l * 2) & 3) == p) ord[n++] = l;
    }
    return n;
}

/* no colour effect: every layer is painted over the ones behind it */
static void compose_plain(uint32_t *dst, const int *ord, int n, const uint8_t *we, u32 backdrop) {
    uint16_t c[240];
    for (int x = 0; x < 240; x++) c[x] = (uint16_t)backdrop;
    while (n--) {
        if (ord[n] < OBJ) {
            const uint16_t *s = bg_line[ord[n]] + 8;
            u32 bit = 1u << ord[n];
            if (we) { for (int x = 0; x < 240; x++) if (!(s[x] & TRANSPARENT) && (we[x] & bit)) c[x] = s[x]; }
            else for (int x = 0; x < 240; x++) c[x] = (s[x] & TRANSPARENT) ? c[x] : s[x];
        } else {
            int p = ord[n] >> 3;
            for (int x = 0; x < 240; x++) if (obj_pri[x] == p && (!we || (we[x] & 0x10))) c[x] = obj_col[x];
        }
    }
    for (int x = 0; x < 240; x++) dst[x] = rgb_lut[c[x]];
}

/* with colour effects: the two topmost layers of every pixel */
static void compose_effects(uint32_t *dst, const int *ord, int n, const uint8_t *we, u32 backdrop, u32 bldcnt) {
    u32 bmode = (bldcnt >> 6) & 3, alpha = reg(0x52), eva = alpha & 31, evb = (alpha >> 8) & 31, bldy = reg(0x54) & 31;
    if (eva > 16) eva = 16;
    if (evb > 16) evb = 16;
    if (bldy > 16) bldy = 16;
    for (int x = 0; x < 240; x++) {
        u32 en = we ? we[x] : 0x3F, c1 = backdrop, c2 = backdrop;
        int l1 = BACKDROP, l2 = BACKDROP, found = 0;
        for (int k = 0; k < n; k++) {
            int l = ord[k];
            u32 col;
            if (l < OBJ) {
                col = bg_line[l][8 + x];
                if ((col & TRANSPARENT) || !(en & (1u << l))) continue;
            } else {
                if (obj_pri[x] != l >> 3 || !(en & 0x10)) continue;
                col = obj_col[x]; l = OBJ;
            }
            if (found) { l2 = l; c2 = col; break; }
            l1 = l; c1 = col; found = 1;
        }
        if (en & 0x20) {
            u32 first = (bldcnt >> l1) & 1, second = (bldcnt >> (8 + l2)) & 1;
            if (second && ((l1 == OBJ && obj_semi[x]) || (bmode == 1 && first))) c1 = blend(c1, c2, eva, evb);
            else if (bmode == 2 && first) c1 = brighter(c1, bldy);
            else if (bmode == 3 && first) c1 = darker(c1, bldy);
        }
        dst[x] = rgb_lut[c1];
    }
}

void ppu_line(int y) {
    u32 dc = reg(IO_DISPCNT);
    uint32_t *dst = ppu_frame[y];
    if (!rgb_lut[1]) for (u32 i = 0; i < 0x8000; i++) rgb_lut[i] = to_rgb(i);
    if (y == 0) load_affine();
    if (dc & 0x80) { for (int x = 0; x < 240; x++) dst[x] = 0xFFFFFF; goto next; } /* forced blank */
    int mode = dc & 7;
    /* the backgrounds that each mode has */
    u32 shown = dc & (mode == 0 ? 0xF00 : mode == 1 ? 0x700 : mode == 2 ? 0xC00 : mode <= 5 ? 0x400 : 0);
    for (int n = 0; n < 4; n++) {
        if (!(shown & (0x100u << n))) continue;
        for (int x = 0; x < 240 + 16; x++) bg_line[n][x] = TRANSPARENT;
        u32 mos = (reg(0x08 + n * 2) & 0x40) ? reg(0x4C) : 0;
        int back = y % (int)(((mos >> 4) & 15) + 1);
        if (mode >= 3) bitmap_bg(mode, y - back, dc);
        else if (mode == 0 || n < 2) text_bg(n, y - back);
        else affine_bg(n, back);
        if (mos & 15) mosaic_line(bg_line[n] + 8, (mos & 15) + 1);
    }
    objs(y, dc);

    static uint8_t we_line[240];
    const uint8_t *we = NULL; /* the layers that the windows let through at every pixel (bit 5: the effects); NULL: all */
    if (dc & 0xE000) {
        u32 winin = reg(0x48), winout = reg(0x4A);
        memset(we_line, winout & 0x3F, sizeof we_line);
        if ((dc & 0x8000) && obj_any_win) for (int x = 0; x < 240; x++) if (obj_win[x]) we_line[x] = (winout >> 8) & 0x3F;
        if (dc & 0x4000) window_span(we_line, y, reg(0x42), reg(0x46), (winin >> 8) & 0x3F);
        if (dc & 0x2000) window_span(we_line, y, reg(0x40), reg(0x44), winin & 0x3F);
        we = we_line;
    }
    int ord[8], n = layer_order(dc, shown, ord);
    u32 bldcnt = reg(0x50), backdrop = pal16(0);
    if ((bldcnt & 0xC0) || obj_any_semi) compose_effects(dst, ord, n, we, backdrop, bldcnt);
    else compose_plain(dst, ord, n, we, backdrop);
next:
    /* the affine reference points move by (pb, pd) after every line */
    for (int k = 0; k < 2; k++) {
        aff_x[k] += (int16_t)reg(0x22 + k * 0x10);
        aff_y[k] += (int16_t)reg(0x26 + k * 0x10);
    }
}

void ppu_frame_done(void) {}

int ppu_write_ppm(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "P6\n240 160\n255\n");
    for (int y = 0; y < 160; y++)
        for (int x = 0; x < 240; x++) {
            uint32_t c = ppu_frame[y][x];
            fputc((c >> 16) & 255, f); fputc((c >> 8) & 255, f); fputc(c & 255, f);
        }
    fclose(f);
    return 1;
}

void ppu_state(StateIO *s) { ST(s, aff_x); ST(s, aff_y); }
