// AArch64 emitter for Flame JIT.
#include "flame_emitter.h"
#include <string.h>

enum { // defines a set of possible variants.
    A_XTMP0 = 9, A_XTMP1 = 10, A_XTMP2 = 11,
    A_XSTATE = 19, A_XLOCAL = 27, A_XSP = 28,
    A_XARG = 0, A_XCALL = 16, A_XSCRATCH = 17,
};

static const int fl_reg_a64[] = {
    [FL_RTMP0] = A_XTMP0, [FL_RTMP1] = A_XTMP1,
    [FL_RTMP2] = A_XTMP2, [FL_RSTATE] = A_XSTATE,
    [FL_RSP] = A_XSP, [FL_RLOC] = A_XLOCAL,
    [FL_RARG] = A_XARG, [FL_RCALL] = A_XCALL,
};

static int a_reg(FlReg r) { return fl_reg_a64[r]; }

static void a_emit32(FlameEmitter *e, uint32_t word)
{
    if (!e->ok || e->len + 4 > e->cap) { e->ok = 0; return; }
    e->buf[e->len++] = (uint8_t)word;
    e->buf[e->len++] = (uint8_t)(word >> 8);
    e->buf[e->len++] = (uint8_t)(word >> 16);
    e->buf[e->len++] = (uint8_t)(word >> 24);
}

static void a_mov_imm(FlameEmitter *e, int rd, uint64_t value, int is64)
{
    unsigned chunks = is64 ? 4 : 2;
    unsigned i, first = chunks;
    uint32_t sf = is64 ? 0x80000000u : 0;
    for (i = 0; i < chunks; ++i) {
        uint16_t part = (uint16_t)(value >> (i * 16));
        if (part != 0) { first = i; break; }
    }
    if (first == chunks) first = 0;
    a_emit32(e, sf | 0x52800000u | (first << 21) |
             ((uint32_t)((value >> (first * 16)) & 0xffff) << 5) | (uint32_t)rd);
    for (i = first + 1; i < chunks; ++i) {
        uint16_t part = (uint16_t)(value >> (i * 16));
        if (part)
            a_emit32(e, sf | 0x72800000u | (i << 21) |
                     ((uint32_t)part << 5) | (uint32_t)rd);
    }
}

