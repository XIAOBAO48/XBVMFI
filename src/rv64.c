/*
 * rv64.c — RV64IMAC 解释器 + Sv39 分页 + S 模式陷阱 + SBI v0.1
 *
 * 指令集：RV64I + M + A + C（无浮点）。特权规范 1.10 语义，硬件管理 A/D 位。
 * SBI v0.1（0-8 号调用）由模拟器原生实现，因此无需 BBL/OpenSBI 固件。
 */
#define _POSIX_C_SOURCE 200809L
#include "rv64.h"

#include <poll.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---------------- 基础工具 ---------------- */

RVMachine *g_machine;                 /* 调试用：SIGALRM 探针读取现场 */

static inline uint64_t sext(uint64_t v, int bits) {
    return (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits));
}
static inline uint64_t sext32(uint32_t v) { return (uint64_t)(int64_t)(int32_t)v; }

static inline uint64_t xreg(RV64 *c, int r) { return r == 0 ? 0 : c->x[r]; }
static inline void wreg(RV64 *c, int r, uint64_t v) { if (r != 0) c->x[r] = v; }

static inline int64_t sdiv64(int64_t a, int64_t b) {
    if (b == 0) return -1;
    if (a == INT64_MIN && b == -1) return INT64_MIN;
    return a / b;
}
static inline int64_t srem64(int64_t a, int64_t b) {
    if (b == 0) return a;
    if (a == INT64_MIN && b == -1) return 0;
    return a % b;
}
static inline uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : ~0ULL; }
static inline uint64_t urem64(uint64_t a, uint64_t b) { return b ? a % b : a; }
static inline int32_t sdiv32(int32_t a, int32_t b)
{
    if (b == 0) return -1;
    if (a == INT32_MIN && b == -1) return INT32_MIN;
    return a / b;
}
static inline int32_t srem32(int32_t a, int32_t b)
{
    if (b == 0) return a;
    if (a == INT32_MIN && b == -1) return 0;
    return a % b;
}
static inline uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : ~0u; }
static inline uint32_t urem32(uint32_t a, uint32_t b) { return b ? a % b : a; }

/* ---------------- Sv39 分页 ---------------- */
/* access: 0=取指 1=读 2=写；成功返回 0，否则返回异常原因号 */
static int translate(RVMachine *m, RV64 *c, uint64_t va, int access, uint64_t *pa)
{
    uint64_t mode = c->satp >> 60;
    if (mode == 0) { *pa = va; return 0; }
    if (mode != 8)
        return access == 0 ? 12 : (access == 1 ? 13 : 15);

    uint64_t a = c->satp & 0x00000FFFFFFFFFFFULL;
    for (int i = 2; i >= 0; i--) {
        uint64_t vpn = (va >> (12 + 9 * i)) & 0x1FF;
        uint64_t pte_addr = (a << 12) + vpn * 8;
        uint64_t pte = rv64_load(m, pte_addr, 8);
        if (c->debug)
            fprintf(stderr, "[walk] i=%d vpn=%llx pte_addr=%llx pte=%llx satp=%llx\n",
                    i, (unsigned long long)vpn, (unsigned long long)pte_addr,
                    (unsigned long long)pte, (unsigned long long)c->satp);
        if (!(pte & 1)) goto fault;                     /* V=0 */
        if ((pte & 2) || (pte & 8)) {                   /* 叶子（R 或 X） */
            if (i == 2 && (pte & (0x3FFFFULL << 10))) goto fault; /* 1GB 页 PTE[28:10]=0 */
            if (i == 1 && (pte & (0x1FFULL << 10))) goto fault;   /* 2MB 页 PTE[18:10]=0 */
            uint64_t np = pte | (1 << 6);               /* 硬件置 A */
            if (access == 2) {
                if (!(pte & (1 << 2))) goto fault;      /* W=0 → 写页错误 */
                np |= (1 << 7);                         /* 硬件置 D */
            }
            if (np != pte) rv64_store(m, pte_addr, 8, np);
            int u = (int)((pte >> 4) & 1);
            if (c->priv == 0 && !u) goto fault;
            if (c->priv == 1 && u && !((c->sstatus >> 18) & 1)) goto fault; /* SUM */
            if (access == 0 && !(pte & 8)) goto fault;  /* 无 X */
            if (access == 1 && !(pte & 2) &&
                !((pte & 8) && ((c->sstatus >> 19) & 1))) goto fault;
            if (access == 2 && !(pte & 2)) goto fault;  /* W 无 R */
            if (i == 2)      *pa = ((pte >> 28) & 0x3FFFFFFULL) << 30 | (va & 0x3FFFFFFFULL);
            else if (i == 1) *pa = ((pte >> 19) & 0x7FFFFFFFFULL) << 21 | (va & 0x1FFFFFULL);
            else             *pa = ((pte >> 10) & 0xFFFFFFFFFFFULL) << 12 | (va & 0xFFFULL);
            return 0;
        }
        a = (pte >> 10) & 0x00000FFFFFFFFFFFULL;
    }
fault:
    return access == 0 ? 12 : (access == 1 ? 13 : 15);
}

/* ---------------- 访存（带权限检查） ---------------- */

static int do_load(RVMachine *m, uint64_t addr, int size, uint64_t *out)
{
    RV64 *c = &m->cpu;
    if ((addr & (size - 1)) == 0) {
        uint64_t pa; int rc = translate(m, c, addr, 1, &pa);
        if (rc) return rc;
        if (!rv64_phys_valid(m, pa, size)) return 5;
        *out = rv64_load(m, pa, size);
        return 0;
    }
    uint64_t v = 0;
    for (int i = 0; i < size; i++) {
        uint64_t pa; int rc = translate(m, c, addr + i, 1, &pa);
        if (rc) return rc;
        if (!rv64_phys_valid(m, pa, 1)) return 5;
        v |= (uint64_t)rv64_load(m, pa, 1) << (8 * i);
    }
    *out = v;
    return 0;
}

static int do_store(RVMachine *m, uint64_t addr, int size, uint64_t val)
{
    RV64 *c = &m->cpu;
    c->lr_valid = 0;                       /* 任何普通 store 打断 LR/SC 保留 */
    if ((addr & (size - 1)) == 0) {
        uint64_t pa; int rc = translate(m, c, addr, 2, &pa);
        if (rc) return rc;
        if (!rv64_phys_valid(m, pa, size)) return 7;
        rv64_store(m, pa, size, val);
        return 0;
    }
    for (int i = 0; i < size; i++) {
        uint64_t pa; int rc = translate(m, c, addr + i, 2, &pa);
        if (rc) return rc;
        if (!rv64_phys_valid(m, pa, 1)) return 7;
        rv64_store(m, pa, 1, (val >> (8 * i)) & 0xFF);
    }
    return 0;
}

