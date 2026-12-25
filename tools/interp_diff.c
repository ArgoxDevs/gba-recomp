/* The interpreter (runtime/gba_interp.h) against the translated code: every function of the game runs twice from the same random
   machine, once translated and once interpreted (what it calls runs translated), and registers, flags, memory and the writes to
   everything else must be the same. The translated code was in turn compared with Unicorn (tools/spike_diff.py).
     gba-recomp gen <rom.gba> gen.c --pointers --profile games/<id>.toml        (also writes gen.c.list)
     gcc -O1 -w -Iruntime -o interp_diff tools/interp_diff.c runtime/gba_cpu.c gen.o      (gen.o: gen.c compiled with TinyCC or gcc)
     interp_diff <rom.gba> gen.c.list [cases per function] [seed] [RAM:ROM:LEN of every overlay]... */
#include "gba_rt.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint8_t *rt_rom; u32 rt_rom_len;
static uint8_t ew[0x40000], iw[0x8000], ew0[0x40000], iw0[0x8000], ew1[0x40000], iw1[0x8000];
static struct { u32 ram, rom, len; } ov[8]; static int n_ov;
static jmp_buf out; static u32 steps, max_steps, io_hash; static char *stack0;
enum { OK, LIMIT, UNKNOWN, CODE };

static void tick(void) { char here; if (++steps > max_steps || stack0 - &here > 4000000) longjmp(out, LIMIT); }
static u32 mix(u32 x) { x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; return x ^ x >> 16; }
u32 rd8(u32 a) {
    tick();
    if (a >> 24 == 2) return ew[a & 0x3FFFF];
    if (a >> 24 == 3) return iw[a & 0x7FFF];
    if (a >= 0x08000000u && a < 0x0E000000u && (a & 0x01FFFFFF) < rt_rom_len) return rt_rom[a & 0x01FFFFFF];
    return mix(a) & 255; /* the devices: always the same value at an address */
}
u32 rd16(u32 a) { u32 b = a & ~1u, v = rd8(b) | rd8(b + 1) << 8; return (a & 1) ? v >> 8 | v << 24 : v; }
u32 rd32(u32 a) { u32 b = a & ~3u, v = rd8(b) | rd8(b + 1) << 8 | rd8(b + 2) << 16 | rd8(b + 3) << 24, s = (a & 3) * 8; return s ? v >> s | v << (32 - s) : v; }
u32 rdsb(u32 a) { return (u32)(s32)(int8_t)rd8(a); }
u32 rdsh(u32 a) { return (a & 1) ? rdsb(a) : (u32)(s32)(int16_t)rd16(a); }
void wr8(u32 a, u32 v) {
    tick();
    if (a >> 24 == 2) ew[a & 0x3FFFF] = (uint8_t)v;
    else if (a >> 24 == 3) {
        for (int i = 0; i < n_ov; i++) if ((a & 0x7FFF) - (ov[i].ram & 0x7FFF) < ov[i].len) longjmp(out, CODE); /* over code: only the interpreter would see it */
        iw[a & 0x7FFF] = (uint8_t)v;
    } else io_hash = mix(io_hash ^ a) + (v & 255);
}
void wr16(u32 a, u32 v) { a &= ~1u; wr8(a, v); wr8(a + 1, v >> 8); }
void wr32(u32 a, u32 v) { a &= ~3u; wr16(a, v); wr16(a + 2, v >> 16); }
u32 rt_site, rt_open; int rt_budget; volatile int rt_state_req;
void rt_state_point(Cpu *c) { (void)c; }
void rt_yield(Cpu *c) { (void)c; tick(); steps += 300; rt_budget = 300; }
void rt_swi(Cpu *c, u32 n) { tick(); c->r[0] = mix(c->r[0] + n); c->r[1] ^= n; }
void rt_missing(Cpu *c, u32 t) { (void)c; (void)t; longjmp(out, UNKNOWN); }
void rt_untranslated(Cpu *c, u32 t) { (void)c; (void)t; longjmp(out, UNKNOWN); }
void rt_note_missing(u32 t) { (void)t; } /* the block of a `switch`: go on */

