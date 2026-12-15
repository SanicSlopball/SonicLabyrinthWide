/* Built-in Game Gear engine (Z80 + Mode 4 VDP + SN76489 PSG) with widescreen rendering and an F1 menu.
   Main profile: Sonic Labyrinth (side strips drawn from the level map). Also has older Sonic Blast and
   Tails' Sky Patrol profiles; those games have their own, newer releases. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int8_t s8;
enum { FS = 0x80, FZ = 0x40, FY = 0x20, FH = 0x10, FX = 0x08, FP = 0x04, FN = 0x02, FC = 0x01 };

typedef struct {
    u8 a, f, b, c, d, e, h, l, a2, f2, b2, c2, d2, e2, h2, l2;
    u16 ix, iy, sp, pc;
    u8 i, r, iff1, iff2, im, halted, ei_delay;
    u16 instr_pc;
} Z80;

typedef struct {
    u8 vram[16384];
    u16 cram[32];
    u8 regs[16];
    u8 flag, latch, code, rdbuf, cramlatch, status, frame_pending, line_pending;
    u16 addr;
    int line, line_counter;
} VDP;

typedef struct {
    Z80 cpu;
    VDP v;
    u8 ram[8192];
    u8 cartram[32768];
    u8 ramctl, bank0, bank1, bank2;
    u8 pad, start;
    u32 frame;
    int carry;
} Machine;

static Machine m;
#define cpu m.cpu
#define vdp m.v

static u8 rom_[2 * 1024 * 1024];
static u32 romsize, rommask;
static u32 fb[256 * 192];
static int bg_only;
static int profile;   /* 0 = Sonic Blast (level-map strips, cheats, zone select), 1 = Tails' Sky Patrol (the game already fills the whole 256-pixel width),
                         2 = Sonic Labyrinth (level-map strips from the game's 40-wide metatile map) */
static int lab_bank = 20;   /* Labyrinth: ROM bank holding the current level's map + metatile table (captured when the game's own tile streamer reads it) */
/* F1 menu state (see menu code near gg_run_frame) */
static int zs_stage;       /* Labyrinth: stage index forced when the level loader runs */
static int cheat_invinc;   /* Sky Patrol: Tails cannot be hurt */
static int zs_emer, zs_pending, zs_zone, zs_act, menu_open, menu_sel, sel_idx;   /* zone select: values forced when the game loads a level */
static u8 partab[256];
static int cam_frame = -100;          /* frame on which the camera-follow routine last ran */
static u8 def_bank, tbl_bank = 1;     /* ROM banks holding the block definitions / row table */
static void psg_write(u8 v);

/* ---- VDP write log ---- */
typedef struct { u32 frame; u16 line; u8 type; u8 b0; u16 pc; u16 addr; u8 val; u8 b1; u8 b2; u8 pad; } LogEnt;
#define LOGCAP (1 << 12)
static LogEnt *logbuf; static int logn, logon;
static void logw(int type, u16 addr, u8 val)
{
    if (!logon || logn >= LOGCAP) return;
    LogEnt *e = &logbuf[logn++];
    e->frame = m.frame; e->line = (u16)vdp.line; e->type = (u8)type; e->b0 = m.bank0;
    e->pc = cpu.instr_pc; e->addr = addr; e->val = val; e->b1 = m.bank1; e->b2 = m.bank2;
}

/* ---- memory ---- */
static u32 ramr[8192];
static inline u8 rd(u16 a)
{
    if (a < 0x400) return rom_[a & rommask];
    if (a < 0x4000) return rom_[((u32)m.bank0 * 0x4000 + a) & rommask];
    if (a < 0x8000) return rom_[((u32)m.bank1 * 0x4000 + (a - 0x4000)) & rommask];
    if (a < 0xC000) {
        if (m.ramctl & 8) return m.cartram[(a - 0x8000) + ((m.ramctl & 4) ? 0x4000 : 0)];
        return rom_[((u32)m.bank2 * 0x4000 + (a - 0x8000)) & rommask];
    }
    ramr[a & 0x1FFF]++;
    ramr[a & 0x1FFF]++;
    return m.ram[a & 0x1FFF];
}
static u32 ramw[8192]; static u16 ramwpc[8192];
static inline void wr(u16 a, u8 v)
{
    if (a >= 0xC000) {
        ramw[a & 0x1FFF]++; ramwpc[a & 0x1FFF] = cpu.instr_pc;
        m.ram[a & 0x1FFF] = v;
        if (a >= 0xFFFC) {
            switch (a) {
            case 0xFFFC: m.ramctl = v; break;
            case 0xFFFD: m.bank0 = v; break;
            case 0xFFFE: m.bank1 = v; break;
            case 0xFFFF: m.bank2 = v; break;
            }
        }
    } else if (a >= 0x8000 && (m.ramctl & 8)) {
        m.cartram[(a - 0x8000) + ((m.ramctl & 4) ? 0x4000 : 0)] = v;
    }
}
static inline u16 rd16(u16 a) { return rd(a) | (rd((u16)(a + 1)) << 8); }
static inline void wr16(u16 a, u16 v) { wr(a, v & 255); wr((u16)(a + 1), v >> 8); }

/* ---- VDP ---- */
static u8 vdp_status_read(void)
{
    u8 s = vdp.status;
    vdp.status = 0;
    vdp.line_pending = 0;
    vdp.flag = 0;
    return s;
}
static u8 vdp_data_read(void)
{
    vdp.flag = 0;
    u8 r = vdp.rdbuf;
    vdp.rdbuf = vdp.vram[vdp.addr & 0x3FFF];
    vdp.addr = (vdp.addr + 1) & 0x3FFF;
    return r;
}
static void vdp_data_write(u8 v)
{
    vdp.flag = 0;
    vdp.rdbuf = v;
    if (vdp.code == 3) {
        int a = vdp.addr & 0x3F;
        if (!(a & 1)) vdp.cramlatch = v;
        else vdp.cram[a >> 1] = (u16)(((v << 8) | vdp.cramlatch) & 0x0FFF);
        logw(2, (u16)a, v);
    } else {
        vdp.vram[vdp.addr & 0x3FFF] = v;
        logw(0, vdp.addr & 0x3FFF, v);
    }
    vdp.addr = (vdp.addr + 1) & 0x3FFF;
}
static void vdp_ctl_write(u8 v)
{
    if (!vdp.flag) {
        vdp.latch = v;
        vdp.addr = (u16)((vdp.addr & 0x3F00) | v);
        vdp.flag = 1;
    } else {
        vdp.flag = 0;
        vdp.code = v >> 6;
        vdp.addr = (u16)(vdp.latch | ((v & 0x3F) << 8));
        if (vdp.code == 0) {
            vdp.rdbuf = vdp.vram[vdp.addr];
            vdp.addr = (vdp.addr + 1) & 0x3FFF;
        } else if (vdp.code == 2) {
            vdp.regs[v & 0x0F] = vdp.latch;
            logw(1, v & 0x0F, vdp.latch);
        }
    }
}
static int irq_line(void)
{
    return ((vdp.status & 0x80) && (vdp.regs[1] & 0x20)) || (vdp.line_pending && (vdp.regs[0] & 0x10));
}

static u8 port_in(u8 p)
{
    if (p < 0x07) { if (p == 0) return (u8)((m.start ? 0x00 : 0x80) | 0x40); return 0xFF; }
    if (p < 0x40) return 0xFF;
    if (p < 0x80) {
        if (!(p & 1)) { int l = vdp.line; return (u8)(l <= 0xDA ? l : l - 6); }
        return 0;
    }
    if (p < 0xC0) return (p & 1) ? vdp_status_read() : vdp_data_read();
    if (!(p & 1)) return m.pad;
    return 0xFF;
}
static void port_out(u8 p, u8 v)
{
    if (p >= 0x40 && p < 0x80) psg_write(v);
    else if (p >= 0x80 && p < 0xC0) { if (p & 1) vdp_ctl_write(v); else vdp_data_write(v); }
}

/* ---- Z80 ---- */
static inline u8 fetch(void) { return rd(cpu.pc++); }
static inline u16 fetch16(void) { u16 l = fetch(); return (u16)(l | (fetch() << 8)); }
#define BC ((cpu.b << 8) | cpu.c)
#define DE ((cpu.d << 8) | cpu.e)
#define HL ((cpu.h << 8) | cpu.l)
static inline void setBC(u16 v) { cpu.b = v >> 8; cpu.c = v & 255; }
static inline void setDE(u16 v) { cpu.d = v >> 8; cpu.e = v & 255; }
static inline void setHL(u16 v) { cpu.h = v >> 8; cpu.l = v & 255; }
static inline void push16(u16 v) { cpu.sp -= 2; wr16(cpu.sp, v); }
static inline u16 pop16(void) { u16 v = rd16(cpu.sp); cpu.sp += 2; return v; }

