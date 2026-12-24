/* Save states. The CPU of the recompiled game is the C call stack, which cannot be stored; so a state is taken and loaded
   only at one place of the game's main loop (the profile's [resume] address), where the whole CPU is in `Cpu` and the rest is
   memory and the little state of the other modules. The generated code calls rt_state_point there when a request is pending.
   In memory: the game's id (header bytes) and the blobs in a fixed order; in a file, in sections (see below). The game's own save (EEPROM) is not
   part of a state: loading one does not undo a save made in the game. */
#include "gba_sys.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile int rt_state_req;       /* 0 nothing, 1 save, 2 load */
char rt_state_path[512];
const char *rt_state_msg;        /* result of the last request, for whoever shows messages */

void st_blob(StateIO *s, void *p, size_t n) {
    if (s->err) return;
    if (s->buf) {
        if (s->pos + n > s->cap) { s->err = 1; return; }
        if (s->save) memcpy(s->buf + s->pos, p, n); else memcpy(p, s->buf + s->pos, n);
        s->pos += n;
    }
    else if (s->save) { if (fwrite(p, 1, n, s->f) != n) s->err = 1; }
    else if (fread(p, 1, n, s->f) != n) s->err = 1;
}

void sys_state(StateIO *s);
void ppu_state(StateIO *s);
void apu_state(StateIO *s);
void save_state_io(StateIO *s);

static const char magic[7] = {'G', 'B', 'A', 'R', 'S', 0, 0}; /* byte 5: the format */
#define FORMAT 2

static void sec_mem(StateIO *s) {
    st_blob(s, rt_ewram, sizeof rt_ewram);
    st_blob(s, rt_iwram, sizeof rt_iwram);
    st_blob(s, rt_pal, sizeof rt_pal);
    st_blob(s, rt_vram, sizeof rt_vram);
    st_blob(s, rt_oam, sizeof rt_oam);
    st_blob(s, rt_io, sizeof rt_io);
}
static Cpu *state_cpu;
static void sec_cpu(StateIO *s) { st_blob(s, state_cpu, sizeof *state_cpu); }

/* The sections of a state, in the order of format 1 (which had no tags). `must`: without it the state makes no sense; the others keep
   what the machine has when their size is not the one of this version (a little noise in the sound, not a lost game). */
static const struct { char tag[5]; void (*io)(StateIO *); int must; } sections[] = {
    {"CPU ", sec_cpu, 1}, {"MEM ", sec_mem, 1}, {"SYS ", sys_state, 1}, {"PPU ", ppu_state, 0}, {"APU ", apu_state, 0}, {"SAVE", save_state_io, 0},
};
#define N_SECTIONS ((int)(sizeof sections / sizeof sections[0]))
static size_t sec_end[sizeof sections / sizeof sections[0]]; /* where each one ended in the last buffer written by all() */

static void all(StateIO *s, Cpu *c) {
    char id[0x20];
    if (s->save) { memcpy(id, rt_rom + 0xA0, 0x20); }
    st_blob(s, id, sizeof id);
    if (!s->save && memcmp(id, rt_rom + 0xA0, 0x20)) { s->err = 2; return; }
    state_cpu = c;
    for (int i = 0; i < N_SECTIONS; i++) { sections[i].io(s); if (s->buf && s->save) sec_end[i] = s->pos; }
}

/* ---- the rewind: a history of states in memory ----
   Each push serializes the machine (the same blobs as a file) and stores the difference with the previous one (XOR, with the
   runs of zeros squeezed out): between two moments a few frames apart almost nothing changes, so a step costs a few KB.
   `cur` is the newest state in full; going back XORs the last difference into it and loads the result. */
#define STATE_MAX (640 * 1024)
#define HIST_MAX 1200                 /* steps kept */
#define HIST_BYTES (96u << 20)        /* and no more than this much memory */
int rt_rewind_verify;
static uint8_t cur[STATE_MAX], tmp[STATE_MAX];
static size_t cur_len;
static struct { uint8_t *d; size_t n; uint32_t hash; } hist[HIST_MAX]; /* hash: of the state this step goes back to (rt_rewind_verify only) */
static uint32_t fnv(const uint8_t *p, size_t n) { uint32_t h = 2166136261u; while (n--) h = (h ^ *p++) * 16777619u; return h; }
static int h_first, h_count;          /* a ring: the oldest entry and how many */
static size_t h_bytes;