static int do_fetch(RVMachine *m, uint64_t addr, uint32_t *insn)
{
    RV64 *c = &m->cpu;
    if (addr & 1) return 0;                          /* 指令地址未对齐 */
    uint64_t pa; int rc = translate(m, c, addr, 0, &pa);
    if (rc) return rc;
    if (!rv64_phys_valid(m, pa, 2)) {
        if (c->debug) fprintf(stderr, "[fetch-invalid] va=%llx pa=%llx\n",
                              (unsigned long long)addr, (unsigned long long)pa);
        return 1;
    }
    uint16_t lo = (uint16_t)rv64_load(m, pa, 2);
    if ((lo & 3) != 3) { *insn = lo; return 0; }
    rc = translate(m, c, addr + 2, 0, &pa);
    if (rc) return rc;
    if (!rv64_phys_valid(m, pa, 2)) return 1;
    *insn = lo | ((uint32_t)rv64_load(m, pa, 2) << 16);
    return 0;
}

/* ---------------- 陷阱与中断 ---------------- */

static uint64_t current_sip(RVMachine *m)
{
    RV64 *c = &m->cpu;
    uint64_t sip = c->sip_w & 2;
    if (m->msip) sip |= 2;
    if (m->mtime >= m->mtimecmp && !c->timer_masked) sip |= (1 << 5);
    if (m->plic_pending) sip |= (1 << 9);
    return sip;
}

/* 当前正在执行的指令长度（2/4；0=不在指令执行中，如取指故障或中断）。
 * exec32/exec16 被调用时 c->pc 已经前移，sepc 必须回退一条指令。 */
static int g_insn_len = 0;

static void trap(RVMachine *m, uint64_t cause, uint64_t tval)
{
    RV64 *c = &m->cpu;
    uint64_t code = cause & 0x7FFFFFFFFFFFFFFFULL;
    if (c->priv != 3) {
        c->scause = cause;
        c->sepc = g_insn_len ? c->pc - (uint64_t)g_insn_len : c->pc;
        c->stval = tval;
        uint64_t base = c->stvec & ~3ULL;
        c->pc = base + ((c->stvec & 1) ? (code << 2) : 0);
        uint64_t s = c->sstatus;
        s = (s & ~(1ULL << 1)) | (((s >> 1) & 1) << 5);   /* SIE→SPIE, 清 SIE */
        s = (s & ~(1ULL << 8)) | ((uint64_t)c->priv << 8);/* SPP = 陷入前的特权级 */
        c->sstatus = s;
        c->priv = 1;                                       /* 陷入 S 模式 */
        if (c->debug)
            fprintf(stderr, "[trap S] cause=%llx sepc=%llx tval=%llx -> %llx\n",
                    (unsigned long long)cause, (unsigned long long)c->sepc,
                    (unsigned long long)tval, (unsigned long long)c->pc);
    } else {
        c->mcause = cause;
        c->mepc = g_insn_len ? c->pc - (uint64_t)g_insn_len : c->pc;
        c->mtval = tval;
        uint64_t base = c->mtvec & ~3ULL;
        c->pc = base + ((c->mtvec & 1) ? (code << 2) : 0);
        uint64_t s = c->mstatus;
        s = (s & ~(3ULL << 11)) | ((uint64_t)c->priv << 11);
        s = (s & ~(1ULL << 3)) | (((s >> 3) & 1) << 7);
        s &= ~(1ULL << 3);
        c->mstatus = s;
        c->priv = 3;
    }
}

static void check_irq(RVMachine *m)
{
    RV64 *c = &m->cpu;
    if (c->priv != 1 || !(c->sstatus & (1 << 1))) return;
    uint64_t pend = current_sip(m) & c->sie;
    if (pend & (1 << 9))      trap(m, (1ULL << 63) | 9, 0);
    else if (pend & (1 << 5)) trap(m, (1ULL << 63) | 5, 0);
    else if (pend & (1 << 1)) trap(m, (1ULL << 63) | 1, 0);
}

/* ---------------- SBI v0.1 ---------------- */

static uint64_t sbi_call(RVMachine *m, uint64_t id, uint64_t a0, uint64_t a1)
{
    RV64 *c = &m->cpu;
    (void)a1;
    switch (id) {
    case 0:  m->mtimecmp = a0; c->timer_masked = 0; break;
    case 1:  pvm_out_byte((int)(a0 & 0xFF)); break;             /* SBI console_putchar */
    case 2: {                                                   /* SBI console_getchar */
        int ch = pvm_in_byte();
        return ch < 0 ? (uint64_t)-1 : (uint64_t)ch;
    }
    case 3:  m->msip = 0; c->sip_w &= ~2ULL; break;
    case 4:  break;
    case 5:  break;
    case 6:  break;
    case 7:  break;
    case 8:  m->want_exit = 1; m->exit_code = (int)a0; break;
    default: return (uint64_t)-2;
    }
    return 0;
}

/* ---------------- CSR ---------------- */

#define SSTATUS_MASK ((1ULL<<1) | (1ULL<<5) | (1ULL<<8) | (3ULL<<13) | (3ULL<<15) \
                    | (1ULL<<18) | (1ULL<<19) | (3ULL<<32) | (3ULL<<34))
#define MSTATUS_MASK (SSTATUS_MASK | (1ULL<<3) | (1ULL<<7) | (3ULL<<11) | (1ULL<<17))
#define MIP_MASK     ((1ULL<<1)|(1ULL<<3)|(1ULL<<5)|(1ULL<<7)|(1ULL<<9)|(1ULL<<11))

static int csr_read(RVMachine *m, uint32_t idx, uint64_t *out)
{
    RV64 *c = &m->cpu;
    switch (idx) {
    case 0x001: *out = c->fcsr & 0x1f; return 1;
    case 0x002: *out = (c->fcsr >> 5) & 7; return 1;
    case 0x003: *out = c->fcsr & 0xff; return 1;
    case 0x100: *out = c->sstatus; return 1;
    case 0x104: *out = c->sie; return 1;
    case 0x105: *out = c->stvec; return 1;
    case 0x106: *out = c->scounteren; return 1;
    case 0x140: *out = c->sscratch; return 1;
    case 0x141: *out = c->sepc; return 1;
    case 0x142: *out = c->scause; return 1;
    case 0x143: *out = c->stval; return 1;
    case 0x144: *out = current_sip(m); return 1;
    case 0x180: *out = c->satp; return 1;
    case 0x300: *out = c->mstatus; return 1;
    case 0x301: *out = (2ULL << 62) | (1 << 12) | (1 << 8) | (1 << 2) | (1 << 0); return 1;
    case 0x302: *out = c->medeleg; return 1;
    case 0x303: *out = c->mideleg; return 1;
    case 0x304: *out = c->mie; return 1;
    case 0x305: *out = c->mtvec; return 1;
    case 0x306: *out = c->mcounteren; return 1;
    case 0x340: *out = c->mscratch; return 1;
    case 0x341: *out = c->mepc; return 1;
    case 0x342: *out = c->mcause; return 1;
    case 0x343: *out = c->mtval; return 1;
    case 0x344:
        *out = (c->mip & ~((1ULL<<1)|(1ULL<<5)|(1ULL<<9))) |
               (current_sip(m) & ((1ULL<<1)|(1ULL<<5)|(1ULL<<9)));
        return 1;
    case 0xB00: *out = c->cycle; return 1;
    case 0xB02: *out = c->instret; return 1;
    case 0xC00: *out = c->cycle; return 1;
    case 0xC01: *out = m->mtime; return 1;
    case 0xC02: *out = c->instret; return 1;
    case 0xC80: case 0xC82: *out = 0; return 1;
    case 0xF11: case 0xF12: case 0xF13: case 0xF14: *out = 0; return 1;
    default: return 0;
    }
}