static u8 get8(int i, int p)
{
    switch (i) {
    case 0: return cpu.b; case 1: return cpu.c; case 2: return cpu.d; case 3: return cpu.e;
    case 4: return p == 1 ? cpu.ix >> 8 : p == 2 ? cpu.iy >> 8 : cpu.h;
    case 5: return p == 1 ? cpu.ix & 255 : p == 2 ? cpu.iy & 255 : cpu.l;
    default: return cpu.a;
    }
}
static void set8(int i, int p, u8 v)
{
    switch (i) {
    case 0: cpu.b = v; break; case 1: cpu.c = v; break; case 2: cpu.d = v; break; case 3: cpu.e = v; break;
    case 4: if (p == 1) cpu.ix = (u16)((cpu.ix & 255) | (v << 8)); else if (p == 2) cpu.iy = (u16)((cpu.iy & 255) | (v << 8)); else cpu.h = v; break;
    case 5: if (p == 1) cpu.ix = (u16)((cpu.ix & 0xFF00) | v); else if (p == 2) cpu.iy = (u16)((cpu.iy & 0xFF00) | v); else cpu.l = v; break;
    default: cpu.a = v; break;
    }
}
static u16 get_rp(int p, int pfx)
{
    switch (p) { case 0: return BC; case 1: return DE; case 2: return pfx == 1 ? cpu.ix : pfx == 2 ? cpu.iy : HL; default: return cpu.sp; }
}
static void set_rp(int p, int pfx, u16 v)
{
    switch (p) { case 0: setBC(v); break; case 1: setDE(v); break;
    case 2: if (pfx == 1) cpu.ix = v; else if (pfx == 2) cpu.iy = v; else setHL(v); break;
    default: cpu.sp = v; }
}
static u16 get_rp2(int p, int pfx)
{
    switch (p) { case 0: return BC; case 1: return DE; case 2: return pfx == 1 ? cpu.ix : pfx == 2 ? cpu.iy : HL; default: return (u16)((cpu.a << 8) | cpu.f); }
}
static void set_rp2(int p, int pfx, u16 v)
{
    switch (p) { case 0: setBC(v); break; case 1: setDE(v); break;
    case 2: if (pfx == 1) cpu.ix = v; else if (pfx == 2) cpu.iy = v; else setHL(v); break;
    default: cpu.a = v >> 8; cpu.f = v & 255; }
}
static inline u16 idx_ea(int pfx) { s8 d = (s8)fetch(); return (u16)((pfx == 1 ? cpu.ix : cpu.iy) + d); }

static int cond(int cc)
{
    switch (cc) {
    case 0: return !(cpu.f & FZ); case 1: return cpu.f & FZ; case 2: return !(cpu.f & FC); case 3: return cpu.f & FC;
    case 4: return !(cpu.f & FP); case 5: return cpu.f & FP; case 6: return !(cpu.f & FS); default: return cpu.f & FS;
    }
}