static void hist_drop_oldest(void) {
    free(hist[h_first].d); h_bytes -= hist[h_first].n; hist[h_first].d = NULL;
    h_first = (h_first + 1) % HIST_MAX; h_count--;
}

void rt_rewind_clear(void) {
    while (h_count) hist_drop_oldest();
    cur_len = 0;
}

int rt_rewind_steps(void) { return h_count; }

/* XOR delta of two buffers of n bytes, as (zero run, literal run, literals) with 3-byte lengths each. Returns the size, or 0 if it does not fit in `cap`. */
static size_t delta_pack(const uint8_t *a, const uint8_t *b, size_t n, uint8_t *out, size_t cap) {
    size_t i = 0, o = 0;
    while (i < n) {
        size_t z = i, l;
        while (z < n && a[z] == b[z]) z++;
        size_t e = z;
        while (e < n && (a[e] != b[e] || (e + 8 < n && (a[e + 1] != b[e + 1] || a[e + 2] != b[e + 2] || a[e + 3] != b[e + 3])))) e++; /* a literal run stops at 4 equal bytes */
        l = e - z;
        if (o + 6 + l > cap) return 0;
        out[o++] = (uint8_t)((z - i) >> 16); out[o++] = (uint8_t)((z - i) >> 8); out[o++] = (uint8_t)(z - i);
        out[o++] = (uint8_t)(l >> 16); out[o++] = (uint8_t)(l >> 8); out[o++] = (uint8_t)l;
        for (size_t k = 0; k < l; k++) out[o++] = a[z + k] ^ b[z + k];
        i = e;
    }
    return o;
}

/* a ^= delta (the inverse of delta_pack: the other state comes out of one) */
static void delta_apply(uint8_t *a, size_t n, const uint8_t *d, size_t dn) {
    size_t i = 0, o = 0;
    while (o + 6 <= dn && i < n) {
        size_t z = (size_t)d[o] << 16 | (size_t)d[o + 1] << 8 | d[o + 2], l = (size_t)d[o + 3] << 16 | (size_t)d[o + 4] << 8 | d[o + 5];
        o += 6; i += z;
        for (size_t k = 0; k < l && i < n && o < dn; k++) a[i++] ^= d[o++];
    }
}

/* the machine into / out of a memory buffer; returns the length or 0 */
static size_t mem_save(Cpu *c, uint8_t *buf) {
    StateIO s = {0};
    s.save = 1; s.buf = buf; s.cap = STATE_MAX;
    all(&s, c);
    return s.err ? 0 : s.pos;
}

static int mem_load(Cpu *c, uint8_t *buf, size_t len) {
    StateIO s = {0};
    Cpu keep = *c;
    s.buf = buf; s.cap = len;
    all(&s, c);
    if (s.err) { *c = keep; return 0; }
    apu_n = 0;
    return 1;
}

static void rewind_push(Cpu *c) {
    size_t n = mem_save(c, tmp);
    if (!n) { rt_state_msg = "the state does not fit in the history"; return; }
    if (cur_len == n) {
        static uint8_t dbuf[STATE_MAX];
        size_t dn = delta_pack(cur, tmp, n, dbuf, sizeof dbuf);
        if (dn) {
            while (h_count == HIST_MAX || (h_count && h_bytes + dn > HIST_BYTES)) hist_drop_oldest();
            int at = (h_first + h_count) % HIST_MAX;
            hist[at].d = malloc(dn);
            if (hist[at].d) { memcpy(hist[at].d, dbuf, dn); hist[at].n = dn; hist[at].hash = rt_rewind_verify ? fnv(cur, n) : 0; h_bytes += dn; h_count++; }
        }
    } else rt_rewind_clear();
    memcpy(cur, tmp, n); cur_len = n;
}

static void rewind_pop(Cpu *c) {
    if (!h_count || !cur_len) { rt_state_msg = "no more history"; return; }
    int at = (h_first + h_count - 1) % HIST_MAX;
    delta_apply(cur, cur_len, hist[at].d, hist[at].n);
    int chain_ok = !rt_rewind_verify || fnv(cur, cur_len) == hist[at].hash; /* the XOR chain gives back the state that was pushed */
    free(hist[at].d); h_bytes -= hist[at].n; hist[at].d = NULL; h_count--;
    if (!mem_load(c, cur, cur_len)) { rt_state_msg = "the history is damaged"; rt_rewind_clear(); return; }
    if (rt_rewind_verify) { /* loading and saving again must give back the same bytes */
        size_t n = mem_save(c, tmp);
        rt_state_msg = !chain_ok ? "REWIND CHAIN MISMATCH" : n == cur_len && !memcmp(tmp, cur, n) ? "rewind verified" : "REWIND RELOAD MISMATCH";
    }
}