static int csr_write(RVMachine *m, uint32_t idx, uint64_t v)
{
    RV64 *c = &m->cpu;
    switch (idx) {
    case 0x001: c->fcsr = (c->fcsr & ~0x1f) | (v & 0x1f); return 1;
    case 0x002: c->fcsr = (c->fcsr & ~0xe0) | ((v & 7) << 5); return 1;
    case 0x003: c->fcsr = v & 0xff; return 1;
    case 0x100: c->sstatus = v & SSTATUS_MASK; return 1;
    case 0x104: c->sie = v & ((1ULL<<1)|(1ULL<<5)|(1ULL<<9)); return 1;
    case 0x105: c->stvec = v; return 1;
    case 0x106: c->scounteren = v; return 1;
    case 0x140: c->sscratch = v; return 1;
    case 0x141: c->sepc = v; return 1;
    case 0x142: c->scause = v; return 1;
    case 0x143: c->stval = v; return 1;
    case 0x144:
        if (m->mtime >= m->mtimecmp && !(v & (1ULL << 5))) c->timer_masked = 1;
        c->sip_w = v & 2;
        return 1;
    case 0x180: c->satp = v; return 1;
    case 0x300: c->mstatus = v & MSTATUS_MASK; return 1;
    case 0x302: c->medeleg = v; return 1;
    case 0x303: c->mideleg = v; return 1;
    case 0x304: c->mie = v & MIP_MASK; return 1;
    case 0x305: c->mtvec = v; return 1;
    case 0x306: c->mcounteren = v; return 1;
    case 0x340: c->mscratch = v; return 1;
    case 0x341: c->mepc = v; return 1;
    case 0x342: c->mcause = v; return 1;
    case 0x343: c->mtval = v; return 1;
    case 0x344: c->mip = v & MIP_MASK; return 1;
    default: return 0;
    }
}


/* ---------------- 浮点（F/D 最小实现，算术用宿主 double） ---------------- */
static inline float  b2s(uint64_t v) { union { uint32_t u; float f; } t; t.u = (uint32_t)v; return t.f; }
static inline uint64_t s2b(float f) { union { uint32_t u; float f; } t; t.f = f; return 0xFFFFFFFF00000000ULL | t.u; }
static inline double b2d(uint64_t v) { union { uint64_t u; double d; } t; t.u = v; return t.d; }
static inline uint64_t d2b(double d) { union { uint64_t u; double d; } t; t.d = d; return t.u; }

/* 浮点→整数，按规范做饱和与 NaN 处理 */
static uint64_t fp_to_int(double d, int w, int uns)
{
    if (d != d)            return uns ? (w ? 0xFFFFFFFFULL : ~0ULL)
                                      : (w ? 0x7FFFFFFFULL : 0x7FFFFFFFFFFFFFFFULL);
    if (w) {
        if (uns) { if (d <= 0) return 0; if (d >= 4294967295.0) return 0xFFFFFFFFULL;
                   return (uint64_t)(uint32_t)(int64_t)d; }
        if (d <= -2147483648.0) return (uint64_t)(int64_t)INT32_MIN;
        if (d >= 2147483647.0)  return (uint64_t)(int64_t)INT32_MAX;
        return (uint64_t)(int64_t)(int32_t)d;
    }
    if (uns) { if (d <= 0) return 0; if (d >= 18446744073709551615.0) return ~0ULL; return (uint64_t)d; }
    if (d <= -9223372036854775808.0) return 0x8000000000000000ULL;
    if (d >= 9223372036854775807.0)  return 0x7FFFFFFFFFFFFFFFULL;
    return (uint64_t)(int64_t)d;
}

static uint64_t fp_class(double d)
{
    uint64_t b = d2b(d), man = b & ((1ULL << 52) - 1);
    int sign = (int)(b >> 63), ex = (int)((b >> 52) & 0x7ff);
    if (ex == 0x7ff) return man ? (1ULL << 9) : (1ULL << (sign ? 0 : 7));
    if (ex == 0)     return 1ULL << (sign ? (man ? 2 : 3) : (man ? 5 : 4));
    return 1ULL << (sign ? 1 : 6);
}

