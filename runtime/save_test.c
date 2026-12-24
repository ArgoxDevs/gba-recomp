/* The save file: replaced as a whole, kept as .bak from one session to the next, and recovered from there when it is cut short.
   Build like bios_test.c, with save_test.c instead; run it in a temporary folder (it writes save-test.sav*). No ROM needed. */
#include "gba_sys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sys_report(void) {}
void rt_dispatch(Cpu *c, u32 t) { (void)c; (void)t; }
int rt_known(u32 t) { (void)t; return 1; }
static int total, fails;
#define CHECK(c) do { total++; if (!(c)) { fails++; printf("FAIL line %d: %s\n", __LINE__, #c); } } while (0)
#define SAV "save-test.sav"

static void block_write(u32 addr, uint8_t v) {
    uint8_t b[81] = {1, 0};
    for (int i = 0; i < 14; i++) b[2 + i] = (addr >> (13 - i)) & 1;
    for (int i = 0; i < 64; i++) b[16 + i] = (v >> (7 - i % 8)) & 1;
    eeprom_write_bits(b, 81);
}
static int block_read(u32 addr) {
    uint8_t b[17] = {1, 1};
    int v = 0;
    for (int i = 0; i < 14; i++) b[2 + i] = (addr >> (13 - i)) & 1;
    eeprom_write_bits(b, 17);
    for (int i = 0; i < 4; i++) eeprom_read_bit();
    for (int i = 0; i < 8; i++) v = v << 1 | (int)eeprom_read_bit();
    return v;
}
static long size_of(const char *p) { FILE *f = fopen(p, "rb"); if (!f) return -1; fseek(f, 0, SEEK_END); long n = ftell(f); fclose(f); return n; }
static void cut(const char *p, size_t n) { FILE *f = fopen(p, "wb"); if (!f) exit(2); for (size_t i = 0; i < n; i++) fputc(0x55, f); fclose(f); }

int main(void) {
    remove(SAV); remove(SAV ".bak"); remove(SAV ".tmp");
    save_init(SAV);
    save_flush();
    CHECK(size_of(SAV) == -1); /* nothing to write yet */
    block_write(3, 0xA7); block_write(1023, 0x5C);
    CHECK(size_of(SAV) == -1); /* the end of the frame writes it */
    save_flush();
    CHECK(size_of(SAV) == 8192 && size_of(SAV ".tmp") == -1);
    save_init(SAV); /* a second session */
    CHECK(block_read(3) == 0xA7 && block_read(1023) == 0x5C && block_read(4) == 0xFF);
    CHECK(size_of(SAV ".bak") == 8192);
    block_write(3, 0x11); save_flush();
    cut(SAV, 5000);
    save_init(SAV); /* cut short: the copy that the second session started from */
    CHECK(block_read(3) == 0xA7 && block_read(1023) == 0x5C);
    CHECK(size_of(SAV) == 5000 && size_of(SAV ".bak") == 8192); /* the copy is not lost */
    block_write(4, 0x22); save_flush();
    save_init(SAV);
    CHECK(size_of(SAV) == 8192 && block_read(4) == 0x22 && block_read(3) == 0xA7);
    remove(SAV); remove(SAV ".bak");
    printf("%d checks, %d failed\n", total, fails);
    return fails ? 1 : 0;
}
