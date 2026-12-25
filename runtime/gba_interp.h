/* The fallback of the recompiled code: an ARM7TDMI interpreter for the addresses that static discovery did not see. Included by
   gba_cpu.c. It runs ONE function of the guest as the generated code would (see src/gen.rs and src/gen_arm.rs): entered from C,
   it returns to C when the guest function returns, and it calls the translated functions whenever there is one at the target.
   The registers live in `Cpu` all the time, so there is nothing to store before a call. */
#include <stdio.h>
#include <stdlib.h>

#define R c->r
#define N c->n
#define Z c->z
#define C c->c
#define V c->v

enum { IN_NEXT, IN_JUMP, IN_RET, IN_BAD };

static int cond_ok(Cpu *c, u32 k) {
    switch (k) {
    case 0: return Z; case 1: return !Z; case 2: return C; case 3: return !C;
    case 4: return N; case 5: return !N; case 6: return V; case 7: return !V;
    case 8: return C && !Z; case 9: return !C || Z; case 10: return N == V; case 11: return N != V;
    case 12: return !Z && N == V; case 13: return Z || N != V; case 14: return 1;
    default: return 0;
    }
}

/* a call from the interpreted function: 1 = the callee discarded this frame (RT_UNWIND in gba_rt.h), so return too */
static int in_call(Cpu *c, u32 pc, u32 target, u32 sp0, int fixed) {
    u32 before = R[13];
    rt_site = pc;
    if (fixed && !rt_known(target)) rt_interpret(c, target); /* a BL: discovery finds it from the root already noted */
    else rt_dispatch(c, target);
    return R[13] != before && R[13] >= sp0;
}

/* a jump through a register or from memory. `kind`: BLOCK, a computed PC (a `switch`): the target is a piece of this same function, not a
   root worth noting; FAR, any other; CALL: LR already holds the address of the next instruction (MOV LR, PC before it) */
enum { FAR, BLOCK, CALL };
static int in_indirect(Cpu *c, u32 pc, u32 target, int kind, u32 lr0, u32 sp0, u32 *next) {
    if (kind == CALL) return in_call(c, pc, target, sp0, 0) ? IN_RET : IN_NEXT;
    if ((target & ~1u) == (lr0 & ~1u)) return IN_RET;
    rt_site = pc;
    if (rt_known(target)) { rt_dispatch(c, target); return IN_RET; }
    if (kind == FAR) rt_note_missing(target);
    *next = target;
    return IN_JUMP;
}

/* a jump to a fixed address: to a translated function it is a tail call; backwards, time can pass */
static int in_branch(Cpu *c, u32 pc, u32 target, u32 *next) {
    if (rt_known(target)) { rt_site = pc; rt_dispatch(c, target); return IN_RET; }
    if ((target & ~1u) <= pc) { rt_site = pc; if (--rt_budget < 0) rt_yield(c); }
    *next = target;
    return IN_JUMP;
}