/* 返回 1=已执行 0=非法；访存异常内部走 trap() */
static int do_fp(RVMachine *m, uint64_t insn)
{
    RV64 *c = &m->cpu;
    uint32_t op  = (uint32_t)(insn & 0x7f);
    uint32_t rd  = (uint32_t)(insn >> 7) & 31;
    uint32_t f3  = (uint32_t)(insn >> 12) & 7;
    uint32_t rs1 = (uint32_t)(insn >> 15) & 31;
    uint32_t rs2 = (uint32_t)(insn >> 20) & 31;
    uint64_t addr;

    if (op == 0x07) {                                          /* FLW / FLD */
        int sz = (f3 == 3) ? 8 : 4, rc;
        uint64_t v;
        if (f3 != 2 && f3 != 3) return 0;
        addr = c->x[rs1] + sext(insn >> 20, 12);
        rc = do_load(m, addr, sz, &v);
        if (rc) { trap(m, rc, addr); return 1; }
        c->f[rd] = (sz == 8) ? v : (0xFFFFFFFF00000000ULL | (uint32_t)v);
        return 1;
    }
    if (op == 0x27) {                                          /* FSW / FSD */
        int sz = (f3 == 3) ? 8 : 4, rc;
        if (f3 != 2 && f3 != 3) return 0;
        addr = c->x[rs1] + sext(((insn >> 25) << 5) | ((insn >> 7) & 0x1f), 12);
        rc = do_store(m, addr, sz, c->f[rs2]);
        if (rc) { trap(m, rc, addr); return 1; }
        return 1;
    }
    if (op == 0x43 || op == 0x47 || op == 0x4b || op == 0x4f) { /* FMADD 族 */
        uint32_t rs3 = (uint32_t)(insn >> 27) & 31;
        int dbl = ((insn >> 25) & 3) == 1;
        double a = dbl ? b2d(c->f[rs1]) : (double)b2s(c->f[rs1]);
        double b = dbl ? b2d(c->f[rs2]) : (double)b2s(c->f[rs2]);
        double e = dbl ? b2d(c->f[rs3]) : (double)b2s(c->f[rs3]);
        double r = a * b;
        if (op == 0x43)      r =  r + e;
        else if (op == 0x47) r =  r - e;
        else if (op == 0x4b) r = -r + e;
        else                 r = -r - e;
        c->f[rd] = dbl ? d2b(r) : s2b((float)r);
        return 1;
    }
    if (op != 0x53) return 0;

    {
        uint32_t f7 = (uint32_t)(insn >> 25);
        float  as = b2s(c->f[rs1]), bs = b2s(c->f[rs2]);
        double ad = b2d(c->f[rs1]), bd = b2d(c->f[rs2]);
        switch (f7) {
        case 0x00: c->f[rd] = s2b(as + bs); return 1;
        case 0x01: c->f[rd] = d2b(ad + bd); return 1;
        case 0x04: c->f[rd] = s2b(as - bs); return 1;
        case 0x05: c->f[rd] = d2b(ad - bd); return 1;
        case 0x08: c->f[rd] = s2b(as * bs); return 1;
        case 0x09: c->f[rd] = d2b(ad * bd); return 1;
        case 0x0c: c->f[rd] = s2b(as / bs); return 1;
        case 0x0d: c->f[rd] = d2b(ad / bd); return 1;
        case 0x2c: c->f[rd] = s2b(sqrtf(as)); return 1;
        case 0x2d: c->f[rd] = d2b(sqrt(ad)); return 1;
        case 0x10: case 0x11: {                                /* FSGNJ / N / X */
            int dbl = (f7 == 0x11);
            uint64_t sb = c->f[rs2], ab = c->f[rs1], r;
            if (!dbl) { sb &= 0xffffffffULL; ab &= 0xffffffffULL; }
            if (f3 == 0)      r = (ab & ~(1ULL << 63)) | (sb & (1ULL << 63));
            else if (f3 == 1) r = (ab & ~(1ULL << 63)) | (~sb & (1ULL << 63));
            else if (f3 == 2) r = ab ^ (sb & (1ULL << 63));
            else return 0;
            c->f[rd] = dbl ? r : (0xFFFFFFFF00000000ULL | (uint32_t)r);
            return 1;
        }
        case 0x14: case 0x15: {                                /* FMIN / FMAX */
            int dbl = (f7 == 0x15);
            double x = dbl ? ad : (double)as, y = dbl ? bd : (double)bs, r;
            if (f3 > 1) return 0;
            if (x != x) r = y;
            else if (y != y) r = x;
            else r = (f3 == 0) ? (x < y ? x : y) : (x > y ? x : y);
            c->f[rd] = dbl ? d2b(r) : s2b((float)r);
            return 1;
        }
        case 0x20: c->f[rd] = s2b((float)ad); return 1;          /* FCVT.S.D */
        case 0x21: c->f[rd] = d2b((double)as); return 1;         /* FCVT.D.S */
        case 0x50: case 0x51: {                                 /* FEQ / FLT / FLE */
            int dbl = (f7 == 0x51), r;
            double x = dbl ? ad : (double)as, y = dbl ? bd : (double)bs;
            if (f3 == 0)      r = (x <= y);
            else if (f3 == 1) r = (x <  y);
            else if (f3 == 2) r = (x == y);
            else return 0;
            wreg(c, (int)rd, (uint64_t)r);
            return 1;
        }
        case 0x60: case 0x61: {                                 /* FCVT.W/WU.[SD] */
            int dbl = (f7 == 0x61);
            wreg(c, (int)rd, fp_to_int(dbl ? ad : (double)as, 1, rs2 == 1));
            return 1;
        }
        case 0x68: case 0x69: {                                 /* FCVT.[SD].W/WU */
            int dbl = (f7 == 0x69);
            uint64_t iv = c->x[rs1];
            double x = (rs2 == 1) ? (double)(uint32_t)iv : (double)(int32_t)iv;
            c->f[rd] = dbl ? d2b(x) : s2b((float)x);
            return 1;
        }
        case 0x70: case 0x71: {                                 /* FMV.X.[WD] / FCLASS */
            int dbl = (f7 == 0x71);
            if (f3 == 0) { wreg(c, (int)rd, dbl ? c->f[rs1]
                              : (uint64_t)(int64_t)(int32_t)(uint32_t)c->f[rs1]); return 1; }
            if (f3 == 1) { wreg(c, (int)rd, fp_class(dbl ? ad : (double)as)); return 1; }
            return 0;
        }
        case 0x78: case 0x79: {                                 /* FMV.[WD].X */
            int dbl = (f7 == 0x79);
            uint64_t iv = c->x[rs1];
            c->f[rd] = dbl ? iv : (0xFFFFFFFF00000000ULL | (uint32_t)iv);
            return 1;
        }
        default: return 0;
        }
    }
}

/* ---------------- 32 位指令 ---------------- */