/* ---- files ----
   Format 2: "GBARS" 2 0 0, the game's id (0x20 bytes of the header), then sections (tag of 4 letters, length, data) and "END " 0.
   Format 1: "GBARS" 1 0 0, the id and the same data without tags. */
static void put32(FILE *f, u32 v) { uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)}; fwrite(b, 1, 4, f); }

static int file_save(FILE *f, Cpu *c) {
    uint8_t *m = malloc(STATE_MAX);
    size_t n = m ? mem_save(c, m) : 0, at = 0x20;
    if (n) {
        fwrite(magic, 1, 5, f); fputc(FORMAT, f); fputc(0, f); fputc(0, f);
        fwrite(m, 1, 0x20, f);
        for (int i = 0; i < N_SECTIONS; i++) {
            fwrite(sections[i].tag, 1, 4, f); put32(f, (u32)(sec_end[i] - at));
            fwrite(m + at, 1, sec_end[i] - at, f);
            at = sec_end[i];
        }
        fwrite("END ", 1, 4, f); put32(f, 0);
    }
    free(m);
    return n && !ferror(f);
}

/* The whole file is read and checked against the current machine (which says the size of every section) before touching anything.
   0 = loaded, 1 = damaged, 2 = from another game, 3 = from a version that kept other things, 4 = not a state */
static int file_load(FILE *f, Cpu *c) {
    uint8_t *file = malloc(STATE_MAX), *m = malloc(STATE_MAX);
    size_t fn = 0, n = 0, pos = 0x28;
    int r = 1, ended = 0;
    u32 got = 0;
    if (file && m) { fn = fread(file, 1, STATE_MAX, f); n = mem_save(c, m); }
    if (!n) goto out;
    if (fn < 8 || memcmp(file, magic, 5)) { r = 4; goto out; }
    if (fn < pos) goto out;
    if (memcmp(file + 8, rt_rom + 0xA0, 0x20)) { r = 2; goto out; }
    if (file[5] == 1) {
        if (fn != n + 8) goto out;
        memcpy(m, file + 8, n);
    } else if (file[5] == FORMAT) {
        while (!ended && pos + 8 <= fn) {
            u32 len = file[pos + 4] | file[pos + 5] << 8 | file[pos + 6] << 16 | (u32)file[pos + 7] << 24;
            if (len > fn - pos - 8) goto out;
            if (!memcmp(file + pos, "END ", 4)) ended = 1;
            for (int i = 0; i < N_SECTIONS; i++) {
                size_t from = i ? sec_end[i - 1] : 0x20;
                if (memcmp(file + pos, sections[i].tag, 4) || len != sec_end[i] - from) continue;
                memcpy(m + from, file + pos + 8, len);
                got |= 1u << i;
            }
            pos += 8 + len;
        }
        if (!ended) goto out;
        for (int i = 0; i < N_SECTIONS; i++) if (sections[i].must && !(got & (1u << i))) { r = 3; goto out; }
    } else { r = 3; goto out; }
    r = mem_load(c, m, n) ? 0 : 1;
out:
    free(file); free(m);
    return r;
}

void rt_state_point(Cpu *c) {
    int req = rt_state_req;
    rt_state_req = 0;
    if (req == 3) { rewind_push(c); return; }
    if (req == 4) { rewind_pop(c); return; }
    FILE *f = fopen(rt_state_path, req == 1 ? "wb" : "rb");
    if (!f) { rt_state_msg = req == 1 ? "cannot write the state" : "no state there"; return; }
    if (req == 1) {
        int ok = file_save(f, c);
        if (fclose(f) != 0) ok = 0;
        rt_state_msg = ok ? "state saved" : "write error";
        return;
    }
    int r = file_load(f, c);
    fclose(f);
    rt_state_msg = r == 0 ? "state loaded" : r == 1 ? "the state file is damaged" : r == 2 ? "the state is from another game"
                 : r == 3 ? "the state is from an incompatible version" : "not a state of this program";
    if (!r) { apu_n = 0; rt_rewind_clear(); }
}