/* ---- Thumb ---- */
static int step_thumb(Cpu *c, u32 pc, u32 lr0, u32 sp0, u32 *next) {
    OB(rd16(pc + 4) * 0x10001u);
    u32 h = rd16(pc), d = h & 7, s = (h >> 3) & 7, m = (h >> 6) & 7, d8 = (h >> 8) & 7, n5 = (h >> 6) & 31, a;
#define VAL(x) ((x) == 15 ? pc + 4 : R[x])
    switch (h >> 11) {
    case 0: R[d] = lsl_c(R[s], n5, &C); SETNZ(R[d]); break;
    case 1: R[d] = lsr_c(R[s], n5 ? n5 : 32, &C); SETNZ(R[d]); break;
    case 2: R[d] = asr_c(R[s], n5 ? n5 : 32, &C); SETNZ(R[d]); break;
    case 3: a = (h & 0x400) ? m : R[m]; if (h & 0x200) SUBS(R[d], R[s], a); else ADDS(R[d], R[s], a); break;
    case 4: R[d8] = h & 255; SETNZ(R[d8]); break;
    case 5: CMP(R[d8], h & 255); break;
    case 6: ADDS(R[d8], R[d8], h & 255); break;
    case 7: SUBS(R[d8], R[d8], h & 255); break;
    case 8:
        if (!(h & 0x400)) {
            switch ((h >> 6) & 15) {
            case 0: R[d] &= R[s]; SETNZ(R[d]); break;
            case 1: R[d] ^= R[s]; SETNZ(R[d]); break;
            case 2: R[d] = lsl_c(R[d], R[s] & 255, &C); SETNZ(R[d]); break;
            case 3: R[d] = lsr_c(R[d], R[s] & 255, &C); SETNZ(R[d]); break;
            case 4: R[d] = asr_c(R[d], R[s] & 255, &C); SETNZ(R[d]); break;
            case 5: ADCS(R[d], R[d], R[s]); break;
            case 6: SBCS(R[d], R[d], R[s]); break;
            case 7: R[d] = ror_c(R[d], R[s] & 255, &C); SETNZ(R[d]); break;
            case 8: SETNZ(R[d] & R[s]); break;
            case 9: SUBS(R[d], 0, R[s]); break;
            case 10: CMP(R[d], R[s]); break;
            case 11: CMN(R[d], R[s]); break;
            case 12: R[d] |= R[s]; SETNZ(R[d]); break;
            case 13: R[d] *= R[s]; SETNZ(R[d]); break;
            case 14: R[d] &= ~R[s]; SETNZ(R[d]); break;
            default: R[d] = ~R[s]; SETNZ(R[d]); break;
            }
        } else {
            u32 rs = (h >> 3) & 15, rd = d | ((h >> 4) & 8), v = VAL(rs);
            switch ((h >> 8) & 3) {
            case 0:
                if (rd == 15) return in_indirect(c, pc, (pc + 4 + v) | 1, BLOCK, lr0, sp0, next);
                R[rd] += v; break;
            case 1: CMP(VAL(rd), v); break;
            case 2:
                if (rd == 15) return rs == 14 ? IN_RET : in_indirect(c, pc, v | 1, BLOCK, lr0, sp0, next);
                R[rd] = v; break;
            default: {
                /* BX: through LR, or right after a POP of the same register, it is a return whatever the value (as in gen.rs) */
                u32 prev = rd16(pc - 2);
                if (rs == 14 || (rs < 8 && (prev & 0xFF00) == 0xBC00 && (prev & (1u << rs)))) return IN_RET;
                return in_indirect(c, pc, v, FAR, lr0, sp0, next);
            }
            }
        }
        break;
    case 9: R[d8] = rd32(((pc + 4) & ~3u) + (h & 255) * 4); break;
    case 10: case 11:
        a = R[s] + R[m];
        switch ((h >> 9) & 7) {
        case 0: wr32(a, R[d]); break;
        case 1: wr16(a, R[d]); break;
        case 2: wr8(a, R[d]); break;
        case 3: R[d] = rdsb(a); break;
        case 4: R[d] = rd32(a); break;
        case 5: R[d] = rd16(a); break;
        case 6: R[d] = rd8(a); break;
        default: R[d] = rdsh(a); break;
        }
        break;
    case 12: wr32(R[s] + n5 * 4, R[d]); break;
    case 13: R[d] = rd32(R[s] + n5 * 4); break;
    case 14: wr8(R[s] + n5, R[d]); break;
    case 15: R[d] = rd8(R[s] + n5); break;
    case 16: wr16(R[s] + n5 * 2, R[d]); break;
    case 17: R[d] = rd16(R[s] + n5 * 2); break;
    case 18: wr32(R[13] + (h & 255) * 4, R[d8]); break;
    case 19: R[d8] = rd32(R[13] + (h & 255) * 4); break;
    case 20: R[d8] = ((pc + 4) & ~3u) + (h & 255) * 4; break;
    case 21: R[d8] = R[13] + (h & 255) * 4; break;
    case 22: case 23:
        if ((h & 0xFF00) == 0xB000) { a = (h & 127) * 4; R[13] += (h & 128) ? 0u - a : a; }
        else if ((h & 0xFE00) == 0xB400) {
            u32 n = 0;
            for (int i = 0; i < 9; i++) n += (h >> i) & 1;
            a = R[13] -= n * 4;
            for (int i = 0; i < 8; i++) if (h & (1u << i)) { wr32(a, R[i]); a += 4; }
            if (h & 0x100) wr32(a, R[14]);
        } else if ((h & 0xFE00) == 0xBC00) {
            a = R[13];
            for (int i = 0; i < 8; i++) if (h & (1u << i)) { R[i] = rd32(a); a += 4; }
            R[13] = (h & 0x100) ? a + 4 : a;
            if (h & 0x100) return IN_RET;
        } else return IN_BAD;
        break;
    case 24: case 25:
        a = R[d8];
        if (!(h & 255)) return IN_BAD;
        if (h & 0x800) {
            for (int i = 0; i < 8; i++) if (h & (1u << i)) { R[i] = rd32(a); a += 4; }
            if (!(h & (1u << d8))) R[d8] = a;
        } else {
            u32 n = 0, k = 0;
            for (int i = 0; i < 8; i++) n += (h >> i) & 1;
            for (u32 i = 0; i < 8; i++) if (h & (1u << i)) { wr32(a + k * 4, i == d8 && k ? a + n * 4 : R[i]); k++; }
            R[d8] = a + n * 4;
        }
        break;
    case 26: case 27: {
        u32 k = (h >> 8) & 15;
        if (k == 15) { rt_swi(c, h & 255); break; }
        if (k == 14) return IN_BAD;
        if (cond_ok(c, k)) return in_branch(c, pc, (pc + 4 + (u32)((s32)(int8_t)(h & 255) * 2)) | 1, next);
        break;
    }
    case 28: return in_branch(c, pc, (pc + 4 + (u32)((s32)(h << 21) >> 20)) | 1, next);
    case 30: { /* BL: two halfwords */
        u32 lo = rd16(pc + 2);
        if (lo >> 11 != 31) return IN_BAD;
        a = pc + 4 + (u32)((s32)(h << 21) >> 9) + (lo & 0x7FF) * 2;
        R[14] = (pc + 4) | 1;
        if (in_call(c, pc, a | 1, sp0, 1)) return IN_RET;
        *next = (pc + 4) | 1;
        return IN_JUMP;
    }
    default: return IN_BAD;
    }
#undef VAL
    return IN_NEXT;
}