static int exec32(RVMachine *m, uint32_t insn)
{
    RV64 *c = &m->cpu;
    uint32_t opcode = insn & 0x7F;
    uint32_t rd = (insn >> 7) & 31;
    uint32_t funct3 = (insn >> 12) & 7;
    uint32_t rs1 = (insn >> 15) & 31;
    uint32_t rs2 = (insn >> 20) & 31;
    uint32_t funct7 = insn >> 25;
    uint64_t imm_i = sext(insn >> 20, 12);
    uint64_t imm_s = sext(((insn >> 25) << 5) | ((insn >> 7) & 0x1F), 12);
    uint64_t imm_b = sext(((insn >> 31) << 12) | (((insn >> 7) & 1) << 11) |
                          (((insn >> 25) & 0x3F) << 5) | (((insn >> 8) & 0xF) << 1), 13);
    uint64_t imm_u = sext(insn & 0xFFFFF000ULL, 32);
    uint64_t imm_j = sext(((insn >> 31) << 20) | (((insn >> 12) & 0xFF) << 12) |
                          (((insn >> 20) & 1) << 11) | (((insn >> 21) & 0x3FF) << 1), 21);
    uint64_t rs1v = xreg(c, rs1), rs2v = xreg(c, rs2);
    uint64_t r;

    switch (opcode) {
    case 0x37: wreg(c, rd, imm_u); return 1;                       /* LUI */
    case 0x17: wreg(c, rd, c->pc - 4 + imm_u); return 1;           /* AUIPC */
    case 0x6F: wreg(c, rd, c->pc); c->pc = c->pc - 4 + imm_j; return 1; /* JAL */
    case 0x67: {
        if (funct3 != 0) return 0;
        uint64_t t = (rs1v + imm_i) & ~1ULL;
        wreg(c, rd, c->pc);
        c->pc = t;
        return 1;
    }
    case 0x63: {
        int take;
        switch (funct3) {
        case 0: take = rs1v == rs2v; break;
        case 1: take = rs1v != rs2v; break;
        case 4: take = (int64_t)rs1v < (int64_t)rs2v; break;
        case 5: take = (int64_t)rs1v >= (int64_t)rs2v; break;
        case 6: take = rs1v < rs2v; break;
        case 7: take = rs1v >= rs2v; break;
        default: return 0;
        }
        if (take) c->pc = c->pc - 4 + imm_b;
        return 1;
    }
    case 0x03: {
        int sz = (funct3 == 3) ? 8 : (funct3 == 2 || funct3 == 6) ? 4 : (funct3 == 1 || funct3 == 5) ? 2 : 1;
        uint64_t v; int rc = do_load(m, rs1v + imm_i, sz, &v);
        if (rc) { trap(m, rc, rs1v + imm_i); return 1; }
        switch (funct3) {
        case 0: v = sext(v, 8); break;
        case 1: v = sext(v, 16); break;
        case 2: v = sext32((uint32_t)v); break;
        default: break;
        }
        wreg(c, rd, v);
        return 1;
    }
    case 0x23: {
        int sz = funct3 == 3 ? 8 : funct3 == 2 ? 4 : funct3 == 1 ? 2 : 1;
        int rc = do_store(m, rs1v + imm_s, sz, rs2v);
        if (rc) { trap(m, rc, rs1v + imm_s); return 1; }
        return 1;
    }
    case 0x13: {
        switch (funct3) {
        case 0: r = rs1v + imm_i; break;
        case 2: r = ((int64_t)rs1v < (int64_t)imm_i) ? 1 : 0; break;
        case 3: r = rs1v < imm_i ? 1 : 0; break;
        case 4: r = rs1v ^ imm_i; break;
        case 6: r = rs1v | imm_i; break;
        case 7: r = rs1v & imm_i; break;
        case 1: r = rs1v << (imm_i & 63); break;
        case 5: r = (imm_i & 0x400) ? (uint64_t)((int64_t)rs1v >> (imm_i & 63))
                                    : rs1v >> (imm_i & 63); break;
        default: return 0;
        }
        wreg(c, rd, r);
        return 1;
    }
    case 0x33: {
        if (funct7 == 1) {
            switch (funct3) {
            case 0: r = (uint64_t)((int64_t)rs1v * (int64_t)rs2v); break;
            case 1: r = (uint64_t)((unsigned __int128)((__int128)(int64_t)rs1v * (int64_t)rs2v) >> 64); break;
            case 2: r = (uint64_t)((unsigned __int128)((__int128)(int64_t)rs1v * (uint64_t)rs2v) >> 64); break;
            case 3: r = (uint64_t)(((unsigned __int128)rs1v * rs2v) >> 64); break;
            case 4: r = (uint64_t)sdiv64((int64_t)rs1v, (int64_t)rs2v); break;
            case 5: r = udiv64(rs1v, rs2v); break;
            case 6: r = (uint64_t)srem64((int64_t)rs1v, (int64_t)rs2v); break;
            case 7: r = urem64(rs1v, rs2v); break;
            default: return 0;
            }
            wreg(c, rd, r);
            return 1;
        }
        switch (funct3) {
        case 0: r = (funct7 == 0x20) ? rs1v - rs2v : rs1v + rs2v; break;
        case 1: r = rs1v << (rs2v & 63); break;
        case 2: r = ((int64_t)rs1v < (int64_t)rs2v) ? 1 : 0; break;
        case 3: r = rs1v < rs2v ? 1 : 0; break;
        case 4: r = rs1v ^ rs2v; break;
        case 5: r = (funct7 == 0x20) ? (uint64_t)((int64_t)rs1v >> (rs2v & 63))
                                     : rs1v >> (rs2v & 63); break;
        case 6: r = rs1v | rs2v; break;
        case 7: r = rs1v & rs2v; break;
        default: return 0;
        }
        wreg(c, rd, r);
        return 1;
    }
    case 0x1B: {
        uint32_t s = (uint32_t)rs1v;
        switch (funct3) {
        case 0: r = sext32(s + (uint32_t)imm_i); break;
        case 1: r = sext32(s << (imm_i & 31)); break;
        case 5: r = (imm_i & 0x400) ? sext32((uint32_t)((int32_t)s >> (imm_i & 31)))
                                    : sext32(s >> (imm_i & 31)); break;
        default: return 0;
        }
        wreg(c, rd, r);
        return 1;
    }
    case 0x3B: {
        uint32_t a = (uint32_t)rs1v, b = (uint32_t)rs2v;
        if (funct7 == 0x01) {                                  /* M 扩展 W 系列 */
            switch (funct3) {
            case 0: r = sext32(a * b); break;                   /* MULW */
            case 4: r = sext32((uint32_t)sdiv32((int32_t)a, (int32_t)b)); break;  /* DIVW */
            case 5: r = sext32(udiv32(a, b)); break;            /* DIVUW */
            case 6: r = sext32((uint32_t)srem32((int32_t)a, (int32_t)b)); break;  /* REMW */
            case 7: r = sext32(urem32(a, b)); break;            /* REMUW */
            default: return 0;
            }
            wreg(c, rd, r);
            return 1;
        }
        switch (funct3) {
        case 0: r = sext32((funct7 == 0x20) ? a - b : a + b); break;
        case 1: r = sext32(a << (b & 31)); break;
        case 5: r = (funct7 == 0x20) ? sext32((uint32_t)((int32_t)a >> (b & 31)))
                                     : sext32(a >> (b & 31)); break;
        default: return 0;
        }
        wreg(c, rd, r);
        return 1;
    }
    case 0x0F: return 1;                                           /* FENCE */
    case 0x2F: {
        uint32_t funct5 = insn >> 27;
        if (funct3 != 2 && funct3 != 3) return 0;
        int is64 = funct3 == 3;
        int size = is64 ? 8 : 4;
        uint64_t addr = rs1v;
        if (addr & (size - 1)) { trap(m, 6, addr); return 1; }
        uint64_t pa; int rc = translate(m, c, addr, 2, &pa);
        if (rc) { trap(m, rc, addr); return 1; }
        if (!rv64_phys_valid(m, pa, size)) { trap(m, 7, addr); return 1; }
        if (funct5 == 2) {
            uint64_t v = rv64_load(m, pa, size);
            c->lr_valid = 1; c->lr_addr = addr; c->lr_size = size;
            wreg(c, rd, is64 ? v : sext32((uint32_t)v));
            return 1;
        }
        if (funct5 == 3) {
            if (c->lr_valid && c->lr_addr == addr && c->lr_size == size) {
                rv64_store(m, pa, size, rs2v);
                c->lr_valid = 0;
                wreg(c, rd, 0);
            } else {
                wreg(c, rd, 1);
            }
            return 1;
        }
        uint64_t v = rv64_load(m, pa, size);
        uint64_t old = is64 ? v : sext32((uint32_t)v);
        uint64_t op2 = is64 ? rs2v : (uint32_t)rs2v;
        switch (funct5) {
        case 0:  r = old + op2; break;
        case 1:  r = op2; break;
        case 4:  r = old ^ op2; break;
        case 8:  r = old | op2; break;
        case 12: r = old & op2; break;
        case 16: r = ((int64_t)old < (int64_t)op2) ? old : op2; break;
        case 20: r = ((int64_t)old > (int64_t)op2) ? old : op2; break;
        case 24: r = old < op2 ? old : op2; break;
        case 28: r = old > op2 ? old : op2; break;
        default: return 0;
        }
        if (!is64) r = sext32((uint32_t)r);
        c->lr_valid = 0;
        rv64_store(m, pa, size, r);
        wreg(c, rd, old);
        return 1;
    }
    case 0x73: {
        if (funct3 == 0) {
            switch (imm_i) {
            case 0:
                if (c->priv == 1 && c->x[17] <= 8) {
                    c->x[10] = sbi_call(m, c->x[17], c->x[10], c->x[11]);
                    return 1;
                }
                trap(m, 8 + (uint64_t)c->priv, c->pc - 4);
                return 1;
            case 1:  trap(m, 3, c->pc - 4); return 1;
            case 0x120: return 1;                              /* sfence.vma（无 TLB，no-op） */
            case 0x102: {
                if (c->priv == 0) { trap(m, 2, c->pc - 4); return 1; }
                c->pc = c->sepc;
                uint64_t s = c->sstatus;
                s = (s & ~(1ULL << 1)) | (((s >> 5) & 1) << 1);
                s |= (1ULL << 5);
                c->priv = (int)((s >> 8) & 1);
                s &= ~(1ULL << 8);
                c->sstatus = s;
                return 1;
            }
            case 0x302: {
                if (c->priv != 3) { trap(m, 2, c->pc - 4); return 1; }
                c->pc = c->mepc;
                uint64_t s = c->mstatus;
                s = (s & ~(1ULL << 3)) | (((s >> 7) & 1) << 3);
                s |= (1ULL << 7);
                c->priv = (int)((s >> 11) & 3);
                s &= ~(3ULL << 11);
                c->mstatus = s;
                return 1;
            }
            case 0x105: return 1;
            default: return 0;
            }
        }
        if (funct3 >= 1 && funct3 <= 3) {
            uint64_t cur, nv;
            if (!csr_read(m, insn >> 20, &cur)) return 0;
            if (funct3 == 1) nv = rs1v;
            else if (rs1 == 0) { wreg(c, rd, cur); return 1; }   /* rs1=x0: 纯读，不写回（只读 CSR 合法） */
            else nv = (funct3 == 2) ? (cur | rs1v) : (cur & ~rs1v);
            if (!csr_write(m, insn >> 20, nv)) return 0;
            wreg(c, rd, cur);
            return 1;
        }
        if (funct3 >= 5 && funct3 <= 7) {
            uint64_t cur, nv;
            if (!csr_read(m, insn >> 20, &cur)) return 0;
            if (funct3 == 5) nv = rs1;
            else if (rs1 == 0) { wreg(c, rd, cur); return 1; }   /* uimm=0: 纯读（CSRR / rdtime 等） */
            else nv = (funct3 == 6) ? (cur | rs1) : (cur & ~rs1);
            if (!csr_write(m, insn >> 20, nv)) return 0;
            wreg(c, rd, cur);
            return 1;
        }
        return 0;
    }
    case 0x07: case 0x27: case 0x43: case 0x47: case 0x4B: case 0x4F: case 0x53:
        return do_fp(m, (uint64_t)insn);                            /* F/D 扩展 */
    default:
        return 0;
    }
}

