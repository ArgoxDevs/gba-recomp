/* The PPU against the slow one it replaced (tools/ppu_ref.c): the same line drawn by both must be the same, pixel by pixel.
   Random video memory and registers, no ROM needed:
     gcc -O2 -Iruntime -o ppu_check tools/ppu_check.c && ./ppu_check [frames] [seed]
   In a real game: compile this file with -DPPU_IN_GAME in the place of runtime/gba_ppu.c; the program stops at the first difference and
   says at exit how many lines were equal. */
#define ppu_line fast_line
#include "../runtime/gba_ppu.c"
#undef ppu_line
#undef TRANSPARENT
#define ppu_line ref_line
#define ppu_frame ref_frame
#define bg_line ref_bg_line
#define obj_col ref_obj_col
#define obj_pri ref_obj_pri
#define obj_semi ref_obj_semi
#define obj_win ref_obj_win
#define aff_x ref_aff_x
#define aff_y ref_aff_y
#define pal16 ref_pal16
#define to_rgb ref_to_rgb
#define reg ref_reg
#define load_affine ref_load_affine
#define vram_off ref_vram_off
#define text_bg ref_text_bg
#define affine_bg ref_affine_bg
#define bitmap_bg ref_bitmap_bg
#define obj_w ref_obj_w
#define obj_h ref_obj_h
#define objs ref_objs
#define in_win ref_in_win
#define blend ref_blend
#include "ppu_ref.c"
#undef ppu_line
#undef ppu_frame
#undef aff_x
#undef aff_y
#undef reg
#include <stdlib.h>

static u32 lines, effects, windows;
/* draws the line with both; 0 = different */
static int both(int y) {
    fast_line(y); ref_line(y);
    lines++; effects += (reg(0x50) & 0xC0) != 0; windows += (reg(0) & 0xE000) != 0;
    for (int x = 0; x < 240; x++) if (ppu_frame[y][x] != ref_frame[y][x]) {
        printf("DIFFERENT at line %d (of %u), x %d: %06X, the reference %06X; DISPCNT %04X BG %04X %04X %04X %04X BLD %04X %04X %04X WIN %04X %04X\n", y, lines, x,
               ppu_frame[y][x], ref_frame[y][x], reg(0), reg(8), reg(10), reg(12), reg(14), reg(0x50), reg(0x52), reg(0x54), reg(0x48), reg(0x4A));
        return 0;
    }
    return !memcmp(aff_x, ref_aff_x, sizeof aff_x) && !memcmp(aff_y, ref_aff_y, sizeof aff_y);
}
static void report(void) { printf("ppu: %u lines equal (%u with effects, %u with windows)\n", lines, effects, windows); }

#ifdef PPU_IN_GAME
void ppu_line(int y) {
    if (!lines) atexit(report);
    if (!both(y)) { fflush(stdout); abort(); }
}
#else
uint8_t rt_ewram[0x40000], rt_iwram[0x8000], rt_pal[0x400], rt_vram[0x18000], rt_oam[0x400], rt_io[0x400];
u32 io_get16(u32 off) { return (u32)rt_io[off] | ((u32)rt_io[off + 1] << 8); }
void io_set16(u32 off, u32 v) { rt_io[off] = (uint8_t)v; rt_io[off + 1] = (uint8_t)(v >> 8); }
void st_blob(StateIO *s, void *p, size_t n) { (void)s; (void)p; (void)n; }
static u32 seed = 1;
static u32 rnd(void) { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; return seed; }
static void registers(void) {
    static const u32 any[] = {0x10, 0x12, 0x14, 0x16, 0x18, 0x1A, 0x1C, 0x1E, 0x28, 0x2C, 0x38, 0x3C, 0x40, 0x42, 0x44, 0x46, 0x48, 0x4A, 0x50, 0x52, 0x54, 8, 10, 12, 14};
    for (unsigned i = 0; i < sizeof any / sizeof any[0]; i++) io_set16(any[i], rnd());
    for (u32 k = 0; k < 0x20; k += 0x10) {
        for (u32 i = 0; i < 8; i += 2) io_set16(0x20 + k + i, (rnd() & 1) ? rnd() : (rnd() % 0x300) - 0x180); /* the matrix */
        io_set16(0x2A + k, (rnd() & 1) ? 0 : rnd()); io_set16(0x2E + k, (rnd() & 1) ? 0 : rnd());
    }
    u32 dc = rnd() & 0xFF7F; /* forced blank only now and then */
    if (rnd() % 3) dc = (dc & ~7u) | rnd() % 3;
    if (rnd() % 2) dc &= 0x1FFF;
    if (rnd() % 40 == 0) dc |= 0x80;
    io_set16(0, dc);
    if (rnd() % 3 == 0) io_set16(0x50, rnd() & 0x3F3F);
}
/* The mosaic, which the reference does not have: with the registers still, each pixel is the one of the corner of its block in the picture
   without mosaic. One layer at a time: a background of any kind, or a sprite that starts at the corner of a block. */
