/* Internal interface of the runtime: the memory of the console, the I/O registers and what happens around the CPU (frames, interrupts, DMA, timers). */
#ifndef GBA_SYS_H
#define GBA_SYS_H
#include "gba_rt.h"
#include <stdio.h>

#define IO_DISPCNT 0x000
#define IO_DISPSTAT 0x004
#define IO_VCOUNT 0x006
#define IO_SOUNDBIAS 0x088
#define IO_DMA0 0x0B0 /* 12 bytes per channel: SAD, DAD, CNT_L, CNT_H */
#define IO_TM0 0x100  /* 4 bytes per timer: counter / reload, control */
#define IO_KEYINPUT 0x130
#define IO_KEYCNT 0x132
#define IO_IE 0x200
#define IO_IF 0x202
#define IO_WAITCNT 0x204
#define IO_IME 0x208

extern uint8_t rt_ewram[0x40000], rt_iwram[0x8000], rt_pal[0x400], rt_vram[0x18000], rt_oam[0x400], rt_io[0x400];
extern uint8_t *rt_rom;
extern u32 rt_rom_len;

u32 io_get16(u32 off);
void io_set16(u32 off, u32 v); /* storage only, no side effects */

extern u32 rt_bios_bus; /* what a read of the BIOS gives (bus.c) */

/* system.c */
void sys_init(Cpu *c);
void sys_frame(Cpu *c);            /* one frame: 228 lines, VBlank, interrupts, DMA, timers */
void sys_raise(u32 irq_mask);      /* IF |= mask */
void sys_dma_enable(int ch);       /* DMAxCNT_H written with the enable bit */
void sys_timer_control(int t, u32 old, u32 nw);
u32 sys_timer_read(int t);
void sys_poll(void);
void sys_halt(Cpu *c);             /* wait for an interrupt: advance a frame */
void sys_run_irq(Cpu *c);
extern u32 sys_frames;
extern u32 sys_max_frames;

/* Game-specific C (games/<id>/*.c, compiled in with -DRT_GAME) may patch the ROM in memory before the first instruction runs:
 * game_init(rom, len, folder of the game's files, language such as "es" or "" for the original). The ROM on disk is never touched.
 * rt_game_start reads --game-dir DIR and --language L from the command line and calls it. */
void rt_game_start(int argc, char **argv);
/* Game options: the game's own C (games/<id>/options.c, built with -DRT_GAME_OPTS) lists them in game_opts[] and may poke the
 * machine each frame in game_frame(); the player's menu shows them in "Extras", they live in config.ini (opt_<id>=) and on the
 * command line (--game-opt id=value). The game's code asks for one with rt_opt("id"). Toggles have min 0 and max 1. */
typedef struct { const char *id, *name, *name_es, *desc, *desc_es; int def, min, max; const char *values, *values_es; } GameOpt;
/* values / values_es (optional): the names of min..max, separated by commas ("Off,Hold B,Always"); without them a toggle says On/Off and a range its number. */
#define RT_MAX_OPTS 32
extern int rt_opt_val[RT_MAX_OPTS];
int rt_opt(const char *id);              /* the value of an option (0 when there is no such option) */
int rt_opt_count(void);
const GameOpt *rt_opt_get(int i);        /* NULL past the last */
void rt_opt_set(int i, int value);       /* clamped to the option's range */
int rt_opt_set_id(const char *id, int value); /* 1 if the option exists */
void rt_opts_init(void);                 /* every option to its default */
void rt_opts_args(int argc, char **argv); /* --game-opt id=value */
#ifdef RT_GAME_OPTS
extern const GameOpt game_opts[];
extern const int game_opt_count;
void game_frame(void);                   /* once per frame, between frames: may read and write memory */
#endif
void rt_game_init(const char *game_dir, const char *language); /* the same with the values given (the player's menu calls it again after restoring the ROM image) */
#ifdef RT_GAME
void game_init(uint8_t *rom, u32 len, const char *game_dir, const char *language);
#endif
extern void (*sys_frame_hook)(u32 frame);
int ppu_write_ppm(const char *path);
void ppu_affine_write(u32 off);
extern uint32_t ppu_frame[160][240];
extern u32 sys_keys; /* pressed keys, active high (bit 0 = A) */

/* state.c: save states, taken and loaded where the generated code calls rt_state_point (the profile's [resume] address) */
typedef struct { FILE *f; int save, err; uint8_t *buf; size_t pos, cap; } StateIO; /* buf != NULL: memory instead of a file (the rewind) */
void st_blob(StateIO *s, void *p, size_t n);
#define ST(s, x) st_blob((s), &(x), sizeof(x))
extern volatile int rt_state_req;  /* set to 1 (save) or 2 (load) with rt_state_path; done at the next pass of the main loop.
                                      3 keeps the state in the rewind history, 4 goes back one step in it (see rt_rewind_*) */
extern int rt_rewind_verify;       /* 1: after each step back, check that the machine serializes to the very bytes that were restored */
void rt_rewind_clear(void);        /* forget the history (after loading a state, a soft reset, a change of language) */
int rt_rewind_steps(void);         /* how many steps back are available */
extern char rt_state_path[512];
extern const char *rt_state_msg;
void rt_state_point(Cpu *c);

/* apu.c */
extern int16_t apu_out[];
extern u32 apu_n;                  /* stereo frames (32768 Hz) in apu_out; the consumer sets it back to 0 */
void apu_fifo_write(u32 off, u32 v, int bytes);
void apu_write16(u32 off, u32 v);
void apu_timer_overflow(int t, u32 n, u32 cycles);
void apu_advance(u32 cycles);
void sys_dma_fifo(int x);

/* bus.c: jumps to code that was not translated. By default it is interpreted and the address goes (once) to stderr and to the file
   rt_roots_path, in the format of the profile's roots file; with rt_strict the program stops there (tools/complete.sh needs that) */
extern int rt_strict;
extern char rt_roots_path[512];

/* save.c */
void save_init(const char *path);
void save_flush(void);             /* writes the save file if the game changed it (every frame, before a pause and at exit) */
void eeprom_write_bits(const uint8_t *bits, u32 n);
u32 eeprom_read_bit(void);

/* bios.c */
#include <setjmp.h>
extern jmp_buf rt_reset_jb;
extern int rt_reset_armed;
void bios_swi(Cpu *c, u32 n);
#endif