/* ---------------- 16 位压缩指令 ---------------- */

static int exec16_q1(RVMachine *m, uint16_t insn);

static int exec16(RVMachine *m, uint16_t insn)
{
    RV64 *c = &m->cpu;
    uint64_t v, imm;
    int rc, rd, rs2;

    switch (insn & 3) {
    default: return 0;
    case 0: {                                                  /* 象限 0 */
        switch ((insn >> 13) & 7) {                            /* funct3 = bits[15:13] */
        case 0:                                                /* C.ADDI4SPN */
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 7) & 0xF) << 6 | ((insn >> 6) & 1) << 2 |
                  ((insn >> 5) & 1) << 3;
            if (imm == 0) return 0;
            wreg(c, 8 + ((insn >> 2) & 7), xreg(c, 2) + imm);
            return 1;
        case 2:                                                /* C.LW */
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 10) & 1) << 3 | ((insn >> 6) & 1) << 2 |
                  ((insn >> 5) & 1) << 6;
            rc = do_load(m, xreg(c, 8 + ((insn >> 7) & 7)) + imm, 4, &v);
            if (rc) { trap(m, rc, xreg(c, 8 + ((insn >> 7) & 7)) + imm); return 1; }
            wreg(c, 8 + ((insn >> 2) & 7), sext32((uint32_t)v));
            return 1;
        case 3:                                                /* C.LD */
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 10) & 1) << 3 | ((insn >> 5) & 3) << 6;
            rc = do_load(m, xreg(c, 8 + ((insn >> 7) & 7)) + imm, 8, &v);
            if (rc) { trap(m, rc, xreg(c, 8 + ((insn >> 7) & 7)) + imm); return 1; }
            wreg(c, 8 + ((insn >> 2) & 7), v);
            return 1;
        case 6:                                                /* C.SW */
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 10) & 1) << 3 | ((insn >> 6) & 1) << 2 |
                  ((insn >> 5) & 1) << 6;
            rc = do_store(m, xreg(c, 8 + ((insn >> 7) & 7)) + imm, 4,
                          xreg(c, 8 + ((insn >> 2) & 7)));
            if (rc) { trap(m, rc, xreg(c, 8 + ((insn >> 7) & 7)) + imm); return 1; }
            return 1;
        case 7:                                                /* C.SD */
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 10) & 1) << 3 | ((insn >> 5) & 3) << 6;
            rc = do_store(m, xreg(c, 8 + ((insn >> 7) & 7)) + imm, 8,
                          xreg(c, 8 + ((insn >> 2) & 7)));
            if (rc) { trap(m, rc, xreg(c, 8 + ((insn >> 7) & 7)) + imm); return 1; }
            return 1;
        case 1: {                                              /* C.FLD */
            imm = ((insn >> 10) & 7) << 3 | ((insn >> 5) & 3) << 6;
            uint64_t a = xreg(c, 8 + ((insn >> 7) & 7)) + imm;
            rc = do_load(m, a, 8, &v);
            if (rc) { trap(m, rc, a); return 1; }
            c->f[8 + ((insn >> 2) & 7)] = v;
            return 1;
        }
        case 5: {                                              /* C.FSD */
            imm = ((insn >> 10) & 7) << 3 | ((insn >> 5) & 3) << 6;
            uint64_t a = xreg(c, 8 + ((insn >> 7) & 7)) + imm;
            rc = do_store(m, a, 8, c->f[8 + ((insn >> 2) & 7)]);
            if (rc) { trap(m, rc, a); return 1; }
            return 1;
        }
        default: return 0;                                     /* 保留 */
        }
    }
    case 1: {                                                  /* 象限 1 */
        switch ((insn >> 13) & 7) {
        case 0: {                                              /* C.NOP / C.ADDI */
            rd = (insn >> 7) & 31;
            imm = sext(((insn >> 2) & 0x1F) | ((insn >> 7) & 0x20), 6);
            if (rd == 0) return 1;                             /* NOP/HINT */
            wreg(c, rd, xreg(c, rd) + imm);
            return 1;
        }
        case 1: {                                              /* C.JAL(RV32) / C.ADDIW(RV64) */
            rd = (insn >> 7) & 31;
            if (rd == 0) return 1;                             /* HINT */
            imm = sext(((insn >> 2) & 0x1F) | ((insn >> 7) & 0x20), 6);
            wreg(c, rd, sext32((uint32_t)(xreg(c, rd) + imm)));
            return 1;
        }
        case 2: {                                              /* C.LI */
            rd = (insn >> 7) & 31;
            if (rd == 0) return 1;                             /* HINT */
            wreg(c, rd, sext(((insn >> 2) & 0x1F) | ((insn >> 7) & 0x20), 6));
            return 1;
        }
        case 3: {                                              /* C.ADDI16SP / C.LUI */
            rd = (insn >> 7) & 31;
            if (rd == 2) {
                imm = ((insn >> 12) & 1) << 9 | ((insn >> 6) & 1) << 4 |
                      ((insn >> 5) & 1) << 6 | ((insn >> 3) & 3) << 7 |
                      ((insn >> 2) & 1) << 5;
                if (imm == 0) return 0;
                wreg(c, 2, xreg(c, 2) + sext(imm, 10));
                return 1;
            }
            if (rd == 0) return 1;                             /* HINT */
            imm = sext(((insn >> 2) & 0x1F) | ((insn >> 7) & 0x20), 6);
            if (imm == 0) return 0;
            wreg(c, rd, imm << 12);
            return 1;
        }
        case 4:                                                /* SRLI/SRAI/ANDI/SUB.. + JR/MV */
            return exec16_q1(m, insn);
        case 5: {                                              /* C.J */
            imm = ((insn >> 12) & 1) << 11 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 9) & 3) << 8 | ((insn >> 8) & 1) << 10 |
                  ((insn >> 7) & 1) << 6 | ((insn >> 6) & 1) << 7 |
                  ((insn >> 3) & 7) << 1 | ((insn >> 2) & 1) << 5;
            c->pc = c->pc - 2 + sext(imm, 12);
            return 1;
        }
        case 6: case 7: {                                      /* C.BEQZ / C.BNEZ */
            int take = (((insn >> 13) & 7) == 6) ? (xreg(c, 8 + ((insn >> 7) & 7)) == 0)
                                                 : (xreg(c, 8 + ((insn >> 7) & 7)) != 0);
            if (!take) return 1;
            imm = ((insn >> 12) & 1) << 8 | ((insn >> 11) & 1) << 4 |
                  ((insn >> 10) & 1) << 3 | ((insn >> 6) & 1) << 7 |
                  ((insn >> 5) & 1) << 6 | ((insn >> 4) & 1) << 2 |
                  ((insn >> 3) & 1) << 1 | ((insn >> 2) & 1) << 5;
            c->pc = c->pc - 2 + sext(imm, 9);
            return 1;
        }
        }
        return 0;
    }
    case 2: {                                                  /* 象限 2 */
        switch ((insn >> 13) & 7) {
        case 0: {                                              /* C.SLLI */
            rd = (insn >> 7) & 31;
            if (rd == 0) return 1;                             /* HINT */
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 2) & 0x1F);
            if (imm == 0) return 0;
            wreg(c, rd, xreg(c, rd) << imm);
            return 1;
        }
        case 2: {                                              /* C.LWSP */
            rd = (insn >> 7) & 31;
            if (rd == 0) return 0;
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 4) & 7) << 2 |
                  ((insn >> 2) & 3) << 6;
            rc = do_load(m, xreg(c, 2) + imm, 4, &v);
            if (rc) { trap(m, rc, xreg(c, 2) + imm); return 1; }
            wreg(c, rd, sext32((uint32_t)v));
            return 1;
        }
        case 3: {                                              /* C.LDSP(RV64) */
            rd = (insn >> 7) & 31;
            if (rd == 0) return 0;
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 5) & 3) << 3 |
                  ((insn >> 2) & 7) << 6;
            rc = do_load(m, xreg(c, 2) + imm, 8, &v);
            if (rc) { trap(m, rc, xreg(c, 2) + imm); return 1; }
            wreg(c, rd, v);
            return 1;
        }
        case 4: {                                              /* JR/MV/EBREAK/JALR/ADD */
            rd = (insn >> 7) & 31; rs2 = (insn >> 2) & 31;
            if (!(insn & (1 << 12))) {                         /* bit12=0 组 */
                if (rs2 == 0) {                                /* C.JR */
                    if (rd == 0) return 0;
                    c->pc = xreg(c, rd) & ~1ULL;
                    return 1;
                }
                if (rd == 0) return 0;                         /* HINT */
                wreg(c, rd, xreg(c, rs2));                     /* C.MV */
                return 1;
            }
            if (rs2 == 0) {
                if (rd == 0) { trap(m, 3, c->pc - 2); return 1; }  /* EBREAK */
                uint64_t t = xreg(c, rd) & ~1ULL;                  /* C.JALR rs1=rd(非0) */
                wreg(c, 1, c->pc);
                c->pc = t;
                return 1;
            }
            if (rd == 0) return 0;
            wreg(c, rd, xreg(c, rd) + xreg(c, rs2));          /* C.ADD */
            return 1;
        }
        case 6: {                                              /* C.SWSP */
            rs2 = (insn >> 2) & 31;
            imm = ((insn >> 9) & 0xF) << 2 | ((insn >> 7) & 3) << 6;
            rc = do_store(m, xreg(c, 2) + imm, 4, xreg(c, rs2));
            if (rc) { trap(m, rc, xreg(c, 2) + imm); return 1; }
            return 1;
        }
        case 7: {                                              /* C.SDSP(RV64) */
            rs2 = (insn >> 2) & 31;
            imm = ((insn >> 10) & 7) << 3 | ((insn >> 7) & 7) << 6;
            rc = do_store(m, xreg(c, 2) + imm, 8, xreg(c, rs2));
            if (rc) { trap(m, rc, xreg(c, 2) + imm); return 1; }
            return 1;
        }
        case 1: {                                              /* C.FLDSP */
            rd = (insn >> 7) & 31;
            imm = ((insn >> 12) & 1) << 5 | ((insn >> 5) & 3) << 3 | ((insn >> 2) & 7) << 6;
            uint64_t a = xreg(c, 2) + imm;
            rc = do_load(m, a, 8, &v);
            if (rc) { trap(m, rc, a); return 1; }
            c->f[rd] = v;
            return 1;
        }
        case 5: {                                              /* C.FSDSP */
            rs2 = (insn >> 2) & 31;
            imm = ((insn >> 10) & 7) << 3 | ((insn >> 7) & 7) << 6;
            uint64_t a = xreg(c, 2) + imm;
            rc = do_store(m, a, 8, c->f[rs2]);
            if (rc) { trap(m, rc, a); return 1; }
            return 1;
        }
        default: return 0;                                     /* 保留 */
        }
    }
    }
    return 0;
}

