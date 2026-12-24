/* What happens around the CPU: frames and lines, interrupts, DMA and timers.
   The generated code runs as one thread; waiting for an interrupt (Halt, VBlankIntrWait) advances time inside the call. */
#include "gba_sys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

u32 sys_frames, sys_max_frames, sys_keys;
static int in_irq;
static Cpu *cpu_ptr;
static u32 dma_src[4], dma_dst[4], dma_cnt[4];
static u32 timer_cnt[4], timer_acc[4];

void ppu_line(int line);
void ppu_frame_done(void);
void (*sys_frame_hook)(u32 frame); /* called when a frame ends (the headless runner presses keys and takes screenshots here) */

void sys_init(Cpu *c) {
    cpu_ptr = c;
    in_irq = 0;
    memset(c, 0, sizeof *c);
    c->cpsr_c = 0x1F; /* System mode, as the BIOS leaves it when it jumps to the ROM */
    c->r[13] = 0x03007F00;
    c->bank_sp[0x12] = 0x03007FA0; /* IRQ */
    c->bank_sp[0x13] = 0x03007FE0; /* SVC */
    io_set16(IO_DISPCNT, 0x0080);  /* forced blank */
    io_set16(IO_KEYINPUT, 0x3FF);
    rt_bios_bus = 0xE129F000u;
}

void sys_raise(u32 mask) { io_set16(IO_IF, io_get16(IO_IF) | mask); }

static u32 irq_count; /* interrupt handlers run so far: Halt wakes up when one has run, even if the handler already cleared IF */
void sys_run_irq(Cpu *c) {
    if (in_irq || !(io_get16(IO_IME) & 1) || !(io_get16(IO_IE) & io_get16(IO_IF))) return;
    u32 handler = rd32(0x03007FFC);
    if (!handler) return;
    in_irq = 1;
    irq_count++;
    Cpu saved = *c;
    c->spsr[0x12] = rt_mrs(c);
    rt_msr(c, 1, 0x92); /* IRQ mode: banks sp and lr */
    c->r[0] = 0x04000000;
    c->r[14] = 0;
    rt_bios_bus = 0xE25EF004u;
    rt_dispatch(c, handler);
    *c = saved;
    rt_bios_bus = 0xE55EC002u;
    in_irq = 0;
}

/* ---- DMA ---- */
static void dma_run(int ch) {
    u32 base = IO_DMA0 + ch * 12;
    u32 ctl = io_get16(base + 10);
    u32 n = dma_cnt[ch];
    int w32 = (ctl >> 10) & 1;
    int dstc = (ctl >> 5) & 3, srcc = (ctl >> 7) & 3;
    u32 step = w32 ? 4 : 2;
    u32 src = dma_src[ch], dst = dma_dst[ch];
    if (!w32 && (dst >> 24) == 0x0D) {
        /* to the EEPROM: one bit per halfword */
        uint8_t bits[256];
        u32 m = n > 256 ? 256 : n;
        for (u32 i = 0; i < m; i++) { bits[i] = rd16(src) & 1; src += srcc == 1 ? -step : (srcc == 2 ? 0 : step); }
        eeprom_write_bits(bits, m);
        n = 0;
    } else if (!w32 && (src >> 24) == 0x0D) {
        for (u32 i = 0; i < n; i++) {
            wr16(dst, eeprom_read_bit());
            dst += dstc == 1 ? -step : (dstc == 2 ? 0 : step);
        }
        n = 0;
    }
    for (u32 i = 0; i < n; i++) {
        /* the DMA cannot read below 0x02000000: it writes again the last thing that it read */
        static u32 last;
        if (src >= 0x02000000u) last = w32 ? rd32(src) : rd16(src) * 0x10001u;
        if (w32) wr32(dst, last); else wr16(dst, last & 0xFFFF);
        dst += dstc == 1 ? -step : (dstc == 2 ? 0 : step);
        src += srcc == 1 ? -step : (srcc == 2 ? 0 : step);
    }
    dma_src[ch] = src;
    dma_dst[ch] = dstc == 3 ? dma_dst[ch] : dst;
    if (ctl & 0x4000) sys_raise(1u << (8 + ch));
    if ((ctl & 0x200) && ((ctl >> 12) & 3) != 0) {
        /* repeat: reload the count (and the destination when it was "increment + reload") */
        u32 cl = io_get16(base + 8);
        dma_cnt[ch] = cl ? cl : (ch == 3 ? 0x10000 : 0x4000);
        if (dstc == 3) dma_dst[ch] = io_get16(base + 4) | (io_get16(base + 6) << 16);
    } else {
        io_set16(base + 10, ctl & ~0x8000u);
    }
}