static u32 seed = 1;
static u32 rnd(void) { seed = seed * 1664525u + 1013904223u; return mix(seed); }
static u32 value(void) {
    switch (rnd() % 8) {
    case 0: case 1: return 0x02000000u + (rnd() & 0x3FFFC);
    case 2: case 3: return 0x03000000u + (rnd() & 0x7FFC);
    case 4: return rnd() & 255;
    case 5: return rnd() & 0xFFFF;
    case 6: return 0u - (rnd() & 255);
    default: return rnd();
    }
}
static int run(Cpu *c, u32 addr, int interp) {
    char base; stack0 = &base;
    memcpy(ew, ew0, sizeof ew); memcpy(iw, iw0, sizeof iw);
    max_steps = interp ? 8000000 : 200000; /* the interpreter also reads the instructions through the bus */
    steps = 0; io_hash = 0; rt_budget = 300;
    int r = setjmp(out);
    if (r) return r;
    if (interp) rt_interpret(c, addr); else rt_dispatch(c, addr);
    return OK;
}
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    FILE *f = fopen(argv[1], "rb"); if (!f) return 2;
    rt_rom = malloc(1 << 25); rt_rom_len = (u32)fread(rt_rom, 1, 1 << 25, f); fclose(f);
    int cases = argc > 3 ? atoi(argv[3]) : 8; if (argc > 4) seed = (u32)atoi(argv[4]);
    for (int i = 5; i < argc && n_ov < 8; i++) if (sscanf(argv[i], "%x:%x:%x", &ov[n_ov].ram, &ov[n_ov].rom, &ov[n_ov].len) == 3) n_ov++;
    f = fopen(argv[2], "r"); if (!f) return 2;
    u32 a; char k; int fns = 0, covered = 0, good = 0, bad = 0, skip[4] = {0}, arm = 0, covered_arm = 0;
    while (fscanf(f, "%x %c", &a, &k) == 2) {
        int any = 0; fns++; arm += k == 'a';
        u32 t = a | (k == 't');
        for (int n = 0; n < cases; n++) {
            for (u32 i = 0; i < sizeof ew0; i += 4) { u32 v = (i & 0xF00) ? mix(i + seed) & ((i & 16) ? 0xFFu : ~0u) : value(); memcpy(ew0 + i, &v, 4); }
            for (u32 i = 0; i < sizeof iw0; i += 4) { u32 v = value(); memcpy(iw0 + i, &v, 4); }
            for (int i = 0; i < n_ov; i++) memcpy(iw0 + (ov[i].ram & 0x7FFF), rt_rom + (ov[i].rom & 0x01FFFFFF), ov[i].len);
            Cpu s = {0}, x, y;
            for (int i = 0; i < 13; i++) s.r[i] = value();
            s.r[13] = 0x03007800; s.r[14] = 0x0BFFFFF1; s.cpsr_c = 0x1F;
            u32 fl = rnd(); s.n = fl & 1; s.z = !s.n && (fl & 2); s.c = (fl >> 2) & 1; s.v = (fl >> 3) & 1;
            x = y = s;
            int r = run(&x, t, 0); u32 h = io_hash;
            if (r) { skip[r]++; continue; }
            memcpy(ew1, ew, sizeof ew); memcpy(iw1, iw, sizeof iw);
            int q = run(&y, t, 1);
            any = 1;
            if (q || h != io_hash || memcmp(&x, &y, sizeof x) || memcmp(ew, ew1, sizeof ew) || memcmp(iw, iw1, sizeof iw)) {
                if (bad++ < 12) {
                    printf("DIFF %08X %c: end %d, io %d, ram %d %d", a, k, q, h != io_hash, !!memcmp(ew, ew1, sizeof ew), !!memcmp(iw, iw1, sizeof iw));
                    for (int i = 0; i < 15; i++) if (x.r[i] != y.r[i]) printf("  r%d %08X/%08X", i, x.r[i], y.r[i]);
                    printf("  NZCV %u%u%u%u/%u%u%u%u\n", x.n, x.z, x.c, x.v, y.n, y.z, y.c, y.v);
                }
            } else good++;
        }
        covered += any; covered_arm += any && k == 'a';
    }
    printf("functions %d (ARM %d), compared %d (ARM %d); cases equal %d, different %d; skipped: too long %d, unknown target %d, writes over code %d\n",
           fns, arm, covered, covered_arm, good, bad, skip[LIMIT], skip[UNKNOWN], skip[CODE]);
    return bad ? 1 : 0;
}