/* 象限 1 funct3=100：SRLI/SRAI/ANDI/SUB/XOR/OR/AND(+W)
 * （JR/MV/EBREAK/JALR/ADD 在象限 2 funct3=100，两者不重叠） */
static int exec16_q1(RVMachine *m, uint16_t insn)
{
    RV64 *c = &m->cpu;
    uint64_t imm, r;
    int bit12 = (insn >> 12) & 1;
    int b1110 = (insn >> 10) & 3;
    int f65 = (insn >> 5) & 3;

    if (b1110 == 3) {                                          /* SUB/XOR/OR/AND/W */
        int rd = 8 + ((insn >> 7) & 7);
        int rs2 = 8 + ((insn >> 2) & 7);
        if (bit12 == 0) {
            switch (f65) {
            case 0: r = xreg(c, rd) - xreg(c, rs2); break;
            case 1: r = xreg(c, rd) ^ xreg(c, rs2); break;
            case 2: r = xreg(c, rd) | xreg(c, rs2); break;
            case 3: r = xreg(c, rd) & xreg(c, rs2); break;
            default: return 0;
            }
            wreg(c, rd, r);
            return 1;
        }
        if (f65 == 0) wreg(c, rd, sext32((uint32_t)(xreg(c, rd) - xreg(c, rs2))));
        else if (f65 == 1) wreg(c, rd, sext32((uint32_t)(xreg(c, rd) + xreg(c, rs2))));
        else return 0;
        return 1;
    }

    if (b1110 == 2) {                                          /* C.ANDI */
        imm = sext((((insn >> 2) & 0x1F) | ((insn >> 7) & 0x20)), 6);
        wreg(c, 8 + ((insn >> 7) & 7), xreg(c, 8 + ((insn >> 7) & 7)) & imm);
        return 1;
    }

    /* b1110 == 0/1：SRLI / SRAI（shamt[5]=bit12） */
    {
        int rd = 8 + ((insn >> 7) & 7);
        imm = ((insn >> 12) & 1) << 5 | ((insn >> 2) & 0x1F);
        if (imm == 0) return 1;                                /* shamt=0 是 HINT（rd 任意） */
        if (b1110 == 0) wreg(c, rd, xreg(c, rd) >> imm);
        else wreg(c, rd, (uint64_t)((int64_t)xreg(c, rd) >> imm));
        return 1;
    }
}

