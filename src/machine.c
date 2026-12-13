/*
 * machine.c — RAM、CLINT、PLIC、virtio-blk、FDT、镜像装载
 */
#define _POSIX_C_SOURCE 200809L
#include "rv64.h"

#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t be32u(uint32_t v)
{
    return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}

/* ---------------- 物理内存访问（含 MMIO 分发） ---------------- */

static uint64_t mmio_read(RVMachine *m, uint64_t base, uint64_t off);
static void mmio_write(RVMachine *m, uint64_t base, uint64_t off, int size, uint64_t v);

int rv64_phys_valid(RVMachine *m, uint64_t pa, int size)
{
    if (pa >= RAM_BASE && pa + size <= RAM_BASE + RAM_SIZE) return 1;
    if (pa + size <= LOWRAM_BASE + LOWRAM_SIZE) return 1;
    if (pa >= CLINT_BASE && pa + size <= CLINT_BASE + CLINT_SIZE) return 1;
    if (pa >= PLIC_BASE && pa + size <= PLIC_BASE + PLIC_SIZE) return 1;
    if (pa >= VIRTIO_BASE && pa + size <= VIRTIO_BASE + VIRTIO_SIZE) return 1;
    if (pa >= VIRTIO_CON_BASE && pa + size <= VIRTIO_CON_BASE + VIRTIO_CON_SIZE) return 1;
    return 0;
}