void sys_dma_enable(int ch) {
    u32 base = IO_DMA0 + ch * 12;
    u32 ctl = io_get16(base + 10);
    u32 cl = io_get16(base + 8);
    dma_src[ch] = (io_get16(base) | (io_get16(base + 2) << 16)) & (ch == 0 ? 0x07FFFFFF : 0x0FFFFFFF);
    dma_dst[ch] = (io_get16(base + 4) | (io_get16(base + 6) << 16)) & (ch == 3 ? 0x0FFFFFFF : 0x07FFFFFF);
    dma_cnt[ch] = cl ? cl : (ch == 3 ? 0x10000 : 0x4000);
    if (((ctl >> 12) & 3) == 0) dma_run(ch);
}

/* the sound FIFO x (0 = A, 1 = B) is half empty: its DMA (1 or 2, "special" timing) brings 4 words */
void sys_dma_fifo(int x) {
    int ch = 1 + x;
    u32 ctl = io_get16(IO_DMA0 + ch * 12 + 10);
    if (!(ctl & 0x8000) || ((ctl >> 12) & 3) != 3) return;
    for (int i = 0; i < 4; i++) { wr32(dma_dst[ch], rd32(dma_src[ch])); dma_src[ch] += 4; }
    if (ctl & 0x4000) sys_raise(1u << (8 + ch));
}

/* run the channels that wait for this timing (1 = VBlank, 2 = HBlank) */
static void dma_timing(int t) {
    for (int ch = 0; ch < 4; ch++) {
        u32 ctl = io_get16(IO_DMA0 + ch * 12 + 10);
        if ((ctl & 0x8000) && (int)((ctl >> 12) & 3) == t) dma_run(ch);
    }
}

/* ---- timers ---- */
void sys_timer_control(int t, u32 old, u32 nw) {
    if (!(old & 0x80) && (nw & 0x80)) { timer_cnt[t] = io_get16(IO_TM0 + t * 4); timer_acc[t] = 0; }
}
u32 sys_timer_read(int t) { return timer_cnt[t]; }

static void timers_advance(u32 cycles) {
    static const u32 pre[4] = {1, 64, 256, 1024};
    u32 carry = 0; /* overflows of the previous timer, for the cascade */
    for (int t = 0; t < 4; t++) {
        u32 ctl = io_get16(IO_TM0 + t * 4 + 2);
        u32 over = 0;
        if (!(ctl & 0x80)) { carry = 0; continue; }
        u32 ticks;
        if ((ctl & 4) && t > 0) ticks = carry;
        else { timer_acc[t] += cycles; ticks = timer_acc[t] / pre[ctl & 3]; timer_acc[t] %= pre[ctl & 3]; }
        u32 reload = io_get16(IO_TM0 + t * 4);
        u32 v = timer_cnt[t] + ticks;
        if (v > 0xFFFF) {
            u32 period = 0x10000 - reload;
            over = 1 + (v - 0x10000) / (period ? period : 1);
            v = reload + (v - 0x10000) % (period ? period : 1);
        }
        timer_cnt[t] = v;
        if (over && (ctl & 0x40)) sys_raise(1u << (3 + t));
        if (over && t < 2) apu_timer_overflow(t, over, cycles);
        carry = over;
    }
    apu_advance(cycles);
}

/* ---- time: one scanline at a time ---- */
static int cur_line;
static u32 poll_cycles;
extern void sys_report(void);

static int irq_frozen; /* the handler of a VCOUNT interrupt runs before its line is drawn: time does not pass while it does */
static void sys_step_line(Cpu *c, int deliver) {
    int line = cur_line;
    u32 ds = io_get16(IO_DISPSTAT);
    io_set16(IO_VCOUNT, line);
    ds &= ~7u;
    if (line >= 160 && line != 227) ds |= 1;
    int vmatch = line == (int)(ds >> 8);
    if (vmatch) { ds |= 4; if (ds & 0x20) sys_raise(4); }
    io_set16(IO_DISPSTAT, ds);
    /* the VCOUNT interrupt is taken at the start of the line, before it is drawn: what its handler writes (a palette, a scroll) shows
       from this very line, as on the console, where the handler runs well inside the visible part of the line */
    if (vmatch && (ds & 0x20) && deliver) { irq_frozen = 1; sys_run_irq(c); irq_frozen = 0; }
    if (line < 160) ppu_line(line);
    if (line == 160) {
        if (ds & 8) sys_raise(1);
        dma_timing(1);
    }
    if (line < 160) {
        io_set16(IO_DISPSTAT, io_get16(IO_DISPSTAT) | 2); /* HBlank */
        if (ds & 0x10) sys_raise(2);
        dma_timing(2);
    }
    timers_advance(1232);
    if (deliver) sys_run_irq(c);
    io_set16(IO_DISPSTAT, io_get16(IO_DISPSTAT) & ~2u);
    if (++cur_line == 228) {
        cur_line = 0;
        ppu_frame_done();
        sys_frames++;
        save_flush();
#ifdef RT_GAME_OPTS
        game_frame();
#endif
        if (sys_frame_hook) sys_frame_hook(sys_frames);
        if (sys_max_frames && sys_frames >= sys_max_frames) {
            fprintf(stderr, "stopped after %u frames\n", sys_frames);
            sys_report();
            exit(0);
        }
    }
}