/* ---------------- 主循环 ---------------- */

static uint64_t monotonic_mtime(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * RTC_FREQ + (uint64_t)(ts.tv_nsec / 100);
}

void rv64_run_some(RVMachine *m, uint64_t n);

/* 跑到关机为止（CLI 用）；嵌入式请用 rv64_run_some() 分片执行 */
void rv64_run(RVMachine *m)
{
    while (!m->want_exit) rv64_run_some(m, 1ULL << 32);
}

void rv64_run_some(RVMachine *m, uint64_t n)
{
    RV64 *c = &m->cpu;
    g_machine = m;
    for (uint64_t _k = 0; _k < n && !m->want_exit; _k++) {
        if ((c->instret & 63) == 0) m->mtime = monotonic_mtime();
        check_irq(m);
        uint32_t insn;
        int rc = do_fetch(m, c->pc, &insn);
        if (rc) {
            static int tf;
            if (tf < 20) { tf++;
                fprintf(stderr, "[TF] pc=%llx rc=%d satp=%llx instret=%llu\n",
                        (unsigned long long)c->pc, rc, (unsigned long long)c->satp,
                        (unsigned long long)c->instret); }
            trap(m, rc, c->pc); continue;
        }
        uint64_t tpc = c->pc;
        int ok;
        if ((insn & 3) != 3) {
            c->pc += 2; g_insn_len = 2;
            ok = exec16(m, (uint16_t)insn);
            g_insn_len = 0;
            if (!ok) c->pc -= 2;
        } else {
            c->pc += 4; g_insn_len = 4;
            ok = exec32(m, insn);
            g_insn_len = 0;
            if (!ok) c->pc -= 4;
        }
        if (m->trace && m->trace_count < 20000) {
            fprintf(stderr, "TR %llx: %08x -> pc=%llx ra=%llx sp=%llx x10=%llx x11=%llx x7=%llx x28=%llx x29=%llx x30=%llx x31=%llx\n",
                    (unsigned long long)tpc, insn, (unsigned long long)c->pc,
                    (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                    (unsigned long long)c->x[10], (unsigned long long)c->x[11],
                    (unsigned long long)c->x[7], (unsigned long long)c->x[28], (unsigned long long)c->x[29],
                    (unsigned long long)c->x[30], (unsigned long long)c->x[31]);
            m->trace_count++;
        }
        if (!ok) { trap(m, 2, tpc); }
        c->instret++;
        if ((c->instret & 0x3FFFF) == 0) machine_poll_input(m);
        c->cycle = c->instret;
    }
}