static u8 add8(u8 a, u8 b, int c)
{
    int r = a + b + c;
    u8 res = (u8)r;
    cpu.f = (res & 0x80) | (res == 0 ? FZ : 0) | (res & 0x28) | (((a ^ b ^ res) & 0x10) ? FH : 0) |
            ((~(a ^ b) & (a ^ res) & 0x80) ? FP : 0) | ((r >> 8) & 1);
    return res;
}
static u8 sub8(u8 a, u8 b, int c)
{
    int r = a - b - c;
    u8 res = (u8)r;
    cpu.f = (res & 0x80) | (res == 0 ? FZ : 0) | (res & 0x28) | (((a ^ b ^ res) & 0x10) ? FH : 0) |
            (((a ^ b) & (a ^ res) & 0x80) ? FP : 0) | FN | ((r >> 8) & 1);
    return res;
}
static void alu(int op, u8 v)
{
    switch (op) {
    case 0: cpu.a = add8(cpu.a, v, 0); break;
    case 1: cpu.a = add8(cpu.a, v, cpu.f & FC); break;
    case 2: cpu.a = sub8(cpu.a, v, 0); break;
    case 3: cpu.a = sub8(cpu.a, v, cpu.f & FC); break;
    case 4: cpu.a &= v; cpu.f = (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | FH | partab[cpu.a]; break;
    case 5: cpu.a ^= v; cpu.f = (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | partab[cpu.a]; break;
    case 6: cpu.a |= v; cpu.f = (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | partab[cpu.a]; break;
    default: sub8(cpu.a, v, 0); cpu.f = (u8)((cpu.f & ~0x28) | (v & 0x28)); break;
    }
}
static u8 inc8(u8 v)
{
    u8 r = v + 1;
    cpu.f = (cpu.f & FC) | (r & 0xA8) | (r == 0 ? FZ : 0) | ((v & 0x0F) == 0x0F ? FH : 0) | (v == 0x7F ? FP : 0);
    return r;
}
static u8 dec8(u8 v)
{
    u8 r = v - 1;
    cpu.f = (cpu.f & FC) | (r & 0xA8) | (r == 0 ? FZ : 0) | ((v & 0x0F) == 0 ? FH : 0) | (v == 0x80 ? FP : 0) | FN;
    return r;
}
static u16 add16(u16 a, u16 b)
{
    u32 r = (u32)a + b;
    cpu.f = (cpu.f & (FS | FZ | FP)) | ((r >> 8) & 0x28) | (((a ^ b ^ r) & 0x1000) ? FH : 0) | ((r >> 16) & 1);
    return (u16)r;
}
static u16 adc16(u16 a, u16 b)
{
    u32 c = cpu.f & FC, r = (u32)a + b + c;
    u16 res = (u16)r;
    cpu.f = ((res >> 8) & 0xA8) | (res == 0 ? FZ : 0) | (((a ^ b ^ res) & 0x1000) ? FH : 0) |
            ((~(a ^ b) & (a ^ res) & 0x8000) ? FP : 0) | ((r >> 16) & 1);
    return res;
}
static u16 sbc16(u16 a, u16 b)
{
    u32 c = cpu.f & FC, r = (u32)a - b - c;
    u16 res = (u16)r;
    cpu.f = ((res >> 8) & 0xA8) | (res == 0 ? FZ : 0) | (((a ^ b ^ res) & 0x1000) ? FH : 0) |
            (((a ^ b) & (a ^ res) & 0x8000) ? FP : 0) | FN | ((r >> 16) & 1);
    return res;
}
static u8 rot(int k, u8 v)
{
    u8 c, r;
    switch (k) {
    case 0: c = v >> 7; r = (u8)((v << 1) | c); break;
    case 1: c = v & 1; r = (u8)((v >> 1) | (c << 7)); break;
    case 2: c = v >> 7; r = (u8)((v << 1) | (cpu.f & FC)); break;
    case 3: c = v & 1; r = (u8)((v >> 1) | ((cpu.f & FC) << 7)); break;
    case 4: c = v >> 7; r = (u8)(v << 1); break;
    case 5: c = v & 1; r = (u8)((v >> 1) | (v & 0x80)); break;
    case 6: c = v >> 7; r = (u8)((v << 1) | 1); break;
    default: c = v & 1; r = (u8)(v >> 1); break;
    }
    cpu.f = (r & 0xA8) | (r == 0 ? FZ : 0) | partab[r] | c;
    return r;
}

static const u8 cyc_main[256] = {
    4,10,7,6,4,4,7,4, 4,11,7,6,4,4,7,4,  8,10,7,6,4,4,7,4, 12,11,7,6,4,4,7,4,
    7,10,16,6,4,4,7,4, 7,11,16,6,4,4,7,4,  7,10,13,6,11,11,10,4, 7,11,13,6,4,4,7,4,
    4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,  4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,
    4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,  7,7,7,7,7,7,4,7, 4,4,4,4,4,4,7,4,
    4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,  4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,
    4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,  4,4,4,4,4,4,7,4, 4,4,4,4,4,4,7,4,
    5,10,10,10,10,11,7,11, 5,10,10,4,10,17,7,11,  5,10,10,11,10,11,7,11, 5,4,10,11,10,4,7,11,
    5,10,10,19,10,11,7,11, 5,4,10,4,10,4,7,11,  5,10,10,4,10,11,7,11, 5,6,10,4,10,4,7,11
};

static void ed_op(u8 op, int *cyc)
{
    int y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    *cyc += 8;
    if (op >= 0x40 && op < 0x80) {
        switch (z) {
        case 0: { u8 v = port_in(cpu.c); cpu.f = (cpu.f & FC) | (v & 0xA8) | (v == 0 ? FZ : 0) | partab[v];
                  if (y != 6) set8(y, 0, v);
                  *cyc += 4; break; }
        case 1: port_out(cpu.c, y == 6 ? 0 : get8(y, 0)); *cyc += 4; break;
        case 2: { u16 hl = HL, rr = get_rp(p, 0); setHL(q ? adc16(hl, rr) : sbc16(hl, rr)); *cyc += 7; break; }
        case 3: { u16 a = fetch16(); if (q) set_rp(p, 0, rd16(a)); else wr16(a, get_rp(p, 0)); *cyc += 12; break; }
        case 4: { u8 a = cpu.a; cpu.a = sub8(0, a, 0); break; }
        case 5: cpu.iff1 = cpu.iff2; cpu.pc = pop16(); *cyc += 6; break;
        case 6: cpu.im = (y & 3) == 2 ? 1 : (y & 3) == 3 ? 2 : 0; break;
        default:
            switch (y) {
            case 0: cpu.i = cpu.a; *cyc += 1; break;
            case 1: cpu.r = cpu.a; *cyc += 1; break;
            case 2: cpu.a = cpu.i; cpu.f = (cpu.f & FC) | (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | (cpu.iff2 ? FP : 0); *cyc += 1; break;
            case 3: cpu.a = cpu.r; cpu.f = (cpu.f & FC) | (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | (cpu.iff2 ? FP : 0); *cyc += 1; break;
            case 4: { u8 t = rd((u16)HL); wr((u16)HL, (u8)((cpu.a << 4) | (t >> 4))); cpu.a = (cpu.a & 0xF0) | (t & 0x0F);
                      cpu.f = (cpu.f & FC) | (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | partab[cpu.a]; *cyc += 10; break; }
            case 5: { u8 t = rd((u16)HL); wr((u16)HL, (u8)((t << 4) | (cpu.a & 0x0F))); cpu.a = (cpu.a & 0xF0) | (t >> 4);
                      cpu.f = (cpu.f & FC) | (cpu.a & 0xA8) | (cpu.a == 0 ? FZ : 0) | partab[cpu.a]; *cyc += 10; break; }
            default: break;
            }
        }
        return;
    }
    if (op >= 0xA0 && (op & 0x24) == 0x20 && z < 4) {
        int dec = y & 1, rep = y >> 2 & 1; /* y: 4=I,5=D,6=IR,7=DR */
        dec = op & 8; rep = op & 0x10;
        switch (z) {
        case 0: { u8 v = rd((u16)HL); wr((u16)DE, v); setHL((u16)(HL + (dec ? -1 : 1))); setDE((u16)(DE + (dec ? -1 : 1)));
                  setBC((u16)(BC - 1)); u8 n = v + cpu.a;
                  cpu.f = (cpu.f & (FS | FZ | FC)) | ((n & 2) ? FY : 0) | (n & 8) | (BC ? FP : 0);
                  if (rep && BC) { cpu.pc -= 2; *cyc += 5; } *cyc += 8; break; }
        case 1: { u8 v = rd((u16)HL); u8 r = cpu.a - v; int h = ((cpu.a ^ v ^ r) & 0x10) ? 1 : 0;
                  setHL((u16)(HL + (dec ? -1 : 1))); setBC((u16)(BC - 1));
                  cpu.f = (cpu.f & FC) | (r & 0x80) | (r == 0 ? FZ : 0) | (h ? FH : 0) | (BC ? FP : 0) | FN;
                  if (rep && BC && r) { cpu.pc -= 2; *cyc += 5; } *cyc += 8; break; }
        case 2: { u8 v = port_in(cpu.c); wr((u16)HL, v); setHL((u16)(HL + (dec ? -1 : 1))); cpu.b--;
                  cpu.f = (cpu.f & FC) | (cpu.b == 0 ? FZ : 0) | (cpu.b & 0x80) | FN;
                  if (rep && cpu.b) { cpu.pc -= 2; *cyc += 5; } *cyc += 8; break; }
        default: { u8 v = rd((u16)HL); cpu.b--; port_out(cpu.c, v); setHL((u16)(HL + (dec ? -1 : 1)));
                  cpu.f = (cpu.f & FC) | (cpu.b == 0 ? FZ : 0) | (cpu.b & 0x80) | FN;
                  if (rep && cpu.b) { cpu.pc -= 2; *cyc += 5; } *cyc += 8; break; }
        }
    }
}

static int cb_op(int pfx)
{
    int cyc = 8;
    u16 ea = 0;
    if (pfx) ea = idx_ea(pfx);
    u8 op = fetch();
    int x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    u8 v;
    if (pfx) { v = rd(ea); cyc = 20; }
    else if (z == 6) { ea = (u16)HL; v = rd(ea); cyc = 15; }
    else v = get8(z, 0);
    if (x == 1) {
        u8 bit = v & (1 << y);
        cpu.f = (cpu.f & FC) | FH | (bit ? 0 : (FZ | FP)) | (y == 7 && bit ? FS : 0) | (v & 0x28);
        return (pfx || z == 6) ? (pfx ? 20 : 12) : 8;
    }
    u8 r;
    if (x == 0) r = rot(y, v);
    else if (x == 2) r = v & ~(1 << y);
    else r = v | (1 << y);
    if (pfx || z == 6) { wr(ea, r); if (pfx && z != 6) set8(z, 0, r); }
    else set8(z, 0, r);
    return cyc;
}

static u16 minsp = 0xFFFF;
static int watch_pc = -1; static u16 watch_ix; static int watch_b;
static u16 *tracebuf; static int tracen, traceon, tracecap = 1 << 20;
static int step(void)
{
    int cyc = 0;
    if (cpu.ei_delay) cpu.ei_delay = 0;
    else if (cpu.iff1 && irq_line()) {
        cpu.halted = 0;
        cpu.iff1 = cpu.iff2 = 0;
        push16(cpu.pc);
        cpu.pc = cpu.im == 2 ? rd16((u16)((cpu.i << 8) | 0xFF)) : 0x38;
        return 13;
    }
    if (cpu.halted) return 4;
    cpu.instr_pc = cpu.pc;
    if (cpu.pc == 0x37DA) cam_frame = (int)m.frame;
    if (zs_pending && profile == 0 && m.bank1 == 1 && (cpu.pc == 0x5200 || cpu.pc == 0x5239)) {   /* level loader reads zone/act here */
        m.ram[0xD12C - 0xC000] = (u8)zs_zone; m.ram[0xD12D - 0xC000] = (u8)zs_act;
        m.ram[0xD172 - 0xC000] = (u8)zs_emer;                 /* the new-game init cleared the emeralds: keep what the player had */
        if (cpu.pc == 0x5200) zs_pending = 0;
    }
    if (zs_pending && profile == 2 && cpu.pc == 0x762B) { m.ram[0xC150 - 0xC000] = (u8)zs_stage; zs_pending = 0; }   /* level loader reads the stage here */
    if (cheat_invinc && profile == 1 && m.bank1 == 1 && cpu.pc == 0x4032)
        cpu.f &= (u8)~FC;                                  /* Sky Patrol hit tests return carry = hit: report "no hit" */
    if (cheat_invinc && profile == 1 && m.bank1 == 1 && cpu.pc == 0x42E4) {   /* fell below the bottom of the screen: stop at the floor instead of dying */
        wr(cpu.ix + 9, 0x00); wr(cpu.ix + 10, 0xD7); cpu.pc = 0x42D1;      /* the RET just above */
    }
    if (cpu.pc == 0x4BAA || cpu.pc == 0x4A70) { def_bank = m.bank2; tbl_bank = m.bank1; }
    if (profile == 2) {
        if (cpu.pc == 0x03A0) cam_frame = (int)m.frame;                   /* object-update loop: runs every frame in a level, never on menus/title */
        if (cpu.pc == 0x7949 || cpu.pc == 0x79D5) lab_bank = m.bank2;     /* column / row streamer reading the level map */
    }
    if ((int)cpu.pc == watch_pc) { watch_ix = cpu.ix; watch_b = m.bank0 | (m.bank1 << 8) | (m.bank2 << 16); }
    if (cpu.sp < minsp && cpu.sp > 0xC000) minsp = cpu.sp;
    if (traceon && tracen < tracecap) tracebuf[tracen++] = cpu.pc;
    u8 op = fetch();
    cpu.r = (u8)((cpu.r & 0x80) | ((cpu.r + 1) & 0x7F));
    int pfx = 0;
    while (op == 0xDD || op == 0xFD) { pfx = op == 0xDD ? 1 : 2; op = fetch(); cyc += 4; }
    if (op == 0xCB) return cyc + cb_op(pfx);
    if (op == 0xED) { ed_op(fetch(), &cyc); return cyc; }
    cyc += cyc_main[op];
    int x = op >> 6, y = (op >> 3) & 7, z = op & 7, p = y >> 1, q = y & 1;
    switch (x) {
    case 0:
        switch (z) {
        case 0:
            switch (y) {
            case 0: break;
            case 1: { u8 t; t = cpu.a; cpu.a = cpu.a2; cpu.a2 = t; t = cpu.f; cpu.f = cpu.f2; cpu.f2 = t; break; }
            case 2: { s8 d = (s8)fetch(); cpu.b--; if (cpu.b) { cpu.pc += d; cyc += 5; } break; }
            case 3: { s8 d = (s8)fetch(); cpu.pc += d; break; }
            default: { s8 d = (s8)fetch(); if (cond(y - 4)) { cpu.pc += d; cyc += 5; } break; }
            }
            break;
        case 1:
            if (!q) set_rp(p, pfx, fetch16());
            else { u16 hl = get_rp(2, pfx); set_rp(2, pfx, add16(hl, get_rp(p, pfx))); }
            if (pfx && (q || p == 2)) cyc += 0;
            break;
        case 2:
            switch (p) {
            case 0: if (!q) wr((u16)BC, cpu.a); else cpu.a = rd((u16)BC); break;
            case 1: if (!q) wr((u16)DE, cpu.a); else cpu.a = rd((u16)DE); break;
            case 2: { u16 a = fetch16(); if (!q) wr16(a, get_rp(2, pfx)); else set_rp(2, pfx, rd16(a)); break; }
            default: { u16 a = fetch16(); if (!q) wr(a, cpu.a); else cpu.a = rd(a); break; }
            }
            break;
        case 3: set_rp(p, pfx, (u16)(get_rp(p, pfx) + (q ? -1 : 1))); break;
        case 4:
            if (y == 6) { u16 a = pfx ? idx_ea(pfx) : (u16)HL; if (pfx) cyc += 8; wr(a, inc8(rd(a))); }
            else set8(y, pfx, inc8(get8(y, pfx)));
            break;
        case 5:
            if (y == 6) { u16 a = pfx ? idx_ea(pfx) : (u16)HL; if (pfx) cyc += 8; wr(a, dec8(rd(a))); }
            else set8(y, pfx, dec8(get8(y, pfx)));
            break;
        case 6:
            if (y == 6) { u16 a = pfx ? idx_ea(pfx) : (u16)HL; u8 n = fetch(); if (pfx) cyc += 5; wr(a, n); }
            else set8(y, pfx, fetch());
            break;
        default:
            switch (y) {
            case 0: { u8 c = cpu.a >> 7; cpu.a = (u8)((cpu.a << 1) | c); cpu.f = (cpu.f & (FS | FZ | FP)) | (cpu.a & 0x28) | c; break; }
            case 1: { u8 c = cpu.a & 1; cpu.a = (u8)((cpu.a >> 1) | (c << 7)); cpu.f = (cpu.f & (FS | FZ | FP)) | (cpu.a & 0x28) | c; break; }
            case 2: { u8 c = cpu.a >> 7; cpu.a = (u8)((cpu.a << 1) | (cpu.f & FC)); cpu.f = (cpu.f & (FS | FZ | FP)) | (cpu.a & 0x28) | c; break; }
            case 3: { u8 c = cpu.a & 1; cpu.a = (u8)((cpu.a >> 1) | ((cpu.f & FC) << 7)); cpu.f = (cpu.f & (FS | FZ | FP)) | (cpu.a & 0x28) | c; break; }
            case 4: { u8 a = cpu.a, adj = 0, c = cpu.f & FC, n = cpu.f & FN;
                      if ((cpu.f & FH) || (a & 0x0F) > 9) adj |= 6;
                      if (c || a > 0x99) { adj |= 0x60; c = 1; }
                      u8 r = n ? (u8)(a - adj) : (u8)(a + adj);
                      u8 h = n ? (((cpu.f & FH) && (a & 0x0F) < 6) ? FH : 0) : (((a & 0x0F) > 9) ? FH : 0);
                      cpu.f = (r & 0xA8) | (r == 0 ? FZ : 0) | h | partab[r] | n | c; cpu.a = r; break; }
            case 5: cpu.a = ~cpu.a; cpu.f = (cpu.f & (FS | FZ | FP | FC)) | FH | FN | (cpu.a & 0x28); break;
            case 6: cpu.f = (cpu.f & (FS | FZ | FP)) | FC | (cpu.a & 0x28); break;
            default: { u8 c = cpu.f & FC; cpu.f = (cpu.f & (FS | FZ | FP)) | (c ? FH : FC) | (cpu.a & 0x28); break; }
            }
        }
        break;
    case 1:
        if (op == 0x76) { cpu.halted = 1; }
        else if (y == 6) { u16 a = pfx ? idx_ea(pfx) : (u16)HL; if (pfx) cyc += 8; wr(a, get8(z, 0)); }
        else if (z == 6) { u16 a = pfx ? idx_ea(pfx) : (u16)HL; if (pfx) cyc += 8; set8(y, 0, rd(a)); }
        else set8(y, pfx, get8(z, pfx));
        break;
    case 2:
        if (z == 6) { u16 a = pfx ? idx_ea(pfx) : (u16)HL; if (pfx) cyc += 8; alu(y, rd(a)); }
        else alu(y, get8(z, pfx));
        break;
    default:
        switch (z) {
        case 0: if (cond(y)) { cpu.pc = pop16(); cyc += 6; } break;
        case 1:
            if (!q) set_rp2(p, pfx, pop16());
            else switch (p) {
                case 0: cpu.pc = pop16(); break;
                case 1: { u8 t;
                    t = cpu.b; cpu.b = cpu.b2; cpu.b2 = t; t = cpu.c; cpu.c = cpu.c2; cpu.c2 = t;
                    t = cpu.d; cpu.d = cpu.d2; cpu.d2 = t; t = cpu.e; cpu.e = cpu.e2; cpu.e2 = t;
                    t = cpu.h; cpu.h = cpu.h2; cpu.h2 = t; t = cpu.l; cpu.l = cpu.l2; cpu.l2 = t; break; }
                case 2: cpu.pc = get_rp(2, pfx); break;
                default: cpu.sp = get_rp(2, pfx); break;
            }
            break;
        case 2: { u16 a = fetch16(); if (cond(y)) cpu.pc = a; break; }
        case 3:
            switch (y) {
            case 0: cpu.pc = fetch16(); break;
            case 2: { u8 n = fetch(); port_out(n, cpu.a); break; }
            case 3: { u8 n = fetch(); cpu.a = port_in(n); break; }
            case 4: { u16 t = rd16(cpu.sp); wr16(cpu.sp, get_rp(2, pfx)); set_rp(2, pfx, t); break; }
            case 5: { u16 t = DE; setDE((u16)HL); setHL(t); break; }
            case 6: cpu.iff1 = cpu.iff2 = 0; break;
            case 7: cpu.iff1 = cpu.iff2 = 1; cpu.ei_delay = 1; break;
            default: break;
            }
            break;
        case 4: { u16 a = fetch16(); if (cond(y)) { push16(cpu.pc); cpu.pc = a; cyc += 7; } break; }
        case 5:
            if (!q) push16(get_rp2(p, pfx));
            else if (p == 0) { u16 a = fetch16(); push16(cpu.pc); cpu.pc = a; }
            break;
        case 6: alu(y, fetch()); break;
        default: push16(cpu.pc); cpu.pc = (u16)(y * 8); break;
        }
    }
    return cyc;
}


/* ---- widescreen strips: draw the outer parts of the picture from the level data ---- */
static int wide_enable, wide_on, wide_X, wide_Y, wide_tl = 32, wide_tr = 216, wide_stride = 128, wide_rows = 32;
static int lab_x0, lab_y0, lab_p0, lab_q0, lab_mapb, lab_defb;
static inline int ram16(int a) { return m.ram[(a - 0xC000) & 0x1FFF] | (m.ram[(a - 0xC000 + 1) & 0x1FFF] << 8); }
static inline int rom16(u32 off) { return rom_[off & rommask] | (rom_[(off + 1) & rommask] << 8); }
static void wide_prepare(void)
{
    wide_on = 0;
    if (!wide_enable) return;
    if (profile == 2) {                                 /* Sonic Labyrinth: isometric scroller, 40-metatile-wide map streamed around the 160x144 window */
        if ((int)m.frame - cam_frame > 3) return;       /* object loop not running: menu / title / cutscene */
        int o = (ram16(0xC23A) - 0x7800) >> 1;
        if (o < 0 || o >= 32 * 28) return;
        int nc = o & 31, nr = o >> 5;
        int hs = vdp.regs[8], vs = vdp.regs[9];
        lab_x0 = (s8)m.ram[0xC238 - 0xC000]; lab_y0 = (s8)m.ram[0xC239 - 0xC000];
        lab_p0 = ((nc * 8 + hs - 16) & 255) + 16;       /* screen x of map tile (x0,y0): 16..271, normally 32..40 */
        lab_q0 = (((nr * 8 - vs + 32) % 224 + 224) % 224) - 32;   /* screen y of that tile: normally 9..16 */
        lab_mapb = ram16(0xC410); lab_defb = ram16(0xC412);
        lab_bank = m.ram[0xC418 - 0xC000];              /* loader stores the level's ROM bank here */
        if (lab_mapb < 0x8000 || lab_defb < 0x8000) return;
        wide_on = 1;
        return;
    }
    if (profile == 1) {                                 /* Sky Patrol: show the full 256x144 the game already draws ... */
        wide_on = !(vdp.regs[8] == 48 && vdp.regs[9] == 200);   /* ... except on menu/text screens (map origin at the window corner: the text would wrap round the 256-pixel map) */
        return;
    }
    if ((int)m.frame - cam_frame > 3) return;          /* camera-follow routine not running: not in a level */
    if (m.ram[0xD3EC - 0xC000] != 0) return;           /* alternate scroll mode */
    int mn = ram16(0xDC71), mx = ram16(0xDC6D);
    if (mx < mn || mx - mn < 96) return;                /* fixed-camera room */
    int hs = vdp.regs[8], vs = vdp.regs[9];
    int x0 = ram16(0xDC57), y0 = ram16(0xDC59), X = -1, Y = -1;
    for (int d = -12; d <= 12; d++) { int c = x0 + d; if (c >= 0 && ((-c) & 255) == hs) { X = c; break; } }
    for (int d = -12; d <= 12; d++) { int c = y0 + d; if (c >= 0 && (c % 224) == vs) { Y = c; break; } }
    if (X < 0 || Y < 0) return;
    {   /* map dimensions come from the level's row-address table: stride = blocks per row, rows = entries that follow the same stride
         * (Green Hill Act 1 is 128x32 blocks, Act 2 is 80x48) */
        int tb = ram16(0xDC51), stride = 128, rows = 32;
        if (tb >= 0x4000 && tb < 0x7F00) {
            u32 o = (u32)tbl_bank * 0x4000 + (u32)(tb - 0x4000);
            int r0 = rom16(o), r1 = rom16(o + 2);
            if (r0 >= 0xC000 && r1 > r0 && r1 - r0 <= 256) {
                stride = r1 - r0; rows = 1;
                while (rows < 128 && rom16(o + 2u * (u32)rows) == r0 + rows * stride && r0 + (rows + 1) * stride <= 0xE000) rows++;
            }
        }
        wide_stride = stride; wide_rows = rows;
    }
    wide_X = X; wide_Y = Y; wide_on = 1;
}
/* ---- Sonic Labyrinth: tile entry for screen pixel (x,y), straight from the level map ---- */
static inline int lab_rom(int a) { return rom_[((u32)lab_bank * 0x4000 + (u32)(a - 0x8000)) & rommask]; }
static int lab_entry(int x, int y)
{
    int fx = x - lab_p0, fy = y - lab_q0;
    int X = lab_x0 + (fx >= 0 ? fx >> 3 : -((7 - fx) >> 3));   /* floor division */
    int Y = lab_y0 + (fy >= 0 ? fy >> 3 : -((7 - fy) >> 3));
    int id = 0;                                                  /* outside the 40-wide map = id 0 = blue void */
    if (X >= 0 && (X >> 1) < 40 && Y >= 0) {
        int a = (lab_mapb + (Y >> 1) * 80 + (X >> 1) * 2) & 0xFFFF;
        if (a >= 0x8000 && a < 0xBFFE) id = lab_rom(a) | (lab_rom(a + 1) << 8);
    }
    int da = (lab_defb + id * 8 + 2 * (((Y & 1) << 1) | (X & 1))) & 0xFFFF;
    if (da < 0x8000 || da >= 0xBFFE) return -1;
    return lab_rom(da) | (lab_rom(da + 1) << 8);
}
/* background tile entry for screen pixel (x,y) from the level map; -1 if outside the map */
static int wide_entry(int x, int y)
{
    int wx = wide_X + x - 48, wy = wide_Y + y - 24;
    if (wx < 0 || wy < 0) return -1;
    int tx = wx >> 3, ty = wy >> 3, bx = tx >> 1, by = ty >> 1;
    if (bx >= wide_stride || by >= wide_rows) return -1;
    int tbl = ram16(0xDC51);
    if (tbl < 0x4000 || tbl >= 0x7F80) return -1;
    int rowaddr = rom16((u32)tbl_bank * 0x4000 + (u32)(tbl - 0x4000) + 2u * (u32)by);
    int ma = rowaddr + bx;
    if (ma < 0xC000) return -1;
    int id = m.ram[ma & 0x1FFF];
    int base = ram16(0xDC4C);
    if (base < 0x8000 || base >= 0xBE00) return -1;
    int p = rom16((u32)def_bank * 0x4000 + (u32)(base - 0x8000) + 2u * (u32)id);
    if (p < 0x8000 || p >= 0xBFF8) return -1;
    return rom16((u32)def_bank * 0x4000 + (u32)(p - 0x8000) + 2u * (u32)(((ty & 1) << 1) | (tx & 1)));
}

/* ---- SN76489 PSG (3 tone + noise), mono ---- */
static struct {
    u16 tone[3]; u8 vol[4]; u8 noisectl; u16 cnt[4]; u8 out[3]; u8 nff; u16 lfsr; u8 latch_ch, latch_vol;
    double acc; long sum; int nsum;
} psg = { {0,0,0}, {15,15,15,15}, 0, {1,1,1,1}, {0,0,0}, 0, 0x8000, 0, 0, 0, 0, 0 };
static int16_t abuf[32768]; static int a_head, a_tail;
static const int psg_vol[16] = { 6000, 4766, 3786, 3007, 2389, 1897, 1507, 1197, 951, 755, 600, 477, 379, 301, 239, 0 };
static void psg_write(u8 v)
{
    if (v & 0x80) {
        psg.latch_ch = (v >> 5) & 3; psg.latch_vol = (v >> 4) & 1;
        int d = v & 15;
        if (psg.latch_vol) psg.vol[psg.latch_ch] = (u8)d;
        else if (psg.latch_ch < 3) psg.tone[psg.latch_ch] = (u16)((psg.tone[psg.latch_ch] & 0x3F0) | d);
        else { psg.noisectl = (u8)(d & 7); psg.lfsr = 0x8000; }
    } else {
        int d = v & 0x3F;
        if (psg.latch_vol) psg.vol[psg.latch_ch] = (u8)(v & 15);
        else if (psg.latch_ch < 3) psg.tone[psg.latch_ch] = (u16)((psg.tone[psg.latch_ch] & 0x00F) | (d << 4));
        else { psg.noisectl = (u8)(v & 7); psg.lfsr = 0x8000; }
    }
}
static void psg_tick(void)
{
    for (int c = 0; c < 3; c++) {
        if (psg.cnt[c] > 0) psg.cnt[c]--;
        if (psg.cnt[c] == 0) { psg.cnt[c] = psg.tone[c] ? psg.tone[c] : 1; psg.out[c] ^= 1; }
    }
    if (psg.cnt[3] > 0) psg.cnt[3]--;
    if (psg.cnt[3] == 0) {
        int r = psg.noisectl & 3;
        psg.cnt[3] = (u16)(r == 3 ? (psg.tone[2] ? psg.tone[2] : 1) : (0x10 << r));
        psg.nff ^= 1;
        if (psg.nff) {
            int fb = (psg.noisectl & 4) ? (__builtin_parity(psg.lfsr & 0x0009) & 1) : (psg.lfsr & 1);
            psg.lfsr = (u16)((psg.lfsr >> 1) | (fb << 15));
        }
    }
    int s = 0;
    for (int c = 0; c < 3; c++) s += psg.out[c] ? psg_vol[psg.vol[c]] : -psg_vol[psg.vol[c]];
    s += (psg.lfsr & 1) ? psg_vol[psg.vol[3]] : -psg_vol[psg.vol[3]];
    psg.sum += s; psg.nsum++;
}
static void psg_run(int cycles)
{
    static int rem;
    rem += cycles;
    while (rem >= 16) {
        rem -= 16;
        psg_tick();
        psg.acc += 16.0;
        if (psg.acc >= 81.1738) {            /* 3579545 Hz / 44100 Hz */
            psg.acc -= 81.1738;
            int16_t smp = (int16_t)(psg.sum / (psg.nsum ? psg.nsum : 1));
            psg.sum = 0; psg.nsum = 0;
            abuf[a_head] = smp; a_head = (a_head + 1) & 32767;
            if (a_head == a_tail) a_tail = (a_tail + 1) & 32767;   /* overflow: drop oldest */
        }
    }
}

/* ---- rendering ---- */

static u32 colour(int idx)
{
    u16 c = vdp.cram[idx & 31];
    u32 r = (c & 0xF) * 17, g = ((c >> 4) & 0xF) * 17, b = ((c >> 8) & 0xF) * 17;
    return 0xFF000000u | (b << 16) | (g << 8) | r;
}
static void render_line(int y)
{
    u32 *out = &fb[y * 256];
    u8 *R = vdp.regs;
    u32 bd = colour(16 + (R[7] & 15));
    if (!(R[1] & 0x40)) { for (int x = 0; x < 256; x++) out[x] = bd; return; }
    u8 bgprio[256];
    int ntbase = (R[2] & 0x0E) << 10;
    for (int x = 0; x < 256; x++) {
        int hs = R[8]; if ((R[0] & 0x40) && y < 16) hs = 0;
        int vs = R[9]; if ((R[0] & 0x80) && x >= 192) vs = 0;
        int col = (x - hs) & 255, ry = (y + vs) % 224;
        int tx = col >> 3, ty = ry >> 3;
        int ent = vdp.vram[(ntbase + (ty * 32 + tx) * 2) & 0x3FFF] | (vdp.vram[(ntbase + (ty * 32 + tx) * 2 + 1) & 0x3FFF] << 8);
        if (wide_on && profile == 2 && y >= 24 && y < 168 && (x < 48 || x >= 208)) {
            int e2 = lab_entry(x, y);
            if (e2 < 0) { out[x] = bd; bgprio[x] = 0; continue; }
            ent = e2;
        }
        if (wide_on && profile == 0 && y >= 24 && y < 168 && (x < wide_tl || x >= wide_tr)) {
            int e2 = wide_entry(x, y);
            if (e2 < 0) { out[x] = bd; bgprio[x] = 0; continue; }
            ent = e2;
        }
        int tile = ent & 0x1FF, py = ry & 7, px = col & 7;
        if (ent & 0x400) py = 7 - py;
        int bit = (ent & 0x200) ? px : 7 - px;
        const u8 *t = &vdp.vram[(tile * 32 + py * 4) & 0x3FFF];
        int ci = ((t[0] >> bit) & 1) | (((t[1] >> bit) & 1) << 1) | (((t[2] >> bit) & 1) << 2) | (((t[3] >> bit) & 1) << 3);
        bgprio[x] = (u8)((ent & 0x1000) && ci);
        if ((R[0] & 0x20) && x < 8 && !(wide_on && profile == 2 && y >= 24 && y < 168)) { out[x] = bd; bgprio[x] = 0; }
        else out[x] = colour(((ent & 0x800) ? 16 : 0) + ci);
    }
    if (bg_only) return;
    int h = (R[1] & 2) ? 16 : 8;
    int sat = (R[5] & 0x7E) << 7, n = 0, sel[8];
    for (int i = 0; i < 64; i++) {
        int sy = vdp.vram[sat + i];
        if (sy == 0xD0) break;
        int top = sy + 1; if (top > 240) top -= 256;
        if (y >= top && y < top + h) { if (n == 8) { vdp.status |= 0x40; break; } sel[n++] = i; }
    }
    for (int k = n - 1; k >= 0; k--) {
        int i = sel[k];
        int sy = vdp.vram[sat + i], top = sy + 1; if (top > 240) top -= 256;
        int sx = vdp.vram[sat + 0x80 + 2 * i] - ((R[0] & 8) ? 8 : 0);
        int tile = vdp.vram[sat + 0x81 + 2 * i];
        if (h == 16) tile &= 0xFE;
        if (R[6] & 4) tile += 256;
        int row = y - top;
        if (row >= 8) { tile++; row -= 8; }
        const u8 *t = &vdp.vram[(tile * 32 + row * 4) & 0x3FFF];
        for (int px = 0; px < 8; px++) {
            int x = sx + px;
            if (x < 0 || x > 255) continue;
            int bit = 7 - px;
            int ci = ((t[0] >> bit) & 1) | (((t[1] >> bit) & 1) << 1) | (((t[2] >> bit) & 1) << 2) | (((t[3] >> bit) & 1) << 3);
            if (!ci) continue;
            if ((R[0] & 0x20) && x < 8 && !(wide_on && profile == 2 && y >= 24 && y < 168)) continue;
            if (bgprio[x]) continue;
            out[x] = colour(16 + ci);
        }
    }
}

static void run_line(void)
{
    int line = vdp.line;
    if (line == 0) wide_prepare();
    if (line < 192) render_line(line);
    if (line <= 192) {
        if (vdp.line_counter == 0) { vdp.line_counter = vdp.regs[10]; vdp.line_pending = 1; }
        else vdp.line_counter--;
    } else vdp.line_counter = vdp.regs[10];
    if (line == 192) vdp.status |= 0x80;
    int budget = 228 + m.carry;
    while (budget > 0) budget -= step();
    m.carry = budget;
    psg_run(228);
}

/* ---- API ---- */
static void emu_frame(void)
{
    for (vdp.line = 0; vdp.line < 262; vdp.line++) run_line();
    m.frame++;
}

/* ---- F1 menu: cheats, options, zone select (drawn over the 160x144 game window, game paused while open) ---- */
void gg_set_wide(int on);
void gg_audio_clear(void);
static int cheat_time, cheat_tlock;
static void soft_reset(void);
static int emer_msg, cheat_rings, cheat_lives, opt_vsync = 1, opt_widescreen = 1;   /* sel_idx: 0..14 = RAM D12E value */
static u32 menu_bg[256 * 192];
enum { MI_RINGS, MI_LIVES, MI_EMER, MI_WIDE, MI_VSYNC, MI_ZONE, MI_GO, MI_INVINC, MI_TIME, MI_TLOCK, MI_COUNT };
static const int items_blast[] = { MI_RINGS, MI_LIVES, MI_EMER, MI_WIDE, MI_VSYNC, MI_ZONE, MI_GO };
static const int items_skypatrol[] = { MI_INVINC, MI_LIVES, MI_WIDE, MI_VSYNC };
static const int items_lab[] = { MI_LIVES, MI_TIME, MI_TLOCK, MI_WIDE, MI_VSYNC, MI_ZONE, MI_GO };
static inline int menu_n(void) { return profile == 2 ? (int)(sizeof items_lab / sizeof *items_lab) : profile ? (int)(sizeof items_skypatrol / sizeof *items_skypatrol) : (int)(sizeof items_blast / sizeof *items_blast); }
static inline int menu_id(int i) { return profile == 2 ? items_lab[i] : profile ? items_skypatrol[i] : items_blast[i]; }
/* 3x5 font, 15 bits per glyph (row-major, MSB = top-left) */
static const struct { char c; u16 g; } font3[] = {
 {'A',0x2BED},
 {'B',0x6BAE},
 {'C',0x3923},
 {'D',0x6B6E},
 {'E',0x79A7},
 {'F',0x79A4},
 {'G',0x396B},
 {'H',0x5BED},
 {'I',0x7497},
 {'J',0x126A},
 {'K',0x5BAD},
 {'L',0x4927},
 {'M',0x5FED},
 {'N',0x6B6D},
 {'O',0x2B6A},
 {'P',0x6BA4},
 {'Q',0x2B7B},
 {'R',0x6BAD},
 {'S',0x388E},
 {'T',0x7492},
 {'U',0x5B6F},
 {'V',0x5B6A},
 {'W',0x5BFD},
 {'X',0x5AAD},
 {'Y',0x5A92},
 {'Z',0x72A7},
 {'0',0x7B6F},
 {'1',0x2C97},
 {'2',0x62A7},
 {'3',0x628E},
 {'4',0x5BC9},
 {'5',0x798E},
 {'6',0x39EF},
 {'7',0x7292},
 {'8',0x7BEF},
 {'9',0x7BCE},
 {'-',0x01C0},
 {':',0x0410},
 {'>',0x4454},
 {'<',0x1511},
 {'/',0x12A4},
 {'.',0x0002},
 {'+',0x05D0},
 {'(',0x1491},
 {')',0x4494}
};
static void mpix(int x, int y, u32 c) { if (x >= 0 && x < 256 && y >= 0 && y < 192) fb[y * 256 + x] = c; }
static void mchar(int x, int y, char ch, u32 col)
{
    if (ch >= 'a' && ch <= 'z') ch -= 32;
    for (unsigned i = 0; i < sizeof font3 / sizeof font3[0]; i++) if (font3[i].c == ch) {
        for (int r = 0; r < 5; r++) for (int c = 0; c < 3; c++) if (font3[i].g >> (14 - r * 3 - c) & 1) mpix(x + c, y + r, col);
        return;
    }
}
static void mtext(int x, int y, const char *s, u32 col) { for (; *s; s++, x += 4) mchar(x, y, *s, col); }
static void mrect(int x0, int y0, int x1, int y1, u32 col) { for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) mpix(x, y, col); }
static void sel_names(int idx, char *out, size_t n)
{
    static const char *zn[] = { "GREEN HILL", "YELLOW DESERT", "RED VOLCANO", "BLUE MARINE", "SILVER CASTLE" };
    if (profile == 2) { snprintf(out, n, "ZONE %d-%d", idx / 3 + 1, idx % 3 + 1); return; }
    snprintf(out, n, "%s %d", zn[idx / 3], idx % 3 + 1);
}
static void menu_draw(void)
{
    memcpy(fb, menu_bg, sizeof fb);
    const int X0 = 52, Y0 = 28, X1 = 204, Y1 = 164;
    for (int y = Y0; y < Y1; y++) for (int x = X0; x < X1; x++) { u32 p = fb[y * 256 + x]; fb[y * 256 + x] = 0xFF000000u | ((p >> 2) & 0x3F3F3F); }
    mrect(X0, Y0, X1, Y0 + 1, 0xFFFFFFFF); mrect(X0, Y1 - 1, X1, Y1, 0xFFFFFFFF); mrect(X0, Y0, X0 + 1, Y1, 0xFFFFFFFF); mrect(X1 - 1, Y0, X1, Y1, 0xFFFFFFFF);
    mtext(X0 + (profile == 2 ? 28 : profile ? 28 : 40), Y0 + 5, profile == 2 ? "SONIC LABYRINTH MENU" : profile ? "TAILS SKY PATROL MENU" : "SONIC BLAST MENU", 0xFF40D0FF);
    char buf[64], nm[40];
    const char *lbl[MI_COUNT] = { "UNLIMITED RINGS", "UNLIMITED LIVES", "ALL EMERALDS", "WIDESCREEN", "VSYNC", "ZONE", "GO TO ZONE", "INVINCIBLE", "UNLIMITED TIME", "TIME LOCK 5:00" };
    for (int n = 0; n < menu_n(); n++) {
        int i = menu_id(n);
        int y = Y0 + 20 + n * 12 + (i == MI_GO ? 6 : 0); u32 col = n == menu_sel ? 0xFF40FFFF : 0xFFFFFFFF;
        if (n == menu_sel) mtext(X0 + 4, y, ">", col);
        mtext(X0 + 10, y, lbl[i], col);
        switch (i) {
        case MI_RINGS: mtext(X0 + 100, y, cheat_rings ? "ON" : "OFF", cheat_rings ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_LIVES: mtext(X0 + 100, y, cheat_lives ? "ON" : "OFF", cheat_lives ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_TLOCK: mtext(X0 + 100, y, cheat_tlock ? "ON" : "OFF", cheat_tlock ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_TIME: mtext(X0 + 100, y, cheat_time ? "ON" : "OFF", cheat_time ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_INVINC: mtext(X0 + 100, y, cheat_invinc ? "ON" : "OFF", cheat_invinc ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_EMER:  mtext(X0 + 100, y, emer_msg ? "GIVEN" : "GIVE", emer_msg ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_WIDE:  mtext(X0 + 100, y, opt_widescreen ? "ON" : "OFF", opt_widescreen ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_VSYNC: mtext(X0 + 100, y, opt_vsync ? "ON" : "OFF", opt_vsync ? 0xFF60FF60 : 0xFFA0A0A0); break;
        case MI_ZONE: sel_names(sel_idx, nm, sizeof nm); snprintf(buf, sizeof buf, "< %s >", nm); mtext(X0 + 10, y + 6, buf, col); break;
        }
    }
    mtext(X0 + 8, Y1 - 24, "UP/DOWN: SELECT  LEFT/RIGHT: CHANGE", 0xFFB0B0B0);
    mtext(X0 + 8, Y1 - 17, "ENTER/Z: TOGGLE OR GO  F1: CLOSE", 0xFFB0B0B0);
    if (profile == 0) mtext(X0 + 8, Y1 - 10, "GO TO ZONE STARTS A NEW GAME THERE", 0xFFB0B0B0);
    if (profile == 2) mtext(X0 + 8, Y1 - 10, "GO TO ZONE RESETS: PICK NORMAL GAME", 0xFFB0B0B0);
}
static void cheats_apply(void)
{
    if (profile == 2) {
        if ((int)m.frame - cam_frame > 3) return;                       /* only while a level is running */
        if (cheat_lives && m.ram[0xC506 - 0xC000] < 9) m.ram[0xC506 - 0xC000] = 9;      /* lives left */
        if (cheat_time && m.ram[0xC157 - 0xC000] == 0 && m.ram[0xC503 - 0xC000] == 0 && m.ram[0xC502 - 0xC000] == 0 && m.ram[0xC501 - 0xC000] <= 3) {
            m.ram[0xC501 - 0xC000] = 9; m.ram[0xC502 - 0xC000] = 5;     /* Normal Game countdown (min / tens / units): top back up to 0'59 */
        }
        if (cheat_tlock && m.ram[0xC157 - 0xC000] == 0) {                /* pin the countdown at 5'00 (minutes / tens / units) */
            m.ram[0xC503 - 0xC000] = 5; m.ram[0xC502 - 0xC000] = 0; m.ram[0xC501 - 0xC000] = 0;
        }
        return;
    }
    if (profile) {
        if (cheat_lives && m.ram[0xD795 - 0xC000] != 9) { m.ram[0xD795 - 0xC000] = 9; m.ram[0xD796 - 0xC000] = 1; }   /* lives (binary); D796 = redraw HUD */
        return;
    }
    if (cheat_rings) m.ram[0xD25E - 0xC000] = 0x98;   /* BCD ring counter */
    if (cheat_lives) m.ram[0xD25F - 0xC000] = 0x09;   /* BCD lives left (a death only ends the game when this is 0) */
}
void gg_run_frame(void)
{
    if (menu_open) { menu_draw(); return; }
    emu_frame();
    cheats_apply();
}
int gg_menu_is_open(void) { return menu_open; }
void gg_menu_toggle(void)
{
    menu_open = !menu_open; emer_msg = 0;
    if (menu_open) { memcpy(menu_bg, fb, sizeof fb); gg_audio_clear(); menu_draw(); }
}
/* keys: 0 up, 1 down, 2 left, 3 right, 4 select */
void gg_menu_key(int k)
{
    if (!menu_open) return;
    if (k == 0) menu_sel = (menu_sel + menu_n() - 1) % menu_n();
    else if (k == 1) menu_sel = (menu_sel + 1) % menu_n();
    else {
        int d = k == 2 ? -1 : k == 3 ? 1 : 0;
        switch (menu_id(menu_sel)) {
        case MI_RINGS: cheat_rings = !cheat_rings; break;
        case MI_LIVES: cheat_lives = !cheat_lives; break;
        case MI_INVINC: cheat_invinc = !cheat_invinc; break;
        case MI_TIME: cheat_time = !cheat_time; break;
        case MI_TLOCK: cheat_tlock = !cheat_tlock; break;
        case MI_EMER: m.ram[0xD172 - 0xC000] = 0x1F; emer_msg = 1; break;   /* emerald bit mask: five bits, 0x1F = all (the ending checks for exactly this) */
        case MI_WIDE: opt_widescreen = !opt_widescreen; gg_set_wide(opt_widescreen); break;
        case MI_VSYNC: opt_vsync = !opt_vsync; break;
        case MI_ZONE: { int nz = profile == 2 ? 12 : 15;     /* Labyrinth: 4 zones x 3 acts (zone 5 has no timer data) */
                        if (d) sel_idx = (sel_idx + nz + d) % nz; else sel_idx = (sel_idx + 1) % nz; } break;
        case MI_GO:
            if (profile == 2 && (k == 4 || d)) { zs_stage = (sel_idx / 3) * 5 + sel_idx % 3; zs_pending = 1; menu_open = 0; soft_reset(); break; }
            if (k == 4 || d) { zs_zone = sel_idx / 3; zs_act = sel_idx % 3; zs_emer = m.ram[0xD172 - 0xC000]; zs_pending = 1; m.ram[0xD12F - 0xC000] = 0; menu_open = 0; }
            break;
        }
    }
    if (menu_open) menu_draw();
}
int gg_wide_crop_left(void) { return profile == 1 ? 8 : 0; }   /* Sky Patrol only: its leftmost 8 pixels hold the column that wrapped round (fine-scroll seam).
                                                                Labyrinth's side strips come from the level map, so the full 256 columns are shown. */
const char *gg_game_name(void) { return profile == 2 ? "Sonic Labyrinth - widescreen" : profile ? "Tails' Sky Patrol - widescreen" : "Sonic Blast - widescreen"; }
int gg_menu_vsync(void) { return opt_vsync; }
void gg_reset(void)
{
    memset(&m, 0, sizeof m);
    m.bank1 = 1; m.bank2 = 2;
    cpu.sp = 0xDFF0; cpu.a = cpu.f = 0xFF; cpu.im = 1;
    m.pad = 0xFF;
    vdp.regs[2] = 0xFF; vdp.regs[5] = 0xFF; vdp.regs[10] = 0xFF;
}
static int detect_profile(const u8 *r, u32 size)
{
    static const u8 lab_sig[7] = { 0x21, 0x80, 0xCB, 0xED, 0x4B, 0x46, 0xC0 };   /* Labyrinth column streamer: LD HL,CB80 / LD BC,(C046) */
    if (size == 0x40000 && r[0x7FFC] == 0x68 && r[0x7FFD] == 0x33) return 1;
    if (size == 0x80000 && !memcmp(r + 0x7933, lab_sig, 7) && !memcmp(r + 0x7FF0, "TMR SEGA", 8)) return 2;
    return 0;
}
/* 1 if this ROM is one the built-in engine has a widescreen profile for (Blast is recognised by the frontend's patch table) */
int gg_recognise(const u8 *data, u32 size) { return size <= sizeof rom_ && detect_profile(data, size) != 0; }
static void soft_reset(void)      /* power-cycle the console but keep cartridge RAM (saved records) and the frontend's own state */
{
    static u8 keep[sizeof m.cartram];
    memcpy(keep, m.cartram, sizeof keep);
    gg_reset();
    memcpy(m.cartram, keep, sizeof keep);
    cam_frame = -100; wide_on = 0;
    gg_audio_clear();
}
int gg_load(const u8 *data, u32 size)
{
    if (size > sizeof rom_) return -1;
    memset(rom_, 0xFF, sizeof rom_);
    memcpy(rom_, data, size);
    romsize = size;
    u32 pow = 1; while (pow < size) pow <<= 1;
    rommask = pow - 1;
    for (int i = 0; i < 256; i++) { int c = 0; for (int b = 0; b < 8; b++) c += (i >> b) & 1; partab[i] = (c & 1) ? 0 : FP; }
    if (!logbuf) logbuf = (LogEnt *)malloc(sizeof(LogEnt) * LOGCAP);
    gg_reset();
    zs_pending = 0; menu_open = 0; menu_sel = 0; sel_idx = 0; cheat_invinc = 0; cheat_lives = 0; cheat_time = 0; cheat_tlock = 0;
    profile = detect_profile(rom_, size);
    return 0;
}
void gg_set_pad(u8 mask, int start) { m.pad = (u8)~mask | 0xC0; m.start = start; }
u32 *gg_fb(void) { return fb; }
u8 *gg_vram(void) { return vdp.vram; }
u16 *gg_cram(void) { return vdp.cram; }
u8 *gg_vregs(void) { return vdp.regs; }
u8 *gg_ram(void) { return m.ram; }
u8 *gg_rom(void) { return rom_; }
u32 gg_frame_count(void) { return m.frame; }
int gg_state_size(void) { return (int)sizeof m; }
void gg_save(void *buf) { memcpy(buf, &m, sizeof m); }
void gg_restore(const void *buf) { memcpy(&m, buf, sizeof m); }
void gg_log_enable(int on) { logon = on; }
void gg_log_reset(void) { logn = 0; }
int gg_log_count(void) { return logn; }
void *gg_log_ptr(void) { return logbuf; }
int gg_logent_size(void) { return (int)sizeof(LogEnt); }
void gg_trace(int on) { traceon = on; tracen = 0; if (!tracebuf) tracebuf = (u16 *)malloc(2 * tracecap); }
int gg_trace_count(void) { return tracen; }
u16 *gg_trace_ptr(void) { return tracebuf; }
int gg_pc(void) { return cpu.pc; }
int gg_banks(void) { return m.bank0 | (m.bank1 << 8) | (m.bank2 << 16); }

u32 *gg_ramw(void) { return ramw; }
void gg_ramw_reset(void) { memset(ramw, 0, sizeof ramw); }

int gg_minsp(void) { return minsp; }
void gg_minsp_reset(void) { minsp = 0xFFFF; }

u32 *gg_ramr(void) { return ramr; }
void gg_ramr_reset(void) { memset(ramr, 0, sizeof ramr); }

u16 *gg_ramwpc(void) { return ramwpc; }

void gg_bg_only(int on) { bg_only = on; }

void gg_watch(int pc) { watch_pc = pc; }
int gg_watch_ix(void) { return watch_ix; }

int gg_watch_banks(void) { return watch_b; }

int gg_dump(const char *prefix)
{
    /* F12 in the frontend: save RAM / VRAM / VDP registers / CRAM / engine state for debugging a glitch at the current spot */
    char p[512]; FILE *f; int ok = 1;
    snprintf(p, sizeof p, "%s_ram.bin", prefix);   f = fopen(p, "wb"); if (f) { fwrite(m.ram, 1, sizeof m.ram, f); fclose(f); } else ok = 0;
    snprintf(p, sizeof p, "%s_vram.bin", prefix);  f = fopen(p, "wb"); if (f) { fwrite(vdp.vram, 1, sizeof vdp.vram, f); fclose(f); } else ok = 0;
    snprintf(p, sizeof p, "%s_vregs.bin", prefix); f = fopen(p, "wb"); if (f) { fwrite(vdp.regs, 1, 16, f); fclose(f); } else ok = 0;
    snprintf(p, sizeof p, "%s_cram.bin", prefix);  f = fopen(p, "wb"); if (f) { fwrite(vdp.cram, 1, sizeof vdp.cram, f); fclose(f); } else ok = 0;
    snprintf(p, sizeof p, "%s_state.txt", prefix); f = fopen(p, "w");
    if (f) {
        fprintf(f, "frame=%u banks=%u,%u,%u ramctl=%u def_bank=%u tbl_bank=%u wide_on=%d wideX=%d wideY=%d cam_frame=%d\n",
                m.frame, m.bank0, m.bank1, m.bank2, m.ramctl, def_bank, tbl_bank, wide_on, wide_X, wide_Y, cam_frame);
        fprintf(f, "DC57(x)=%d DC59(y)=%d DC6D(max)=%d DC71(min)=%d DC51(rowtbl)=%d DC4C(defs)=%d D3EC=%d\n",
                ram16(0xDC57), ram16(0xDC59), ram16(0xDC6D), ram16(0xDC71), ram16(0xDC51), ram16(0xDC4C), m.ram[0xD3EC - 0xC000]);
        fclose(f);
    } else ok = 0;
    return ok;
}
void gg_set_wide(int on) { wide_enable = on; }
int gg_wide_on(void) { return wide_on; }
void gg_set_wide_trust(int l, int r) { wide_tl = l; wide_tr = r; }
int gg_audio_read(int16_t *outb, int max)
{
    int n = 0;
    while (n < max && a_tail != a_head) { outb[n++] = abuf[a_tail]; a_tail = (a_tail + 1) & 32767; }
    return n;
}
void gg_audio_clear(void) { a_tail = a_head; }
u8 *gg_cartram(void) { return m.cartram; }
int gg_ramctl(void) { return m.ramctl; }