/* one whole frame from wherever we are */
void sys_frame(Cpu *c) {
    int start = sys_frames;
    while ((int)sys_frames == start) sys_step_line(c, 1);
}

/* Halt: the CPU sleeps until an interrupt that is enabled is raised */
void sys_halt(Cpu *c) {
    u32 before = irq_count;
    for (int i = 0; i < 228 * 2; i++) {
        sys_step_line(c, 1);
        if (irq_count != before || (io_get16(IO_IE) & io_get16(IO_IF))) return;
    }
}

/* a read of a register that changes with time (VCOUNT, DISPSTAT, timers, IF) is a poll: each costs some cycles, and time moves on */
void sys_poll(void) {
    if (irq_frozen) return;
    poll_cycles += 30;
    if (poll_cycles >= 1232) {
        poll_cycles -= 1232;
        if (cpu_ptr) sys_step_line(cpu_ptr, 0); /* the registers of the running code are not stored here: no interrupt now, it waits for a yield */
    }
}

/* a backward branch of the generated code ran out of its budget: some time passes and an interrupt can be taken (the registers are stored) */
int rt_budget = 300;
void rt_yield(Cpu *c) {
    rt_budget = 300;
    if (irq_frozen) return;
    sys_step_line(c, 1);
}

void sys_state(StateIO *s) {
    ST(s, dma_src); ST(s, dma_dst); ST(s, dma_cnt); ST(s, timer_cnt); ST(s, timer_acc);
    ST(s, cur_line); ST(s, poll_cycles); ST(s, rt_budget);
    if (!s->save) in_irq = 0;
}

int rt_opt_val[RT_MAX_OPTS];
#ifdef RT_GAME_OPTS
int rt_opt_count(void) { return game_opt_count < RT_MAX_OPTS ? game_opt_count : RT_MAX_OPTS; }
const GameOpt *rt_opt_get(int i) { return i >= 0 && i < rt_opt_count() ? &game_opts[i] : NULL; }
#else
int rt_opt_count(void) { return 0; }
const GameOpt *rt_opt_get(int i) { (void)i; return NULL; }
#endif
void rt_opt_set(int i, int v) {
    const GameOpt *o = rt_opt_get(i);
    if (!o) return;
    rt_opt_val[i] = v < o->min ? o->min : v > o->max ? o->max : v;
}
int rt_opt_set_id(const char *id, int v) {
    for (int i = 0; i < rt_opt_count(); i++) if (!strcmp(rt_opt_get(i)->id, id)) { rt_opt_set(i, v); return 1; }
    return 0;
}
int rt_opt(const char *id) {
    for (int i = 0; i < rt_opt_count(); i++) if (!strcmp(rt_opt_get(i)->id, id)) return rt_opt_val[i];
    return 0;
}
void rt_opts_init(void) { for (int i = 0; i < rt_opt_count(); i++) rt_opt_val[i] = rt_opt_get(i)->def; }
void rt_opts_args(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--game-opt")) continue;
        char id[64]; int v = 1;
        const char *eq = strchr(argv[i + 1], '=');
        size_t n = eq ? (size_t)(eq - argv[i + 1]) : strlen(argv[i + 1]);
        if (n >= sizeof id) continue;
        memcpy(id, argv[i + 1], n); id[n] = 0;
        if (eq) v = atoi(eq + 1);
        if (!rt_opt_set_id(id, v)) fprintf(stderr, "--game-opt: no option called %s\n", id);
    }
}

void rt_game_init(const char *dir, const char *lang) {
#ifdef RT_GAME
    game_init(rt_rom, rt_rom_len, dir, lang);
#else
    (void)dir; (void)lang;
#endif
}

void rt_game_start(int argc, char **argv) {
    const char *dir = ".", *lang = "";
    for (int i = 2; i + 1 < argc; i++) {
        if (!strcmp(argv[i], "--game-dir")) dir = argv[i + 1];
        else if (!strcmp(argv[i], "--language")) lang = argv[i + 1];
    }
    rt_opts_init();
    rt_opts_args(argc, argv);
    rt_game_init(dir, lang);
}
