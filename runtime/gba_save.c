/* Save memory: the serial EEPROM (512 B or 8 KB) that games reach through DMA3 at 0x0D000000, one bit per halfword.
     write: "1 0", the address (6 or 14 bits, MSB first), 64 data bits, a stop bit  -> 73 or 81 halfwords
     read:  "1 1", the address, a stop bit -> 9 or 17 halfwords; then 68 halfwords come back: 4 dummy bits and the 64 data bits.
   The size follows from the length of the first request. The file (`<rom>.sav`) is replaced as a whole at the end of a frame
   with writes. */
#include "gba_sys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t eeprom[8192];
static u32 eeprom_size; /* 0 until the first request, then 512 or 8192 */
static char save_path[512];
static u32 read_block, read_pos = 68; /* the block selected by the last read request, and how many bits were read (68 = nothing pending: reads give 1, "ready") */
static int dirty, dirty_error;

/* `from` takes the place of `to` in one step: whoever reads `to` finds the old contents or the new ones, never half a file */
#ifdef _WIN32
__declspec(dllimport) int __stdcall MoveFileExA(const char *from, const char *to, unsigned long flags);
static int replace_file(const char *from, const char *to) { return MoveFileExA(from, to, 1 | 8); } /* REPLACE_EXISTING | WRITE_THROUGH */
#else
static int replace_file(const char *from, const char *to) { return rename(from, to) == 0; }
#endif

static int write_file(const char *path) {
    char tmp[sizeof save_path + 8];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(eeprom, 1, eeprom_size, f) == eeprom_size;
    if (fclose(f) != 0) ok = 0;
    if (ok) ok = replace_file(tmp, path);
    if (!ok) remove(tmp);
    return ok;
}

/* a save of a size that an EEPROM can have, or nothing */
static int read_file(const char *path) {
    uint8_t b[sizeof eeprom + 1];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    if (n != 512 && n < sizeof eeprom) return 0;
    eeprom_size = n == 512 ? 512 : 8192;
    memcpy(eeprom, b, eeprom_size);
    return 1;
}

/* Reads the save. The one this session starts from is kept as <path>.bak; if the save is damaged (cut short), that copy is used. */
void save_init(const char *path) {
    static int once;
    char bak[sizeof save_path + 8];
    memset(eeprom, 0xFF, sizeof eeprom);
    eeprom_size = 0; dirty = 0;
    snprintf(save_path, sizeof save_path, "%s", path);
    snprintf(bak, sizeof bak, "%s.bak", save_path);
    if (read_file(save_path)) write_file(bak);
    else {
        FILE *f = fopen(save_path, "rb");
        if (f) { /* there is a save, but it is not whole */
            fclose(f);
            fprintf(stderr, "%s is damaged: %s\n", save_path, read_file(bak) ? "using the copy of the previous session" : "and there is no copy");
        }
    }
    if (!once) { once = 1; atexit(save_flush); }
}

void save_flush(void) {
    if (!dirty || !save_path[0] || !eeprom_size) return;
    if (write_file(save_path)) { dirty = 0; dirty_error = 0; }
    else if (!dirty_error) { fprintf(stderr, "cannot write %s\n", save_path); dirty_error = 1; } /* tried again at the next frame */
}

/* `n` bits (one per halfword) written by a DMA to the EEPROM area */
void eeprom_write_bits(const uint8_t *bits, u32 n) {
    if (n < 9 || bits[0] != 1) return;
    u32 abits;
    int is_write;
    if ((n == 9 || n == 17) && bits[1] == 1) { abits = n - 3; is_write = 0; }
    else if ((n == 73 || n == 81) && bits[1] == 0) { abits = n - 67; is_write = 1; }
    else return;
    if (!eeprom_size) eeprom_size = abits == 6 ? 512 : 8192;
    u32 addr = 0;
    for (u32 i = 0; i < abits; i++) addr = (addr << 1) | bits[2 + i];
    if (addr * 8 + 8 > sizeof eeprom) return;
    if (!is_write) { read_block = addr; read_pos = 0; return; }
    for (int b = 0; b < 8; b++) {
        uint8_t v = 0;
        for (int k = 0; k < 8; k++) v = (uint8_t)((v << 1) | bits[2 + abits + b * 8 + k]);
        eeprom[addr * 8 + b] = v;
    }
    read_pos = 68; /* the write is instantaneous: the status poll that follows reads 1 */
    dirty = 1; /* save_flush writes the file at the end of the frame: a save of the game is many blocks */
}

/* the next bit that a DMA read from the EEPROM area gets */
u32 eeprom_read_bit(void) {
    u32 p = read_pos++;
    if (p < 4) return 0;
    p -= 4;
    if (p >= 64) return 1;
    return (eeprom[read_block * 8 + p / 8] >> (7 - p % 8)) & 1;
}

/* only the read position: the contents of the EEPROM belong to the game's save, not to the state */
void save_state_io(StateIO *s) { ST(s, read_block); ST(s, read_pos); }