/* ---- ARM ---- */
#define VAL(x) ((x) == 15 ? pc + 8 : R[x])

/* the second operand of a data-processing instruction, or a shifted register offset; *sc: the carry of the shifter */
static u32 arm_shift(Cpu *c, u32 w, u32 pc, u32 *sc) {
    u32 v = VAL(w & 15), ty = (w >> 5) & 3, n;
    if (w & 0x10) n = R[(w >> 8) & 15] & 255;
    else {
        n = (w >> 7) & 31;
        if (!n) {
            if (ty == 0) return v;
            if (ty == 3) { *sc = v & 1; return (C << 31) | (v >> 1); }
            n = 32;
        }
    }
    switch (ty) {
    case 0: return lsl_c(v, n, sc);
    case 1: return lsr_c(v, n, sc);
    case 2: return asr_c(v, n, sc);
    default: return ror_c(v, n, sc);
    }
}

static int arm_extra(Cpu *c, u32 w, u32 pc) {
    u32 rn = (w >> 16) & 15, rd = (w >> 12) & 15, rs = (w >> 8) & 15, rm = w & 15, sh = (w >> 5) & 3, a, e, t;
    if (sh == 0) {
        if ((w & 0x0FC000F0) == 0x90) { /* MUL, MLA: here rn is the destination */
            t = R[rm] * R[rs] + ((w & (1u << 21)) ? R[rd] : 0);
            R[rn] = t;
            if (w & (1u << 20)) SETNZ(t);
        } else if ((w & 0x0F8000F0) == 0x00800090) { /* UMULL, UMLAL, SMULL, SMLAL */
            u64 p = (w & (1u << 22)) ? (u64)((int64_t)(s32)R[rm] * (int64_t)(s32)R[rs]) : (u64)R[rm] * R[rs];
            if (w & (1u << 21)) p += (u64)R[rn] << 32 | R[rd];
            R[rn] = (u32)(p >> 32); R[rd] = (u32)p;
            if (w & (1u << 20)) { N = (u32)(p >> 63); Z = p == 0; }
        } else if ((w & 0x0FB00FF0) == 0x01000090) { /* SWP, SWPB */
            a = R[rn];
            if (w & (1u << 22)) { t = rd8(a); wr8(a, R[rm]); } else { t = rd32(a); wr32(a, R[rm]); }
            R[rd] = t;
        } else return IN_BAD;
        return IN_NEXT;
    }
    int p = (w >> 24) & 1, wb = (w >> 21) & 1;
    if (rd == 15 || (!p && wb)) return IN_BAD;
    t = (w & (1u << 22)) ? ((w >> 4) & 0xF0) | rm : R[rm];
    a = VAL(rn); e = (w & (1u << 23)) ? a + t : a - t;
    if (p) a = e;
    if (w & (1u << 20)) {
        t = sh == 1 ? rd16(a) : sh == 2 ? rdsb(a) : rdsh(a);
        if (!p || wb) R[rn] = e;
        R[rd] = t;
    } else {
        if (sh != 1) return IN_BAD;
        wr16(a, R[rd]);
        if (!p || wb) R[rn] = e;
    }
    return IN_NEXT;
}