static int mosaic_check(void) {
    static uint32_t plain[160][240];
    u32 what = rnd() % 5, h = 1 + rnd() % 16, v = 1 + rnd() % 16;
    for (u32 i = 0; i < sizeof rt_pal; i++) rt_pal[i] = (uint8_t)rnd();
    for (u32 i = 0; i < sizeof rt_vram; i++) rt_vram[i] = (uint8_t)rnd();
    registers();
    for (u32 i = 8; i < 16; i += 2) io_set16(i, reg(i) | 0x40);
    io_set16(0x50, 0);
    for (int i = 0; i < 128; i++) { rt_oam[i * 8] = 0; rt_oam[i * 8 + 1] = 2; } /* no sprites */
    if (what < 4) io_set16(0, what == 0 ? 0x100 : what == 1 ? 0x401 : what == 2 ? 0x403 : 0x404);
    else {
        u32 a0 = v * (rnd() % 3) | 0x1000 | (rnd() & 0x2000), a1 = h * (rnd() % 5) | 0xC000; /* 64x64, mosaic */
        if (rnd() & 1) a0 |= 0x100; else a1 |= rnd() & 0x3000; /* affine, or flipped */
        ((uint16_t *)rt_oam)[0] = (uint16_t)a0; ((uint16_t *)rt_oam)[1] = (uint16_t)a1; ((uint16_t *)rt_oam)[2] = (uint16_t)rnd();
        for (int i = 0; i < 4; i++) ((int16_t *)rt_oam)[3 + i * 4] = (int16_t)((rnd() % 0x300) - 0x180);
        io_set16(0, 0x1000 | (rnd() & 0x40));
    }
    io_set16(0x4C, 0);
    for (int y = 0; y < 160; y++) fast_line(y);
    memcpy(plain, ppu_frame, sizeof plain);
    io_set16(0x4C, what < 4 ? (h - 1) | (v - 1) << 4 : (h - 1) << 8 | (v - 1) << 12);
    for (int y = 0; y < 160; y++) fast_line(y);
    io_set16(0x4C, 0);
    int sx = 0, sy = 0, ex = 240, ey = 160;
    if (what == 4) { sx = rt_oam[2] | (rt_oam[3] & 1) << 8; sy = rt_oam[0]; ex = sx + 64; ey = sy + 64; } /* the blocks end with the sprite */
    for (int y = sy; y < ey && y < 160; y++) for (int x = sx; x < ex && x < 240; x++) if (ppu_frame[y][x] != plain[y - y % v][x - x % h]) {
        printf("MOSAIC %ux%u of %s wrong at %d,%d\n", h, v, what == 4 ? "a sprite" : "a background", x, y);
        return 0;
    }
    return 1;
}
int main(int argc, char **argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 1500;
    if (argc > 2) seed = (u32)atoi(argv[2]) | 1;
    for (int f = 0; f < frames; f++) {
        for (u32 i = 0; i < sizeof rt_pal; i++) rt_pal[i] = (uint8_t)rnd();
        u32 holes = rnd() % 4; /* from full tiles to nearly empty ones */
        for (u32 i = 0; i < sizeof rt_vram; i += 4) { u32 v = rnd(); if (holes && rnd() % 4 < holes) v = (rnd() & 1) ? 0 : v & 0x0F00F0FF; memcpy(rt_vram + i, &v, 4); }
        for (u32 i = 0; i < sizeof rt_oam; i++) rt_oam[i] = (uint8_t)rnd();
        for (u32 i = 0; i < 128; i++) if (rnd() % 3 == 0) { rt_oam[i * 8 + 1] &= 0xFE; rt_oam[i * 8 + 1] |= 2; } /* some sprites off */
        registers();
        for (int y = 0; y < 160; y++) {
            if (rnd() % 16 == 0) registers(); /* the games change them between lines */
            if (!both(y)) return 1;
        }
    }
    report();
    for (int i = 0; i < frames; i++) if (!mosaic_check()) return 1;
    printf("mosaic: %d pictures right\n", frames);
    return 0;
}
#endif
