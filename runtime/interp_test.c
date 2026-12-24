/* The interpreter without a ROM: small ARM and Thumb functions in EWRAM, with the results worked out by hand. The thorough check, against
   the translated code of a whole game, is tools/interp_diff.c. Build like bios_test.c, with interp_test.c instead. */
#include "gba_sys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sys_report(void) {}
int rt_known(u32 t) { return t == 0x08000101u; } /* one "translated" function: r0 += 1000 */
void rt_dispatch(Cpu *c, u32 t) { if (rt_known(t)) c->r[0] += 1000; else rt_missing(c, t); }
static int total, fails;
#define CHECK(c) do { total++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
static Cpu c;
static void start(u32 r0, u32 r1) { memset(&c, 0, sizeof c); c.r[0] = r0; c.r[1] = r1; c.r[13] = 0x03007F00; c.r[14] = 0x08000201; c.cpsr_c = 0x1F; }
static void thumb(u32 at, const uint16_t *h, int n) { for (int i = 0; i < n; i++) wr16(at + i * 2, h[i]); }
static void arm(u32 at, const u32 *w, int n) { for (int i = 0; i < n; i++) wr32(at + i * 4, w[i]); }
#define T(at, ...) do { const uint16_t p_[] = {__VA_ARGS__}; thumb(at, p_, sizeof p_ / 2); } while (0)
#define A(at, ...) do { const u32 p_[] = {__VA_ARGS__}; arm(at, p_, sizeof p_ / 4); } while (0)

int main(void) {
    rt_rom_len = 0x400; rt_rom = calloc(1, rt_rom_len);
    if (!rt_rom) return 2;
    /* mov r1,#0; add r1,r1,r0; sub r0,#1; bne -; mov r0,r1; bx lr : the sum 1..n */
    T(0x02000000, 0x2100, 0x1809, 0x3801, 0xD1FC, 0x1C08, 0x4770);
    start(100, 0); rt_interpret(&c, 0x02000001);
    CHECK(c.r[0] == 5050 && c.r[13] == 0x03007F00);
    /* push {r4,lr}; mov r4,#7; bl 02000000 (interpreted too); add r0,r0,r4; pop {r4}; pop {r1}; bx r1 */
    T(0x02000100, 0xB510, 0x2407, 0xF7FF, 0xFF7C, 0x1900, 0xBC10, 0xBC02, 0x4708);
    start(10, 0); c.r[4] = 0x44; rt_interpret(&c, 0x02000101);
    CHECK(c.r[0] == 62 && c.r[4] == 0x44 && c.r[13] == 0x03007F00 && c.r[1] == 0x08000201);
    /* bx r1 to a translated function: a tail call */
    T(0x02000200, 0x4708);
    start(5, 0x08000101); rt_interpret(&c, 0x02000201);
    CHECK(c.r[0] == 1005);
    /* add r0,r0,r1; adc r2,r3; bx lr : a 64-bit addition, and the flags of the ADC */
    T(0x02000300, 0x1840, 0x415A, 0x4770);
    start(0xFFFFFFFF, 1); c.r[2] = 0x7FFFFFFF; rt_interpret(&c, 0x02000301);
    CHECK(c.r[0] == 0 && c.r[2] == 0x80000000 && c.n == 1 && c.z == 0 && c.c == 0 && c.v == 1);
    /* stmia r1!,{r0,r2}; sub r1,#8; ldmia r1!,{r3,r4}; ldrsb r0,[r1,r5]; bx lr */
    T(0x02000400, 0xC105, 0x3908, 0xC918, 0x5748, 0x4770);
    start(0x11223380, 0x02001000); c.r[2] = 0x55667788; c.r[5] = (u32)-8; rt_interpret(&c, 0x02000401);
    CHECK(c.r[3] == 0x11223380 && c.r[4] == 0x55667788 && c.r[1] == 0x02001008 && c.r[0] == 0xFFFFFF80);
    /* ARM: cmp r0,r1; movlt r0,r1; bx lr : the signed maximum */
    A(0x02000500, 0xE1500001, 0xB1A00001, 0xE12FFF1E);
    start((u32)-5, 3); rt_interpret(&c, 0x02000500); CHECK(c.r[0] == 3);
    start(9, 3); rt_interpret(&c, 0x02000500); CHECK(c.r[0] == 9);
    /* umull r2,r3,r0,r1; movs r0,r0,lsr #1; mov pc,lr */
    A(0x02000600, 0xE0832190, 0xE1B000A0, 0xE1A0F00E);
    start(0xFFFFFFFF, 0xFFFFFFFF); rt_interpret(&c, 0x02000600);
    CHECK(c.r[2] == 1 && c.r[3] == 0xFFFFFFFE && c.r[0] == 0x7FFFFFFF && c.c == 1 && c.n == 0);
    /* stmfd sp!,{r4,lr}; ldr r4,[pc,#16]; mov lr,pc; bx r4 (Thumb, interpreted); add r0,r0,#1; ldmfd sp!,{r4,lr}; bx lr; the address */
    A(0x02000700, 0xE92D4010, 0xE59F4010, 0xE1A0E00F, 0xE12FFF14, 0xE2800001, 0xE8BD4010, 0xE12FFF1E, 0x02000001);
    start(4, 0); c.r[4] = 0x99; rt_interpret(&c, 0x02000700);
    CHECK(c.r[0] == 11 && c.r[4] == 0x99 && c.r[13] == 0x03007F00 && c.r[14] == 0x08000201);
    printf("%d checks, %d failed\n", total, fails);
    free(rt_rom);
    return fails ? 1 : 0;
}