static void a_addsub_imm(FlameEmitter *e, int rd, int rn, int32_t imm, int sub, int set_flags)
{
    uint32_t base;
    uint32_t magnitude;
    if (imm < 0) { sub = !sub; magnitude = (uint32_t)(-(int64_t)imm); }
    else magnitude = (uint32_t)imm;
    if (magnitude > 4095) {
        a_mov_imm(e, A_XSCRATCH, magnitude, 0);
        if (sub)
            a_emit32(e, (set_flags ? 0x6B00001Fu : 0x4B000000u) |
                     ((uint32_t)A_XSCRATCH << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
        else
            a_emit32(e, (set_flags ? 0x2B00001Fu : 0x0B000000u) |
                     ((uint32_t)A_XSCRATCH << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
        return;
    }
    base = sub ? 0xD1000000u : 0x91000000u;
    if (set_flags) base = sub ? 0xF1000000u : 0xB1000000u;
    a_emit32(e, base | (magnitude << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void a_mem(FlameEmitter *e, int rt, int rn, int32_t disp, int is64, int load, int fp)
{
    uint32_t scaled_base, unscaled_base;
    int scale = is64 ? 8 : 4;
    if (fp) {
        scaled_base = load ? 0xFD400000u : 0xFD000000u;
        unscaled_base = load ? 0xFC400000u : 0xFC000000u;
        scale = 8;
    } else if (is64) {
        scaled_base = load ? 0xF9400000u : 0xF9000000u;
        unscaled_base = load ? 0xF8400000u : 0xF8000000u;
    } else {
        scaled_base = load ? 0xB9400000u : 0xB9000000u;
        unscaled_base = load ? 0xB8400000u : 0xB8000000u;
    }
    if (disp >= 0 && disp % scale == 0 && (uint32_t)(disp / scale) <= 4095) {
        a_emit32(e, scaled_base | ((uint32_t)(disp / scale) << 10) |
                 ((uint32_t)rn << 5) | (uint32_t)rt);
    } else if (disp >= -256 && disp <= 255) {
        a_emit32(e, unscaled_base | (((uint32_t)disp & 0x1ffu) << 12) |
                 ((uint32_t)rn << 5) | (uint32_t)rt);
    } else {
        a_mov_imm(e, A_XSCRATCH, (uint64_t)(int64_t)disp, 1);
        a_emit32(e, 0x8B000000u | ((uint32_t)A_XSCRATCH << 16) |
                 ((uint32_t)rn << 5) | A_XSCRATCH);
        a_emit32(e, scaled_base | ((uint32_t)A_XSCRATCH << 5) | (uint32_t)rt);
    }
}

static int a_cond(FlCond cond)
{
    static const uint8_t map[] = {
        [FL_EQ] = 0x0, [FL_NE] = 0x1, [FL_LT] = 0xB, [FL_GE] = 0xA,
        [FL_LE] = 0xD, [FL_GT] = 0xC, [FL_UB] = 0x3, [FL_UBE] = 0x9,
        [FL_UA] = 0x8, [FL_UAE] = 0x2, [FL_VS] = 0x6, [FL_VC] = 0x7,
    };
    if ((unsigned)cond >= sizeof(map)) return -1;
    return map[cond];
}

void fl_init(FlameEmitter *e, void *buf, size_t cap)
{
    memset(e, 0, sizeof(*e));
    e->buf = (uint8_t *)buf;
    e->cap = cap;
    e->ok = 1;
}

int fl_label(FlameEmitter *e)
{
    if (e->label_count >= FL_MAX_LABELS) { e->ok = 0; return 0; }
    e->labels[e->label_count].bound = 0;
    e->labels[e->label_count].target = e->len;
    return e->label_count++;
}

void fl_bind(FlameEmitter *e, int label)
{
    if (label < 0 || label >= e->label_count) { e->ok = 0; return; }
    e->labels[label].bound = 1;
    e->labels[label].target = e->len;
}

void fl_bind_offset(FlameEmitter *e, int label, size_t target)
{
    if (label < 0 || label >= e->label_count || target > e->cap || (target & 3)) {
        e->ok = 0; return;
    }
    e->labels[label].bound = 1;
    e->labels[label].target = target;
}

static void a_branch(FlameEmitter *e, int label, int cond)
{
    int at;
    if (label < 0 || label >= FL_MAX_LABELS || e->patch_count >= FL_MAX_PATCHES) {
        e->ok = 0; return;
    }
    at = (int)e->len;
    e->patches[e->patch_count].at = e->len;
    e->patches[e->patch_count].label = label;
    e->patches[e->patch_count].cond = cond;
    ++e->patch_count;
    a_emit32(e, cond < 0 ? 0x14000000u : (0x54000000u | (uint32_t)cond));
    (void)at;
}

void fl_jmp(FlameEmitter *e, int label) { a_branch(e, label, -1); }
void fl_jcc(FlameEmitter *e, FlCond cond, int label)
{
    int c = a_cond(cond);
    if (c < 0) { e->ok = 0; return; }
    a_branch(e, label, c);
}

void fl_jcc_overflow(FlameEmitter *e, int label)
{
    int c = a_cond(e->overflow_ne ? FL_NE : FL_VS);
    e->overflow_ne = 0;
    a_branch(e, label, c);
}

void fl_finish(FlameEmitter *e)
{
    int i;
    for (i = 0; i < e->label_count; ++i)
        if (!e->labels[i].bound) { e->ok = 0; return; }
    for (i = 0; i < e->patch_count; ++i) {
        size_t at = e->patches[i].at;
        int label = e->patches[i].label;
        int64_t delta;
        uint32_t word;
        if (label < 0 || label >= e->label_count) { e->ok = 0; return; }
        delta = (int64_t)e->labels[label].target - (int64_t)at;
        if (delta & 3) { e->ok = 0; return; }
        word = (uint32_t)e->buf[at] | ((uint32_t)e->buf[at + 1] << 8) |
               ((uint32_t)e->buf[at + 2] << 16) | ((uint32_t)e->buf[at + 3] << 24);
        if (e->patches[i].cond < 0) {
            int64_t imm = delta / 4;
            if (imm < -(1LL << 25) || imm >= (1LL << 25)) { e->ok = 0; return; }
            word = (word & 0xfc000000u) | ((uint32_t)imm & 0x03ffffffu);
        } else {
            int64_t imm = delta / 4;
            if (imm < -(1LL << 18) || imm >= (1LL << 18)) { e->ok = 0; return; }
            word = (word & ~(0x7ffffu << 5)) | (((uint32_t)imm & 0x7ffffu) << 5);
        }
        e->buf[at] = (uint8_t)word; e->buf[at + 1] = (uint8_t)(word >> 8);
        e->buf[at + 2] = (uint8_t)(word >> 16); e->buf[at + 3] = (uint8_t)(word >> 24);
    }
    __builtin___clear_cache((char *)e->buf, (char *)e->buf + e->len);
}

void fl_mov_rr(FlameEmitter *e, FlReg dst, FlReg src)
{ a_emit32(e, 0xAA0003E0u | ((uint32_t)a_reg(src) << 16) | (uint32_t)a_reg(dst)); }
void fl_mov_ri32(FlameEmitter *e, FlReg dst, int32_t imm)
{ a_mov_imm(e, a_reg(dst), (uint32_t)imm, 0); }
void fl_mov_ri64(FlameEmitter *e, FlReg dst, uint64_t imm)
{ a_mov_imm(e, a_reg(dst), imm, 1); }
void fl_mov32_ri(FlameEmitter *e, FlReg dst, uint32_t imm)
{ a_mov_imm(e, a_reg(dst), imm, 0); }
void fl_mov_rm(FlameEmitter *e, FlReg dst, FlReg base, int32_t disp)
{ a_mem(e, a_reg(dst), a_reg(base), disp, 1, 1, 0); }
void fl_mov_mr(FlameEmitter *e, FlReg base, int32_t disp, FlReg src)
{ a_mem(e, a_reg(src), a_reg(base), disp, 1, 0, 0); }
void fl_mov32_rm(FlameEmitter *e, FlReg dst, FlReg base, int32_t disp)
{ a_mem(e, a_reg(dst), a_reg(base), disp, 0, 1, 0); }
void fl_mov32_mr(FlameEmitter *e, FlReg base, int32_t disp, FlReg src)
{ a_mem(e, a_reg(src), a_reg(base), disp, 0, 0, 0); }
void fl_lea_rm(FlameEmitter *e, FlReg dst, FlReg base, int32_t disp)
{ a_addsub_imm(e, a_reg(dst), a_reg(base), disp, 0, 0); }

void fl_add_rr(FlameEmitter *e, FlReg dst, FlReg src)
{ a_emit32(e, 0x8B000000u | ((uint32_t)a_reg(src) << 16) | ((uint32_t)a_reg(dst) << 5) | (uint32_t)a_reg(dst)); }
void fl_add_ri(FlameEmitter *e, FlReg dst, int32_t imm)
{ a_addsub_imm(e, a_reg(dst), a_reg(dst), imm, 0, 0); }
void fl_sub_ri(FlameEmitter *e, FlReg dst, int32_t imm)
{ a_addsub_imm(e, a_reg(dst), a_reg(dst), imm, 1, 0); }
void fl_add32_rr(FlameEmitter *e, FlReg dst, FlReg src)
{ e->overflow_ne = 0; a_emit32(e, 0x2B000000u | ((uint32_t)a_reg(src) << 16) | ((uint32_t)a_reg(dst) << 5) | (uint32_t)a_reg(dst)); }
void fl_sub32_rr(FlameEmitter *e, FlReg dst, FlReg src)
{ e->overflow_ne = 0; a_emit32(e, 0x6B000000u | ((uint32_t)a_reg(src) << 16) | ((uint32_t)a_reg(dst) << 5) | (uint32_t)a_reg(dst)); }
void fl_mul32_rr(FlameEmitter *e, FlReg dst, FlReg src)
{
    int d = a_reg(dst), s = a_reg(src);
    a_emit32(e, 0x9B207C00u | ((uint32_t)s << 16) | ((uint32_t)d << 5) | A_XSCRATCH);
    a_emit32(e, 0x2A0003E0u | ((uint32_t)A_XSCRATCH << 16) | (uint32_t)d);
    a_emit32(e, 0x93407C00u | ((uint32_t)d << 5) | (uint32_t)d); /* sxtw xD,wD */
    a_emit32(e, 0xEB00001Fu | ((uint32_t)d << 16) | ((uint32_t)A_XSCRATCH << 5));
    e->overflow_ne = 1;
}
void fl_not32(FlameEmitter *e, FlReg dst)
{ a_emit32(e, 0x2A2003E0u | ((uint32_t)a_reg(dst) << 16) | (uint32_t)a_reg(dst)); }
void fl_push(FlameEmitter *e, FlReg r)
{
    int x = a_reg(r), second = r == FL_RSTATE ? 30 : 31;
    a_emit32(e, 0xA9800000u | (0x7eu << 15) | ((uint32_t)second << 10) | (31u << 5) | (uint32_t)x);
}
void fl_pop(FlameEmitter *e, FlReg r)
{
    int x = a_reg(r), second = r == FL_RSTATE ? 30 : 31;
    a_emit32(e, 0xA8C00000u | (2u << 15) | ((uint32_t)second << 10) | (31u << 5) | (uint32_t)x);
}
void fl_inc_mem32(FlameEmitter *e, FlReg ptr)
{
    int p = a_reg(ptr);
    a_mem(e, A_XSCRATCH, p, 0, 0, 1, 0);
    a_emit32(e, 0x11000400u | ((uint32_t)A_XSCRATCH << 5) | A_XSCRATCH);
    a_mem(e, A_XSCRATCH, p, 0, 0, 0, 0);
}
void fl_dec_mem32(FlameEmitter *e, FlReg ptr)
{
    int p = a_reg(ptr);
    a_mem(e, A_XSCRATCH, p, 0, 0, 1, 0);
    a_emit32(e, 0x51000400u | ((uint32_t)A_XSCRATCH << 5) | A_XSCRATCH);
    a_mem(e, A_XSCRATCH, p, 0, 0, 0, 0);
}
void fl_and32_rr(FlameEmitter *e, FlReg d, FlReg s)
{ a_emit32(e, 0x0A000000u | ((uint32_t)a_reg(s) << 16) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d)); }
void fl_or32_rr(FlameEmitter *e, FlReg d, FlReg s)
{ a_emit32(e, 0x2A000000u | ((uint32_t)a_reg(s) << 16) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d)); }
void fl_xor32_rr(FlameEmitter *e, FlReg d, FlReg s)
{ a_emit32(e, 0x4A000000u | ((uint32_t)a_reg(s) << 16) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d)); }
void fl_sar32_cl(FlameEmitter *e, FlReg d)
{ a_emit32(e, 0x1AC02800u | ((uint32_t)A_XTMP1 << 16) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d)); }
void fl_shl32_cl(FlameEmitter *e, FlReg d)
{ a_emit32(e, 0x1AC02000u | ((uint32_t)A_XTMP1 << 16) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d)); }
void fl_shr32_cl(FlameEmitter *e, FlReg d)
{ a_emit32(e, 0x1AC02400u | ((uint32_t)A_XTMP1 << 16) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d)); }
void fl_shl32_ri(FlameEmitter *e, FlReg d, int imm)
{
    int shift = imm & 31;
    a_emit32(e, 0x53000000u | ((uint32_t)(32 - shift) & 31u) << 16 |
             ((uint32_t)(31 - shift) << 10) | ((uint32_t)a_reg(d) << 5) | (uint32_t)a_reg(d));
}
void fl_cmp_rr(FlameEmitter *e, FlReg a, FlReg b)
{ a_emit32(e, 0xEB00001Fu | ((uint32_t)a_reg(b) << 16) | ((uint32_t)a_reg(a) << 5)); }
void fl_cmp_ri(FlameEmitter *e, FlReg a, int32_t imm)
{
    if (imm >= 0 && imm <= 4095)
        a_emit32(e, 0x7100001Fu | ((uint32_t)imm << 10) | ((uint32_t)a_reg(a) << 5));
    else {
        a_mov_imm(e, A_XSCRATCH, (uint32_t)imm, 0);
        a_emit32(e, 0x6B00001Fu | ((uint32_t)A_XSCRATCH << 16) | ((uint32_t)a_reg(a) << 5));
    }
}
void fl_cmp_mem_ri(FlameEmitter *e, FlReg base, int32_t disp, int32_t imm)
{
    a_mem(e, A_XSCRATCH, a_reg(base), disp, 0, 1, 0);
    if (imm >= 0 && imm <= 4095)
        a_emit32(e, 0x7100001Fu | ((uint32_t)imm << 10) | ((uint32_t)A_XSCRATCH << 5));
    else {
        a_mov_imm(e, A_XTMP1, (uint32_t)imm, 0);
        a_emit32(e, 0x6B00001Fu | ((uint32_t)A_XTMP1 << 16) | ((uint32_t)A_XSCRATCH << 5));
    }
}
void fl_cv64_32(FlameEmitter *e, FlReg d, FlReg s)
{ a_emit32(e, 0x93407C00u | ((uint32_t)a_reg(s) << 5) | (uint32_t)a_reg(d)); }

void fl_call(FlameEmitter *e, void *func, FlReg argreg)
{
    fl_mov_ri64(e, FL_RCALL, (uint64_t)(uintptr_t)func);
    if (argreg != FL_RARG) fl_mov_rr(e, FL_RARG, argreg);
    a_emit32(e, 0xD63F0000u | ((uint32_t)A_XCALL << 5)); /* blr x16 */
}
void fl_ret(FlameEmitter *e) { a_emit32(e, 0xD65F03C0u); }

void fl_fmov_rr(FlameEmitter *e, int d, int s)
{ a_emit32(e, 0x1E604000u | ((uint32_t)s << 5) | (uint32_t)d); }
void fl_fload(FlameEmitter *e, int d, FlReg b, int32_t o)
{ a_mem(e, d, a_reg(b), o, 1, 1, 1); }
void fl_fstore(FlameEmitter *e, int d, FlReg b, int32_t o)
{ a_mem(e, d, a_reg(b), o, 1, 0, 1); }
void fl_fadd(FlameEmitter *e, int d, int s)
{ a_emit32(e, 0x1E602800u | ((uint32_t)s << 16) | ((uint32_t)d << 5) | (uint32_t)d); }
void fl_fsub(FlameEmitter *e, int d, int s)
{ a_emit32(e, 0x1E603800u | ((uint32_t)s << 16) | ((uint32_t)d << 5) | (uint32_t)d); }
void fl_fmul(FlameEmitter *e, int d, int s)
{ a_emit32(e, 0x1E600800u | ((uint32_t)s << 16) | ((uint32_t)d << 5) | (uint32_t)d); }
void fl_fdiv(FlameEmitter *e, int d, int s)
{ a_emit32(e, 0x1E601800u | ((uint32_t)s << 16) | ((uint32_t)d << 5) | (uint32_t)d); }
void fl_fcmp(FlameEmitter *e, int a, int b)
{ a_emit32(e, 0x1E602000u | ((uint32_t)b << 16) | ((uint32_t)a << 5)); }
void fl_f2i32(FlameEmitter *e, FlReg d, int s)
{ a_emit32(e, 0x1E780000u | ((uint32_t)s << 5) | (uint32_t)a_reg(d)); }
void fl_i32_2f(FlameEmitter *e, int d, FlReg s)
{ a_emit32(e, 0x1E620000u | ((uint32_t)a_reg(s) << 5) | (uint32_t)d); }
void fl_fmov_ri64(FlameEmitter *e, int d, uint64_t bits)
{ fl_mov_ri64(e, FL_RTMP2, bits); fl_movq_xmm_gp(e, d, FL_RTMP2); }
void fl_movq_xmm_gp(FlameEmitter *e, int d, FlReg s)
{ a_emit32(e, 0x9E670000u | ((uint32_t)a_reg(s) << 5) | (uint32_t)d); }
void fl_movq_gp_xmm(FlameEmitter *e, FlReg d, int s)
{ a_emit32(e, 0x9E660000u | ((uint32_t)s << 5) | (uint32_t)a_reg(d)); }

const char *fl_arch_name(void) { return "aarch64"; }