static int step_arm(Cpu *c, u32 pc, u32 lr0, u32 sp0, u32 *next) {
    OB(rd32(pc + 8));
    u32 w = rd32(pc), rn = (w >> 16) & 15, rd = (w >> 12) & 15, sbit = (w >> 20) & 1, a, e, t;
    if (w >> 28 == 15) return IN_BAD;
    if (!cond_ok(c, w >> 28)) return IN_NEXT;
    int kind = R[14] == pc + 4 && (rd32(pc - 4) & 0x0FFFFFFF) == 0x01A0E00F ? CALL : FAR; /* MOV LR, PC just before: a call through a register */
    if ((w & 0x0FFFFFF0) == 0x012FFF10) return (w & 15) == 14 ? IN_RET : in_indirect(c, pc, VAL(w & 15), kind, lr0, sp0, next);
    switch ((w >> 25) & 7) {
    case 0: case 1: {
        int imm = (w >> 25) & 1;
        if (!imm && (w & 0x90) == 0x90) return arm_extra(c, w, pc);
        if (!imm && (w & 0x0FBF0FFF) == 0x010F0000) { R[rd] = (w & (1u << 22)) ? rt_mrs_spsr(c) : rt_mrs(c); return IN_NEXT; }
        if ((!imm && (w & 0x0FB0FFF0) == 0x0120F000) || (imm && (w & 0x0FB0F000) == 0x0320F000)) {
            u32 k = ((w >> 8) & 15) * 2;
            t = imm ? (k ? (w & 255) >> k | (w & 255) << (32 - k) : w & 255) : VAL(w & 15);
            if (w & (1u << 22)) rt_msr_spsr(c, rn, t); else rt_msr(c, rn, t);
            return IN_NEXT;
        }
        u32 op = (w >> 21) & 15, sc = C, b, r = 0, junk;
        int test = op >= 8 && op <= 11;
        if (test && !sbit) return IN_BAD;
        if (sbit && rd == 15 && !test) return IN_BAD; /* an exception return: the runtime does it, not the game */
        if (imm) {
            u32 k = ((w >> 8) & 15) * 2;
            b = w & 255;
            if (k) { b = b >> k | b << (32 - k); sc = b >> 31; }
        } else b = arm_shift(c, w, pc, &sc);
        a = VAL(rn);
        if (op == 3 || op == 7) { t = a; a = b; b = t; } /* RSB, RSC */
        switch (op) {
        case 0: case 8: r = a & b; goto logic;
        case 1: case 9: r = a ^ b; goto logic;
        case 12: r = a | b; goto logic;
        case 13: r = b; goto logic;
        case 14: r = a & ~b; goto logic;
        case 15: r = ~b;
        logic: if (sbit) { SETNZ(r); C = sc; } break;
        case 2: case 3: if (sbit) SUBS(r, a, b); else r = a - b; break;
        case 4: if (sbit) ADDS(r, a, b); else r = a + b; break;
        case 5: if (sbit) ADCS(r, a, b); else r = a + b + C; break;
        case 6: case 7: if (sbit) SBCS(r, a, b); else r = a - b - (1 - C); break;
        case 10: CMP(a, b); break;
        default: ADDS(junk, a, b); (void)junk; break;
        }
        if (test) return IN_NEXT;
        if (rd != 15) { R[rd] = r; return IN_NEXT; }
        if (op == 13 && !imm && (w & 0xFFF) == 14) return IN_RET;
        return in_indirect(c, pc, r & ~3u, kind == CALL ? CALL : BLOCK, lr0, sp0, next);
    }
    case 2: case 3: {
        int p = (w >> 24) & 1, wb = (w >> 21) & 1, byte = (w >> 22) & 1;
        u32 sc = C;
        if ((w & (1u << 25)) && (w & 0x10)) return IN_BAD;
        if (!p && wb) return IN_BAD;
        t = (w & (1u << 25)) ? arm_shift(c, w, pc, &sc) : w & 0xFFF;
        a = VAL(rn); e = (w & (1u << 23)) ? a + t : a - t;
        if (p) a = e;
        if (sbit) {
            t = byte ? rd8(a) : rd32(a);
            if (!p || wb) R[rn] = e;
            if (rd == 15) return in_indirect(c, pc, t & ~3u, kind, lr0, sp0, next);
            R[rd] = t;
        } else {
            t = rd == 15 ? pc + 12 : R[rd];
            if (byte) wr8(a, t); else wr32(a, t);
            if (!p || wb) R[rn] = e;
        }
        return IN_NEXT;
    }
    case 4: {
        u32 n = 0, k = 0, pcv = 0, base = R[rn], nb;
        if ((w & (1u << 22)) || !(w & 0xFFFF) || rn == 15) return IN_BAD;
        for (int i = 0; i < 16; i++) n += (w >> i) & 1;
        nb = (w & (1u << 23)) ? base + n * 4 : base - n * 4;
        a = (w & (1u << 23)) ? base : nb;
        if (((w >> 24) & 1) == ((w >> 23) & 1)) a += 4; /* IB and DA start one word above */
        for (u32 i = 0; i < 16; i++) {
            if (!(w & (1u << i))) continue;
            if (sbit) { t = rd32(a + k * 4); if (i == 15) pcv = t; else R[i] = t; }
            else wr32(a + k * 4, i == 15 ? pc + 12 : i == rn && k && (w & (1u << 21)) ? nb : R[i]);
            k++;
        }
        if ((w & (1u << 21)) && !(sbit && (w & (1u << rn)))) R[rn] = nb;
        if (sbit && (w & 0x8000)) return rn == 13 ? IN_RET : in_indirect(c, pc, pcv & ~3u, kind, lr0, sp0, next);
        return IN_NEXT;
    }
    case 5:
        a = pc + 8 + (u32)((s32)(w << 8) >> 6);
        if (!(w & (1u << 24))) return in_branch(c, pc, a, next);
        R[14] = pc + 4;
        return in_call(c, pc, a, sp0, 1) ? IN_RET : IN_NEXT;
    case 7:
        if (w & (1u << 24)) { rt_swi(c, (w >> 16) & 255); return IN_NEXT; }
        return IN_BAD;
    default: return IN_BAD;
    }
}
#undef VAL

static int code_here(u32 a) {
    u32 k = a >> 24;
    return k == 2 || k == 3 || (k >= 8 && k < 0x0E && (a & 0x01FFFFFF) < rt_rom_len);
}

void rt_interpret(Cpu *c, u32 target) {
    u32 lr0 = R[14], sp0 = R[13], next = 0, first = target;
    for (;;) {
        int thumb = target & 1;
        u32 pc = thumb ? target & ~1u : target & ~3u;
        int r = !code_here(pc) ? IN_BAD : thumb ? step_thumb(c, pc, lr0, sp0, &next) : step_arm(c, pc, lr0, sp0, &next);
        if (r == IN_NEXT) target = thumb ? (pc + 2) | 1 : pc + 4;
        else if (r == IN_JUMP) target = next;
        else if (r == IN_RET) return;
        else {
            fprintf(stderr, "cannot interpret 0x%08X (%s, entered at 0x%08X from 0x%08X)\n", pc, thumb ? "Thumb" : "ARM", first, rt_site);
            fflush(stderr);
            exit(4);
        }
    }
}

#undef R
#undef N
#undef Z
#undef C
#undef V