uint64_t rv64_load(RVMachine *m, uint64_t pa, int size)
{
    if (pa >= RAM_BASE && pa + size <= RAM_BASE + RAM_SIZE) {
        uint8_t *p = m->ram + (pa - RAM_BASE);
        switch (size) {
        case 1: return p[0];
        case 2: return (uint64_t)p[0] | (uint64_t)p[1] << 8;
        case 4: return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
                       (uint64_t)p[3] << 24;
        case 8: return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
                       (uint64_t)p[3] << 24 | (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 |
                       (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
        }
        return 0;
    }
    if (pa + size <= LOWRAM_BASE + LOWRAM_SIZE) {
        uint8_t *p = m->lowram + pa;
        switch (size) {
        case 1: return p[0];
        case 2: return (uint64_t)p[0] | (uint64_t)p[1] << 8;
        case 4: return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
                       (uint64_t)p[3] << 24;
        case 8: return (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
                       (uint64_t)p[3] << 24 | (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 |
                       (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
        }
        return 0;
    }
    if (pa >= CLINT_BASE && pa + size <= CLINT_BASE + CLINT_SIZE)
        return mmio_read(m, CLINT_BASE, pa - CLINT_BASE);
    if (pa >= PLIC_BASE && pa + size <= PLIC_BASE + PLIC_SIZE)
        return mmio_read(m, PLIC_BASE, pa - PLIC_BASE);
    if (pa >= VIRTIO_BASE && pa + size <= VIRTIO_BASE + VIRTIO_SIZE)
        return mmio_read(m, VIRTIO_BASE, pa - VIRTIO_BASE);
    if (pa >= VIRTIO_CON_BASE && pa + size <= VIRTIO_CON_BASE + VIRTIO_CON_SIZE)
        return mmio_read(m, VIRTIO_CON_BASE, pa - VIRTIO_CON_BASE);
    return 0;
}

void rv64_store(RVMachine *m, uint64_t pa, int size, uint64_t v)
{
    if (pa >= RAM_BASE && pa + size <= RAM_BASE + RAM_SIZE) {
        uint8_t *p = m->ram + (pa - RAM_BASE);
        for (int i = 0; i < size; i++) p[i] = (uint8_t)(v >> (8 * i));
        return;
    }
    if (pa + size <= LOWRAM_BASE + LOWRAM_SIZE) {
        uint8_t *p = m->lowram + pa;
        for (int i = 0; i < size; i++) p[i] = (uint8_t)(v >> (8 * i));
        return;
    }
    if (pa >= CLINT_BASE && pa + size <= CLINT_BASE + CLINT_SIZE) {
        mmio_write(m, CLINT_BASE, pa - CLINT_BASE, size, v); return;
    }
    if (pa >= PLIC_BASE && pa + size <= PLIC_BASE + PLIC_SIZE) {
        mmio_write(m, PLIC_BASE, pa - PLIC_BASE, size, v); return;
    }
    if (pa >= VIRTIO_BASE && pa + size <= VIRTIO_BASE + VIRTIO_SIZE) {
        mmio_write(m, VIRTIO_BASE, pa - VIRTIO_BASE, size, v); return;
    }
    if (pa >= VIRTIO_CON_BASE && pa + size <= VIRTIO_CON_BASE + VIRTIO_CON_SIZE) {
        mmio_write(m, VIRTIO_CON_BASE, pa - VIRTIO_CON_BASE, size, v); return;
    }
}

/* ---------------- MMIO 设备 ---------------- */

static void plic_update(RVMachine *m)
{
    m->plic_pending = 0;
    for (int i = 1; i <= 31; i++)
        if (m->plic_priority[i] && (m->plic_pend_actual & (1u << i)) &&
            ((m->plic_enable[0][i >> 5] | m->plic_enable[1][i >> 5]) & (1u << (i & 31))))
            m->plic_pending = 1;
}

static uint64_t mmio_read(RVMachine *m, uint64_t base, uint64_t off)
{
    if (base == CLINT_BASE) {
        if (off == 0) return m->msip;
        if (off == 0x4000) return m->mtimecmp;
        if (off == 0xbff8) return m->mtime;
        return 0;
    }
    if (base == PLIC_BASE) {
        if (off < 128) return m->plic_priority[(int)off / 4];
        if (off >= 0x1000 && off < 0x1004) {
            uint32_t pend = 0;
            for (int i = 1; i <= 31; i++)
                if (m->plic_priority[i] && (m->plic_pend_actual & (1u << i)))
                    pend |= 1u << i;
            return pend;
        }
        if (off >= 0x2000 && off < 0x2000 + 15872 * 0x80) {
            int ctx = (int)(off - 0x2000) / 0x80;
            int word = (int)((off - 0x2000 - ctx * 0x80) / 4);
            if (word < 1) return m->plic_enable[ctx][word];
            return 0;
        }
        if (off >= 0x200000) {
            int ctx = (int)(off - 0x200000) / 0x1000;
            int reg = (int)(off - 0x200000 - ctx * 0x1000);
            if (reg == 0) return m->plic_threshold[ctx];
            if (reg == 4) {
                uint32_t claim = m->plic_claim[ctx];
                if (claim == 0)
                    for (int i = 1; i <= 31; i++)
                        if (m->plic_priority[i] && (m->plic_pend_actual & (1u << i)) &&
                            ((m->plic_enable[0][i >> 5] | m->plic_enable[1][i >> 5]) & (1u << (i & 31)))) {
                            claim = (uint32_t)i;
                            break;
                        }
                if (claim) {
                    m->plic_pend_actual &= ~(1u << claim);
                    m->plic_claim[ctx] = claim;
                }
                plic_update(m);
                return claim;
            }
        }
        return 0;
    }
    if (base == VIRTIO_BASE) {
        switch (off) {
        case 0x00: return 0x74726976;
        case 0x04: return 1;
        case 0x08: return 2;
        case 0x0c: return 0;
        case 0x10: return 0;
        case 0x14: return 0;
        case 0x20: return 0;                 /* GuestFeatures */
        case 0x24: return 0;                 /* GuestFeaturesSel */
        case 0x28: return 4096;              /* GuestPageSize */
        case 0x30: return m->virtio_queue_sel;
        case 0x34: return 128;               /* QueueNumMax */
        case 0x38: return m->virtio_queue_num;
        case 0x3c: return 4096;              /* QueueAlign */
        case 0x40: return m->virtio_queue_pfn;
        case 0x44: return m->virtio_queue_ready;
        case 0x50: return 0;
        case 0x60: return m->virtio_intr_status;
        case 0x64: return m->virtio_intr_ack;
        case 0x70: return m->virtio_status;
        case 0x100: return m->virtio_capacity;
        default: return 0;
        }
    }
    if (base == VIRTIO_CON_BASE) {
        switch (off) {
        case 0x00: return 0x74726976;
        case 0x04: return 1;                 /* legacy */
        case 0x08: return 3;                 /* VIRTIO_ID_CONSOLE */
        case 0x0c: return 0;
        case 0x10: return 0;                 /* features：不给 MULTIPORT */
        case 0x14: return 0;
        case 0x28: return 4096;              /* GuestPageSize */
        case 0x30: return m->vcon_sel;
        case 0x34: return 128;               /* QueueNumMax */
        case 0x38: return m->vcon_num[m->vcon_sel & 1];
        case 0x3c: return m->vcon_align[m->vcon_sel & 1];
        case 0x40: return m->vcon_pfn[m->vcon_sel & 1];
        case 0x60: return m->vcon_intr;
        case 0x70: return m->vcon_status;
        default: return 0;
        }
    }
    return 0;
}

/* 把 guest 物理地址区域读进 buf（仅 RAM） */
static void guest_memcpy_out(RVMachine *m, uint8_t *dst, uint64_t gpa, uint32_t n)
{
    if (gpa >= RAM_BASE && gpa + n <= RAM_BASE + RAM_SIZE)
        memcpy(dst, m->ram + (gpa - RAM_BASE), n);
}
static void guest_memcpy_in(RVMachine *m, uint64_t gpa, const uint8_t *src, uint32_t n)
{
    if (gpa >= RAM_BASE && gpa + n <= RAM_BASE + RAM_SIZE)
        memcpy(m->ram + (gpa - RAM_BASE), src, n);
}
static uint8_t guest_read_byte(RVMachine *m, uint64_t gpa)
{
    if (gpa >= RAM_BASE && gpa < RAM_BASE + RAM_SIZE) return m->ram[gpa - RAM_BASE];
    return 0;
}
static void guest_write_byte(RVMachine *m, uint64_t gpa, uint8_t v)
{
    if (gpa >= RAM_BASE && gpa < RAM_BASE + RAM_SIZE) m->ram[gpa - RAM_BASE] = v;
}

static void virtio_notify(RVMachine *m)
{
    uint64_t base = m->virtio_queue_pfn * 4096ULL;
    if (base < RAM_BASE || base + 8192 > RAM_BASE + RAM_SIZE) return;
    int num = m->virtio_queue_num;
    if (num <= 0 || num > 128) return;

    uint64_t avail_base = base + 16 * num;
    uint16_t avail_idx = (uint16_t)rv64_load(m, avail_base + 2, 2);
    uint64_t used_base = (avail_base + 6 + 2 * num + 4095) & ~4095ULL;
    uint16_t used_idx = (uint16_t)rv64_load(m, used_base + 2, 2);
    if (avail_idx == used_idx) return;

    uint16_t head = (uint16_t)rv64_load(m, avail_base + 4 + (avail_idx & (num - 1)) * 2, 2);

    /* 收集描述符链 */
    uint64_t seg_addr[8]; uint32_t seg_len[8]; int nseg = 0;
    uint16_t cur = head;
    for (;;) {
        if (nseg >= 8) return;
        uint64_t d = base + (uint64_t)cur * 16;
        seg_addr[nseg] = rv64_load(m, d, 8);
        seg_len[nseg] = (uint32_t)rv64_load(m, d + 8, 4);
        uint16_t flags = (uint16_t)rv64_load(m, d + 12, 2);
        uint16_t next = (uint16_t)rv64_load(m, d + 14, 2);
        nseg++;
        if (!(flags & 1)) break;
        cur = next;
    }

    uint32_t total = 0;
    for (int i = 0; i < nseg; i++) total += seg_len[i];
    if (total < 16 + 1) return;

    uint32_t type = (uint32_t)rv64_load(m, seg_addr[0], 4);
    uint64_t sector = rv64_load(m, seg_addr[0] + 8, 8);
    uint64_t diskoff = sector * 512ULL;
    uint32_t datalen = total - 16 - 1;
    int ok = 0;

    /* 数据区：seg0 的 [16..len0)，后续段全部（最后段末字节为 status） */
    if (type == 0 || type == 1) {
        if (diskoff + datalen <= m->disk_size) {
            uint8_t *tmp = malloc(datalen ? datalen : 1);
            if (type == 0) {
                memcpy(tmp, m->disk + diskoff, datalen);
                uint32_t off = 0;
                for (int i = 0; i < nseg && off < datalen; i++) {
                    uint32_t lo = (i == 0) ? 16 : 0;
                    uint32_t avail2 = seg_len[i] > lo ? seg_len[i] - lo : 0;
                    uint32_t take = avail2 < datalen - off ? avail2 : datalen - off;
                    guest_memcpy_in(m, seg_addr[i] + lo, tmp + off, take);
                    off += take;
                }
            } else {
                uint32_t off = 0;
                for (int i = 0; i < nseg && off < datalen; i++) {
                    uint32_t lo = (i == 0) ? 16 : 0;
                    uint32_t avail2 = seg_len[i] > lo ? seg_len[i] - lo : 0;
                    uint32_t take = avail2 < datalen - off ? avail2 : datalen - off;
                    guest_memcpy_out(m, tmp + off, seg_addr[i] + lo, take);
                    off += take;
                }
                memcpy(m->disk + diskoff, tmp, datalen);
            }
            free(tmp);
            ok = 1;
        }
    } else if (type == 4) {
        ok = 1;
    } else if (type == 8) {
        uint32_t off = 0;
        for (int i = 0; i < nseg && off < 20; i++) {
            uint32_t lo = (i == 0) ? 16 : 0;
            uint32_t avail2 = seg_len[i] > lo ? seg_len[i] - lo : 0;
            uint32_t take = avail2 < 20 - off ? avail2 : 20 - off;
            const char *id = "PVM01\0";
            for (uint32_t j = 0; j < take; j++)
                guest_write_byte(m, seg_addr[i] + lo + j, (uint8_t)id[off + j]);
            off += take;
        }
        ok = 1;
    }

    /* status 字节：最后一段末字节 */
    guest_write_byte(m, seg_addr[nseg - 1] + seg_len[nseg - 1] - 1, ok ? 0 : 2);

    /* used ring */
    rv64_store(m, used_base + 2, 2, used_idx + 1);
    rv64_store(m, used_base + 4 + (used_idx & (num - 1)) * 8, 4, head);
    rv64_store(m, used_base + 4 + (used_idx & (num - 1)) * 8 + 4, 4, total);

    m->virtio_intr_status = 1;
    if (m->virtio_status & 2) {
        m->plic_pend_actual |= 1u << VIRTIO_IRQ;
        plic_update(m);
    }
}



/* virtio-console：把宿主 stdin 喂给接收队列（q=0） */
static void virtio_con_recv(RVMachine *m)
{
    static unsigned char ibuf[512];
    static int ilen, ioff, eof_sent;
    uint32_t pfn = m->vcon_pfn[0];
    if (!pfn) return;
    int num = (int)m->vcon_num[0];
    if (num <= 0 || num > 128) return;
    uint64_t base = (uint64_t)pfn * 4096ULL;
    if (base < RAM_BASE || base + 16ULL * num + 8192ULL > RAM_BASE + RAM_SIZE) return;
    uint64_t avail_base = base + (uint64_t)num * 16;
    uint64_t used_base = (avail_base + 6 + 2ULL * num + 4095) & ~4095ULL;
    if (used_base + 8ULL * num + 8 > RAM_BASE + RAM_SIZE) return;

    uint16_t avail_idx = (uint16_t)rv64_load(m, avail_base + 2, 2);
    uint16_t used_idx  = (uint16_t)rv64_load(m, used_base + 2, 2);
    if (avail_idx == used_idx) return;          /* 内核还没贴接收 buffer */

    if (ioff >= ilen) {
        int c0 = pvm_in_byte();
        if (c0 < 0) return;                         /* 宿主暂无输入，保留 buffer */
        ibuf[0] = (unsigned char)c0;
        int n = 1;
        while (n < (int)sizeof(ibuf)) {             /* 尽量多取，减少唤醒次数 */
            int c1 = pvm_in_byte();
            if (c1 < 0) break;
            ibuf[n++] = (unsigned char)c1;
        }
        (void)eof_sent;
        ilen = n; ioff = 0;
    }

    uint64_t d = base + (uint64_t)rv64_load(m, avail_base + 4 + (used_idx & (num - 1)) * 2, 2) * 16;
    uint64_t addr = rv64_load(m, d, 8);
    uint32_t len = (uint32_t)rv64_load(m, d + 8, 4);
    int take = ilen - ioff;
    if ((uint32_t)take > len) take = (int)len;
    for (int j = 0; j < take; j++) guest_write_byte(m, addr + j, ibuf[ioff + j]);
    ioff += take;

    rv64_store(m, used_base + 4 + (used_idx & (num - 1)) * 8, 4, (uint32_t)rv64_load(m, avail_base + 4 + (used_idx & (num - 1)) * 2, 2));
    rv64_store(m, used_base + 4 + (used_idx & (num - 1)) * 8 + 4, 4, (uint32_t)take);
    rv64_store(m, used_base + 2, 2, used_idx + 1);
    m->vcon_intr = 1;
    if (m->vcon_status & 2) {
        m->plic_pend_actual |= 1u << VIRTIO_CON_IRQ;
        plic_update(m);
    }
}

void machine_poll_input(RVMachine *m) { virtio_con_recv(m); }

/* virtio-console：处理通知（legacy vring） */
static void virtio_con_xmit(RVMachine *m, int q)
{
    /* q=0 是接收队列：无真实输入时不要把 buffer 标记 used，
     * 否则内核会读到未初始化内存并当作键盘输入回显到 console。 */
    if (q != 1) return;
    uint32_t pfn = m->vcon_pfn[q];
    if (!pfn) return;
    int num = (int)m->vcon_num[q];
    if (num <= 0 || num > 128) return;
    uint64_t base = (uint64_t)pfn * 4096ULL;
    if (base < RAM_BASE || base + 16ULL * num + 8192ULL > RAM_BASE + RAM_SIZE) return;

    uint64_t avail_base = base + (uint64_t)num * 16;
    uint64_t used_base = (avail_base + 6 + 2ULL * num + 4095) & ~4095ULL;
    if (used_base + 8ULL * num + 8 > RAM_BASE + RAM_SIZE) return;

    uint16_t avail_idx = (uint16_t)rv64_load(m, avail_base + 2, 2);
    uint16_t used_idx  = (uint16_t)rv64_load(m, used_base + 2, 2);
    if (avail_idx == used_idx) return;

    for (; used_idx != avail_idx; used_idx++) {
        uint16_t head = (uint16_t)rv64_load(m, avail_base + 4 + (used_idx & (num - 1)) * 2, 2);
        uint32_t total = 0;
        uint16_t cur = head;
        int guard = 0;
        while (guard++ < 64) {
            uint64_t d = base + (uint64_t)cur * 16;
            uint64_t addr = rv64_load(m, d, 8);
            uint32_t len = (uint32_t)rv64_load(m, d + 8, 4);
            uint16_t flags = (uint16_t)rv64_load(m, d + 12, 2);
            uint16_t next = (uint16_t)rv64_load(m, d + 14, 2);
            if (q == 1) {
                for (uint32_t i = 0; i < len; i++)
                    pvm_out_byte((int)(uint8_t)rv64_load(m, addr + i, 1));
            }
            total += len;
            if (!(flags & 1)) break;
            cur = next;
        }
        rv64_store(m, used_base + 4 + (used_idx & (num - 1)) * 8, 4, head);
        rv64_store(m, used_base + 4 + (used_idx & (num - 1)) * 8 + 4, 4, total);
    }
    rv64_store(m, used_base + 2, 2, avail_idx);
    m->vcon_intr = 1;
    if (m->vcon_status & 2) {
        m->plic_pend_actual |= 1u << VIRTIO_CON_IRQ;
        plic_update(m);
    }
}

static void mmio_write(RVMachine *m, uint64_t base, uint64_t off, int size, uint64_t v)
{
    if (base == CLINT_BASE) {
        if (off == 0) { m->msip = (uint32_t)v & 1; return; }
        if (off == 0x4000) {
            if (size >= 8) m->mtimecmp = v;
            else m->mtimecmp = (m->mtimecmp & ~0xFFFFFFFFULL) | (v & 0xFFFFFFFF);
            m->cpu.timer_masked = 0;
            return;
        }
        return;
    }
    if (base == PLIC_BASE) {
        if (off < 124) {
            m->plic_priority[(int)off / 4] = (uint32_t)v;
            plic_update(m);
            return;
        }
        if (off >= 0x2000 && off < 0x2080) {
            int ctx = (int)(off - 0x2000) / 128;
            int word = (int)((off - 0x2000 - ctx * 128) / 4);
            if (word < 1) {
                m->plic_enable[ctx][word] = (uint32_t)v;
                plic_update(m);
            }
            return;
        }
        if (off >= 0x200000) {
            int ctx = (int)(off - 0x200000) / 0x1000;
            int reg = (int)(off - 0x200000 - ctx * 0x1000);
            if (reg == 0) { m->plic_threshold[ctx] = (uint32_t)v; plic_update(m); return; }
            if (reg == 4 && (uint32_t)v == m->plic_claim[ctx]) {
                m->plic_claim[ctx] = 0;
                plic_update(m);
            }
            return;
        }
        return;
    }
    if (base == VIRTIO_BASE) {
        switch (off) {
        case 0x30: m->virtio_queue_sel = (uint32_t)v; return;
        case 0x38: m->virtio_queue_num = (uint32_t)v; return;
        case 0x3c: return;                   /* QueueAlign */
        case 0x40: m->virtio_queue_pfn = (uint32_t)v; return;
        case 0x44: m->virtio_queue_ready = (uint32_t)v; return;
        case 0x50: if ((uint32_t)v == 0) virtio_notify(m); return;
        case 0x64:
            m->virtio_intr_ack = (uint32_t)v;
            m->virtio_intr_status &= ~(uint32_t)v;
            return;
        case 0x70: m->virtio_status = (uint8_t)v; return;
        default: return;
        }
    }
    if (base == VIRTIO_CON_BASE) {
        int q = (int)(m->vcon_sel & 1);
        switch (off) {
        case 0x30: m->vcon_sel = (uint32_t)v & 1; return;
        case 0x38: m->vcon_num[q] = (uint32_t)v; return;
        case 0x3c: m->vcon_align[q] = (uint32_t)v; return;
        case 0x40: m->vcon_pfn[q] = (uint32_t)v; return;
        case 0x50:
            if (((uint32_t)v & 1) == 0) virtio_con_recv(m);
            else virtio_con_xmit(m, 1);
            return;
        case 0x64: m->vcon_intr &= ~(uint32_t)v; return;
        case 0x70:
            m->vcon_status = (uint8_t)v;
            if ((uint8_t)v == 0) {
                memset(m->vcon_num, 0, sizeof(m->vcon_num));
                memset(m->vcon_align, 0, sizeof(m->vcon_align));
                memset(m->vcon_pfn, 0, sizeof(m->vcon_pfn));
                m->vcon_intr = 0;
                m->vcon_sel = 0;
            }
            return;
        default: return;
        }
    }
}

/* ---------------- FDT ---------------- */

typedef struct {
    uint8_t *sbuf;         /* 结构块 */
    size_t slen, scap;
    struct { char *name; uint32_t pos; } *nameoffs;
    int n_names, cap_names;
} FDTBuilder;

static uint8_t *fdt_reserve(FDTBuilder *b, size_t n)
{
    if (b->slen + n > b->scap) {
        b->scap = (b->slen + n) * 2;
        b->sbuf = realloc(b->sbuf, b->scap);
    }
    uint8_t *p = b->sbuf + b->slen;
    b->slen += n;
    return p;
}
static void fdt_be32_at(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}
static void fdt_be32(FDTBuilder *b, uint32_t v) { fdt_be32_at(fdt_reserve(b, 4), v); }
static void fdt_be64(FDTBuilder *b, uint64_t v)
{
    fdt_be32(b, (uint32_t)(v >> 32)); fdt_be32(b, (uint32_t)v);
}
static void fdt_align(FDTBuilder *b, int a)
{
    size_t pad = (size_t)(a - (b->slen % a)) % a;
    memset(fdt_reserve(b, pad), 0, pad);
}
static void fdt_begin_node(FDTBuilder *b, const char *name)
{
    fdt_be32(b, 1);
    size_t n = strlen(name) + 1;
    memcpy(fdt_reserve(b, n), name, n);
    fdt_align(b, 4);
}
static void fdt_end_node(FDTBuilder *b) { fdt_be32(b, 2); }
static void fdt_remember_name(FDTBuilder *b, const char *name, uint32_t nameoff_pos)
{
    if (b->n_names == b->cap_names) {
        b->cap_names = b->cap_names ? b->cap_names * 2 : 16;
        b->nameoffs = realloc(b->nameoffs, b->cap_names * sizeof(*b->nameoffs));
    }
    b->nameoffs[b->n_names].name = strdup(name);
    b->nameoffs[b->n_names].pos = nameoff_pos;
    b->n_names++;
}
static void fdt_prop_raw(FDTBuilder *b, const char *name, const void *data, size_t n)
{
    fdt_be32(b, 3);
    fdt_be32(b, (uint32_t)n);
    uint32_t pos = (uint32_t)b->slen;
    fdt_be32(b, 0);                              /* nameoff 占位 */
    fdt_remember_name(b, name, pos);
    if (n) memcpy(fdt_reserve(b, n), data, n);
    fdt_align(b, 4);
}
static void fdt_prop_str(FDTBuilder *b, const char *name, const char *s)
{
    fdt_prop_raw(b, name, s, strlen(s) + 1);
}
static void fdt_prop_strlist(FDTBuilder *b, const char *name, const char **s, int n)
{
    size_t total = 0;
    for (int i = 0; i < n; i++) total += strlen(s[i]) + 1;
    char *tmp = malloc(total);
    size_t off = 0;
    for (int i = 0; i < n; i++) {
        memcpy(tmp + off, s[i], strlen(s[i]) + 1);
        off += strlen(s[i]) + 1;
    }
    fdt_prop_raw(b, name, tmp, off);
    free(tmp);
}
static void fdt_prop_u32(FDTBuilder *b, const char *name, uint32_t v)
{
    uint32_t be = be32u(v);
    fdt_prop_raw(b, name, &be, 4);
}
static void fdt_prop_u32s(FDTBuilder *b, const char *name, const uint32_t *v, int n)
{
    uint32_t *tmp = malloc(n * 4);
    for (int i = 0; i < n; i++) tmp[i] = be32u(v[i]);
    fdt_prop_raw(b, name, tmp, n * 4);
    free(tmp);
}
static void fdt_prop_u64s(FDTBuilder *b, const char *name, const uint64_t *v, int n)
{
    uint32_t *tmp = malloc(n * 8);
    for (int i = 0; i < n; i++) {
        tmp[i * 2] = be32u((uint32_t)(v[i] >> 32));
        tmp[i * 2 + 1] = be32u((uint32_t)v[i]);
    }
    fdt_prop_raw(b, name, tmp, n * 8);
    free(tmp);
}

static size_t fdt_build(RVMachine *m, uint8_t **out)
{
    FDTBuilder b = {0};
    fprintf(stderr, "D1 root\n");
    fdt_begin_node(&b, "");
    {
        fdt_prop_strlist(&b, "compatible", (const char *[]){"ucbbar,riscvemu-bar_dev"}, 1);
        fdt_prop_u32(&b, "#address-cells", 2);
        fdt_prop_u32(&b, "#size-cells", 2);
        char model[80];
        snprintf(model, sizeof(model), "PocketVM RV64, %u MiB RAM", RAM_SIZE >> 20);
        fdt_prop_str(&b, "model", model);
    }
    fprintf(stderr, "D2 root props\n");
    /* memory */
    fdt_begin_node(&b, "memory");
    fdt_prop_strlist(&b, "device_type", (const char *[]){"memory"}, 1);
    fdt_prop_u64s(&b, "reg", (uint64_t[]){RAM_BASE, RAM_SIZE}, 2);
    fdt_end_node(&b);
    /* cpus */
    fdt_begin_node(&b, "cpus");
    fdt_prop_u32(&b, "#address-cells", 1);
    fdt_prop_u32(&b, "#size-cells", 0);
    fdt_prop_u32(&b, "timebase-frequency", RTC_FREQ);
    fdt_begin_node(&b, "cpu@0");
    fdt_prop_str(&b, "device_type", "cpu");
    fdt_prop_u32(&b, "reg", 0);
    fdt_prop_str(&b, "status", "okay");
    fdt_prop_str(&b, "compatible", "riscv");
    fdt_prop_str(&b, "riscv,isa", "rv64imac");
    fdt_prop_str(&b, "mmu-type", "riscv,sv39");
    fdt_prop_u32(&b, "clock-frequency", 1000000000);
    fdt_begin_node(&b, "interrupt-controller");
    fdt_prop_u32(&b, "#interrupt-cells", 1);
    fdt_prop_raw(&b, "interrupt-controller", NULL, 0);
    fdt_prop_str(&b, "compatible", "riscv,cpu-intc");
    fdt_prop_u32(&b, "phandle", 1);
    fdt_end_node(&b);
    fdt_end_node(&b);
    fdt_end_node(&b);
    fprintf(stderr, "D3 cpus\n");
    /* soc */
    fdt_begin_node(&b, "soc");
    fdt_prop_strlist(&b, "compatible",
                     (const char *[]){"ucbbar,riscvemu-bar-soc", "simple-bus"}, 2);
    fdt_prop_u32(&b, "#address-cells", 2);
    fdt_prop_u32(&b, "#size-cells", 2);
    fdt_prop_raw(&b, "ranges", NULL, 0);
    /* clint */
    fdt_begin_node(&b, "clint@2000000");
    fdt_prop_str(&b, "compatible", "riscv,clint0");
    fdt_prop_u32s(&b, "interrupts-extended", (uint32_t[]){1, 3, 1, 7}, 4);
    fdt_prop_u64s(&b, "reg", (uint64_t[]){CLINT_BASE, CLINT_SIZE}, 2);
    fdt_end_node(&b);
    /* plic */
    fdt_begin_node(&b, "plic@40100000");
    fdt_prop_u32(&b, "#interrupt-cells", 1);
    fdt_prop_raw(&b, "interrupt-controller", NULL, 0);
    fdt_prop_str(&b, "compatible", "riscv,plic0");
    fdt_prop_u32(&b, "riscv,ndev", 31);
    fdt_prop_u64s(&b, "reg", (uint64_t[]){PLIC_BASE, PLIC_SIZE}, 2);
    fdt_prop_u32s(&b, "interrupts-extended", (uint32_t[]){1, 11, 1, 9}, 4);
    fdt_prop_u32(&b, "phandle", 2);
    fdt_end_node(&b);
    /* virtio-blk */
    fdt_begin_node(&b, "virtio@40010000");
    fdt_prop_str(&b, "compatible", "virtio,mmio");
    fdt_prop_u64s(&b, "reg", (uint64_t[]){VIRTIO_BASE, VIRTIO_SIZE}, 2);
    fdt_prop_u32s(&b, "interrupts-extended", (uint32_t[]){2, 1}, 2);
    fdt_end_node(&b);
    /* virtio-console */
    fdt_begin_node(&b, "virtio@40020000");
    fdt_prop_str(&b, "compatible", "virtio,mmio");
    fdt_prop_u64s(&b, "reg", (uint64_t[]){VIRTIO_CON_BASE, VIRTIO_CON_SIZE}, 2);
    fdt_prop_u32s(&b, "interrupts-extended", (uint32_t[]){2, VIRTIO_CON_IRQ}, 2);
    fdt_end_node(&b);
    fdt_end_node(&b);
    fprintf(stderr, "D4 soc\n");
    /* chosen */
    fdt_begin_node(&b, "chosen");
    fdt_prop_str(&b, "bootargs", m->cmdline);
    if (m->kernel_size) {
        fdt_prop_u64s(&b, "riscv,kernel-start", (uint64_t[]){KERNEL_BASE}, 1);
        fdt_prop_u64s(&b, "riscv,kernel-end", (uint64_t[]){KERNEL_BASE + m->kernel_size}, 1);
    }
    if (m->initrd_size) {
        fdt_prop_u64s(&b, "linux,initrd-start", (uint64_t[]){m->initrd_addr}, 1);
        fdt_prop_u64s(&b, "linux,initrd-end", (uint64_t[]){m->initrd_addr + m->initrd_size}, 1);
    }
    fdt_end_node(&b);
    fdt_end_node(&b);
    fprintf(stderr, "D5 chosen\n");
    fdt_be32(&b, 9);

    /* 字符串表 + 回填 nameoff */
    fprintf(stderr, "D6 struct done\n");
    uint32_t size_dt_struct = (uint32_t)b.slen;
    uint32_t off_mem_rsvmap = 0x28;               /* FDT 头部 40 字节结束 */
    uint32_t off_dt_struct = off_mem_rsvmap + 16; /* 空 reserve map(16B) 之后 */
    uint32_t off_dt_strings = off_dt_struct + size_dt_struct;
    /* 构建字符串表（去重） */
    uint8_t *strs = NULL; size_t strcap = 0, strlen_total = 0;
    for (int i = 0; i < b.n_names; i++) {
        uint32_t found = UINT32_MAX;
        size_t off = 0;
        while (off < strlen_total) {
            const char *s = (const char *)strs + off;
            if (strcmp(s, b.nameoffs[i].name) == 0) { found = (uint32_t)off; break; }
            off += strlen(s) + 1;
        }
        if (found == UINT32_MAX) {
            found = (uint32_t)strlen_total;
            size_t n = strlen(b.nameoffs[i].name) + 1;
            if (strlen_total + n > strcap) {
                strcap = (strlen_total + n) * 2;
                strs = realloc(strs, strcap);
            }
            memcpy(strs + strlen_total, b.nameoffs[i].name, n);
            strlen_total += n;
        }
        fdt_be32_at(b.sbuf + b.nameoffs[i].pos, found);
        free(b.nameoffs[i].name);
    }
    uint32_t size_dt_strings = (uint32_t)strlen_total;

    fprintf(stderr, "D7 strings done\n");
    size_t total = off_dt_strings + size_dt_strings;
    uint8_t *dst = calloc(1, total);
    uint8_t *h = dst;
    fdt_be32_at(h + 0, 0xD00DFEED);
    fdt_be32_at(h + 4, (uint32_t)total);
    fdt_be32_at(h + 8, off_dt_struct);
    fdt_be32_at(h + 12, off_dt_strings);
    fdt_be32_at(h + 16, off_mem_rsvmap);
    fdt_be32_at(h + 20, 17);
    fdt_be32_at(h + 24, 16);
    fdt_be32_at(h + 28, 0);
    fdt_be32_at(h + 32, size_dt_strings);
    fdt_be32_at(h + 36, size_dt_struct);
    memcpy(dst + off_dt_struct, b.sbuf, size_dt_struct);
    memcpy(dst + off_dt_strings, strs, size_dt_strings);
    free(b.sbuf); free(b.nameoffs); free(strs);
    *out = dst;
    return total;
}

/* ---------------- 机器初始化 ---------------- */

static int load_file(const char *path, uint8_t **out, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return -1; }
    uint8_t *buf = malloc(sz);
    if (fread(buf, 1, sz, f) != (size_t)sz) { fclose(f); free(buf); return -1; }
    fclose(f);
    *out = buf; *out_size = (size_t)sz;
    return 0;
}

static void machine_boot_prepare(RVMachine *m);

void rv64_machine_init(RVMachine *m, const char *kernel_path, const char *initrd_path,
                       const char *disk_path, const char *append)
{
    memset(m, 0, sizeof(*m));
    m->ram = malloc(RAM_SIZE);
    m->lowram = malloc(LOWRAM_SIZE);
    m->disk = malloc(1);
    m->disk_size = 0;
    memset(m->ram, 0, RAM_SIZE);
    memset(m->lowram, 0, LOWRAM_SIZE);

    snprintf(m->cmdline, sizeof(m->cmdline), "console=hvc0 %s", append ? append : "");

    m->kernel_size = 0;
    if (kernel_path) {
        uint8_t *k = NULL; size_t ksz = 0;
        if (load_file(kernel_path, &k, &ksz) == 0) {
            if (KERNEL_BASE + ksz > RAM_BASE + RAM_SIZE) {
                fprintf(stderr, "kernel too large\n");
                exit(1);
            }
            memcpy(m->ram + (KERNEL_BASE - RAM_BASE), k, ksz);
            m->kernel_size = ksz;
            free(k);
        } else {
            fprintf(stderr, "cannot load kernel %s\n", kernel_path);
            exit(1);
        }
    }
    m->initrd_addr = 0x89000000ULL;
    m->initrd_size = 0;
    if (initrd_path) {
        uint8_t *k = NULL; size_t ksz = 0;
        if (load_file(initrd_path, &k, &ksz) == 0) {
            if (m->initrd_addr + ksz > RAM_BASE + RAM_SIZE) {
                fprintf(stderr, "initrd too large\n");
                exit(1);
            }
            memcpy(m->ram + (m->initrd_addr - RAM_BASE), k, ksz);
            m->initrd_size = ksz;
            free(k);
        } else {
            fprintf(stderr, "cannot load initrd %s\n", initrd_path);
            exit(1);
        }
    }
    if (disk_path) {
        uint8_t *k = NULL; size_t ksz = 0;
        if (load_file(disk_path, &k, &ksz) == 0) {
            free(m->disk);
            m->disk = k;
            m->disk_size = ksz;
            m->virtio_capacity = (uint32_t)(ksz / 512);
            fprintf(stderr, "virtio-blk: %s, %zu bytes, %u sectors\n", disk_path, ksz, m->virtio_capacity);
        } else {
            fprintf(stderr, "cannot load disk %s\n", disk_path);
            exit(1);
        }
    }

    machine_boot_prepare(m);
}

/* 镜像就位后的通用上电流程：DTB 生成、CPU 复位、设备状态初始化 */
static void machine_boot_prepare(RVMachine *m)
{
    /* DTB 放进 RAM 高端（必须在内核早期页表覆盖范围内） */
    uint8_t *dtb = NULL;
    size_t dsz = fdt_build(m, &dtb);
    if (DTB_ADDR < RAM_BASE || DTB_ADDR + dsz > RAM_BASE + RAM_SIZE) {
        fprintf(stderr, "dtb addr out of ram\n"); exit(1);
    }
    memcpy(m->ram + (DTB_ADDR - RAM_BASE), dtb, dsz);
    free(dtb);

    /* CPU 初始状态：直接 S 模式启动 */
    RV64 *c = &m->cpu;
    c->pc = KERNEL_BASE;
    c->x[10] = 0;                    /* hartid */
    c->x[11] = DTB_ADDR;             /* fdt 地址 */
    c->priv = 1;                     /* S 模式 */
    c->sstatus = 0;
    c->sie = 0;
    m->mtimecmp = UINT64_MAX;

    /* virtio-blk 状态：默认无盘 */
    m->plic_threshold[0] = m->plic_threshold[1] = 0;
    memset(m->plic_enable, 0, sizeof(m->plic_enable));
    memset(m->plic_priority, 0, sizeof(m->plic_priority));
    m->plic_pend_actual = 0;
    m->virtio_queue_num = 128;
}


/* 从内存直接装载镜像（iOS / 嵌入式用；不读文件、不 exit） */
int rv64_machine_init_mem(RVMachine *m, const void *kernel, size_t ksz,
                          const void *disk, size_t dsz, const char *append)
{
    memset(m, 0, sizeof(*m));
    m->ram = malloc(RAM_SIZE);
    m->lowram = malloc(LOWRAM_SIZE);
    if (!m->ram || !m->lowram) return -1;
    memset(m->ram, 0, RAM_SIZE);
    memset(m->lowram, 0, LOWRAM_SIZE);

    snprintf(m->cmdline, sizeof(m->cmdline), "console=hvc0 %s", append ? append : "");

    if (!kernel || ksz == 0) return -1;
    if (KERNEL_BASE + ksz > RAM_BASE + RAM_SIZE) return -1;
    memcpy(m->ram + (KERNEL_BASE - RAM_BASE), kernel, ksz);
    m->kernel_size = ksz;

    m->initrd_addr = 0x89000000ULL;
    m->initrd_size = 0;

    m->disk = malloc(1);
    m->disk_size = 0;
    if (disk && dsz) {
        uint8_t *d = malloc(dsz);
        if (!d) return -1;
        memcpy(d, disk, dsz);
        free(m->disk);
        m->disk = d;
        m->disk_size = dsz;
        m->virtio_capacity = (uint32_t)(dsz / 512);
    }

    machine_boot_prepare(m);
    return 0;
}

void rv64_machine_free(RVMachine *m)
{
    if (!m) return;
    free(m->ram);     m->ram = NULL;
    free(m->lowram);  m->lowram = NULL;
    free(m->disk);    m->disk = NULL;
}
