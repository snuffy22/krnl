// NVIDIA GF100 PGRAPH bring-up: unit init, FECS/GPCCS firmware and golden context
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "nvf.h"
#include "gr_gf100_data.h"

namespace fb::nvf {
namespace {

constexpr uint32_t gpc_unit(uint32_t g, uint32_t r) { return 0x500000 + g * 0x8000 + r; }
constexpr uint32_t tpc_unit(uint32_t g, uint32_t t, uint32_t r) { return 0x504000 + g * 0x8000 + t * 0x800 + r; }
constexpr uint32_t rop_unit(uint32_t u, uint32_t r) { return 0x410000 + u * 0x400 + r; }

constexpr uint32_t kFecs = 0x409000, kGpccs = 0x41a000;
constexpr uint32_t kBundleSize = 0x1800, kPagepoolSize = 0x8000;
constexpr uint32_t kAttribNrMax = 0x324, kAttribNr = 0x218;
constexpr uint32_t kGpcEsr[] = {0x0420, 0x0900, 0x1028, 0x0824};
constexpr uint32_t kTpcEsr[] = {0x224, 0x084, 0x48c, 0x430};

// nouveau ctxgf100.c:1148 gf100_grctx_alpha_beta_map, indexed by tpc_total.
struct AlphaBeta { uint8_t tpc_total; uint8_t target[32]; };
constexpr AlphaBeta kAlphaBeta[] = {
    {1, {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1}},
    {2, {1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1}},
    {4, {1,1,1,1,1,1,1,1,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,3,3,3,3,3,3,3,3}},
    {7, {1,1,1,1,2,2,2,2,2,2,3,3,3,3,3,3,4,4,4,4,4,4,5,5,5,5,5,5,6,6,6,6}},
    {8, {1,1,1,2,2,2,2,2,3,3,3,3,3,4,4,4,4,4,4,5,5,5,5,5,6,6,6,6,6,7,7,7}},
    {11, {1,1,2,2,2,2,3,3,3,4,4,4,4,5,5,5,6,6,6,7,7,7,7,8,8,8,9,9,9,9,10,10}},
    {14, {1,1,2,2,3,3,3,4,4,4,5,5,6,6,6,7,7,8,8,8,9,9,10,10,10,11,11,11,12,12,13,13}},
    {15, {1,1,2,2,3,3,4,4,4,5,5,6,6,6,7,7,8,8,9,9,9,10,10,11,11,11,12,12,13,13,14,14}},
    {16, {1,1,2,2,3,3,4,4,5,5,6,6,6,7,7,8,8,9,9,10,10,10,11,11,12,12,13,13,14,14,15,15}},
};

template <class F>
void for_each_init(const NvGrPack* packs, F&& f) {
    for (const NvGrPack* p = packs; p && p->init; ++p)
        for (const NvGrInit* i = p->init; i->count; ++i) f(*p, *i);
}

template <size_t N>
void wr_all(const Mmio& m, const uint32_t (&regs)[N], uint32_t v, uint32_t base = 0) {
    for (uint32_t r : regs) m.wr(base + r, v);
}

void udelay(const Mmio& m, uint64_t ns) {
    (void)m.wait(ns, [] { return false; });
}

bool wait_idle(const Mmio& m) {
    return m.wait(2000 * kMsec, [&] {
        (void)m.rd(0x400700);
        const bool en = m.rd(0x200) & 0x1000;
        const uint32_t es = m.rd(0x2640);
        const bool ctxsw = (es & (1u << 28)) && (es & ((1u << 14) | (1u << 12)));
        const bool busy = m.rd(0x40060c) & 1;
        return !en || (!busy && !ctxsw);
    });
}

void apply_mmio(const Mmio& m, const NvGrPack* packs) {
    for_each_init(packs, [&](const NvGrPack&, const NvGrInit& i) {
        for (uint32_t k = 0; k < i.count; ++k) m.wr(i.addr + k * i.pitch, static_cast<uint32_t>(i.data));
    });
}

void apply_icmd(const Mmio& m, const NvGrPack* packs) {
    m.wr(0x400208, 0x80000000);
    bool first = true;
    uint64_t last = 0;
    for_each_init(packs, [&](const NvGrPack& p, const NvGrInit& i) {
        if (first || i.data != last) {
            m.wr(0x400204, static_cast<uint32_t>(i.data));
            if (p.type == 64) m.wr(0x40020c, static_cast<uint32_t>(i.data >> 32));
            first = false;
            last = i.data;
        }
        for (uint32_t k = 0; k < i.count; ++k) {
            const uint32_t addr = i.addr + k * i.pitch;
            m.wr(0x400200, addr);
            if ((addr & 0xffff) == 0xe100) (void)wait_idle(m);
            (void)m.wait_eq(0x400700, 0x4, 0);
        }
    });
    m.wr(0x400208, 0);
}

void apply_mthd(const Mmio& m, const NvGrPack* packs) {
    bool first = true;
    uint64_t last = 0;
    for_each_init(packs, [&](const NvGrPack& p, const NvGrInit& i) {
        if (first || i.data != last) {
            m.wr(0x40448c, static_cast<uint32_t>(i.data));
            first = false;
            last = i.data;
        }
        for (uint32_t k = 0; k < i.count; ++k)
            m.wr(0x404488, 0x80000000 | p.type | ((i.addr + k * i.pitch) << 14));
    });
}

void falcon_load(const Mmio& m, uint32_t base, const uint32_t* data, size_t dn, const uint32_t* code, size_t cn) {
    m.wr(base + 0x1c0, 1u << 24);
    for (size_t i = 0; i < dn; ++i) m.wr(base + 0x1c4, data[i]);
    m.wr(base + 0x180, 1u << 24);
    uint32_t tag = 0;
    const size_t padded = (cn + 63) & ~size_t{63};
    for (size_t i = 0; i < padded; ++i) {
        if ((i & 0x3f) == 0) m.wr(base + 0x188, tag++);
        m.wr(base + 0x184, i < cn ? code[i] : 0);
    }
}

// Append a register list to falcon DMEM in the mmctx format ((count-1)<<26 | offset).
void falcon_csdata(const Mmio& m, const NvGrPack* packs, uint32_t falcon, uint32_t starstar, uint32_t base) {
    m.wr(falcon + 0x1c0, 0x02000000 + starstar);
    uint32_t star = m.rd(falcon + 0x1c4);
    const uint32_t temp = m.rd(falcon + 0x1c4);
    if (temp > star) star = temp;
    m.wr(falcon + 0x1c0, 0x01000000 + star);

    uint32_t addr = ~0u, prev = ~0u, xfer = 0;
    for_each_init(packs, [&](const NvGrPack&, const NvGrInit& i) {
        const uint32_t head0 = i.addr - base;
        const uint32_t tail = head0 + i.count * i.pitch;
        for (uint32_t head = head0; head < tail; head += i.pitch) {
            if (head != prev + 4 || xfer >= 32) {
                if (xfer) {
                    m.wr(falcon + 0x1c4, ((xfer - 1) << 26) | addr);
                    star += 4;
                }
                addr = head;
                xfer = 0;
            }
            prev = head;
            ++xfer;
        }
    });
    m.wr(falcon + 0x1c4, ((xfer - 1) << 26) | addr);
    m.wr(falcon + 0x1c0, 0x01000004 + starstar);
    m.wr(falcon + 0x1c4, star + 4);
}

void discover(Device& d) {
    const Mmio& m = d.mmio;
    GrTopo& t = d.gr.topo;
    const uint32_t cfg = m.rd(0x409604);
    t.rop_nr = (cfg >> 16) & 0x1f;
    t.gpc_nr = cfg & 0x1f;
    for (uint32_t g = 0; g < t.gpc_nr; ++g) {
        t.tpc_nr[g] = static_cast<uint8_t>(m.rd(gpc_unit(g, 0x2608)) & 0x1f);
        if (t.tpc_nr[g] > t.tpc_max) t.tpc_max = t.tpc_nr[g];
        t.tpc_total += t.tpc_nr[g];
    }
}

uint32_t screen_tile_row_offset(uint32_t tpc_total) {
    switch (tpc_total) {
    case 15: return 6;
    case 14: return 5;
    case 13: return 2;
    case 11: return 7;
    case 10: return 6;
    case 7: case 5: return 1;
    case 3: return 2;
    case 2: case 1: return 1;
    default:
        for (uint32_t p = 3; p <= 61; p += 2) {
            bool prime = true;
            for (uint32_t q = 3; q * q <= p; q += 2) prime = prime && (p % q);
            if (prime && tpc_total % p) return p;
        }
        return 3;
    }
}

// nouveau gf100_gr_oneinit_tiles: distribute screen tiles over GPCs by TPC count.
void compute_tiles(GrTopo& t) {
    for (auto& e : t.tile) e = 0xff;
    t.screen_tile_row_offset = screen_tile_row_offset(t.tpc_total);

    uint8_t gpc_map[kGpcMax];
    for (uint32_t g = 0; g < t.gpc_nr; ++g) gpc_map[g] = static_cast<uint8_t>(g);
    for (bool sorted = false; !sorted;) {
        sorted = true;
        for (uint32_t g = 0; g + 1 < t.gpc_nr; ++g) {
            if (t.tpc_nr[gpc_map[g + 1]] > t.tpc_nr[gpc_map[g]]) {
                const uint8_t s = gpc_map[g];
                gpc_map[g] = gpc_map[g + 1];
                gpc_map[g + 1] = s;
                sorted = false;
            }
        }
    }

    const int32_t mul = ((t.gpc_nr * t.tpc_max) & 1) ? 2 : 1;
    const int32_t comm = static_cast<int32_t>(t.gpc_nr * t.tpc_max) * mul;
    int32_t frac[kGpcMax], run[kGpcMax];
    for (uint32_t g = 0; g < t.gpc_nr; ++g) {
        frac[g] = t.tpc_nr[gpc_map[g]] * static_cast<int32_t>(t.gpc_nr) * mul;
        run[g] = frac[g] + static_cast<int32_t>(g * t.tpc_max) * mul - comm / 2;
    }
    for (uint32_t i = 0; i < t.tpc_total;) {
        for (uint32_t g = 0; g < t.gpc_nr; ++g) {
            if (2 * run[g] >= comm) {
                if (i < kTpcMax) t.tile[i] = gpc_map[g];
                ++i;
                run[g] += frac[g] - comm;
            } else {
                run[g] += frac[g];
            }
        }
    }

    t.sm_nr = 0;
    for (uint32_t tpc = 0; tpc < t.tpc_max; ++tpc)
        for (uint32_t g = 0; g < t.gpc_nr; ++g)
            if (tpc < t.tpc_nr[g]) t.sm[t.sm_nr++] = {static_cast<uint8_t>(g), static_cast<uint8_t>(tpc)};
}

void init_zcull(Device& d) {
    const Mmio& m = d.mmio;
    const GrTopo& t = d.gr.topo;
    const uint32_t magic = (0x00800000 + t.tpc_total - 1) / t.tpc_total;
    const uint32_t tile_nr = (t.tpc_total + 31) & ~31u;
    uint8_t bank[kGpcMax]{};
    for (uint32_t i = 0; i < tile_nr; i += 8) {
        uint32_t data = 0;
        for (uint32_t j = 0; j < 8 && i + j < t.tpc_total; ++j) {
            const uint8_t g = t.tile[i + j];
            data |= static_cast<uint32_t>(bank[g]) << (j * 4);
            ++bank[g];
        }
        m.wr(0x418980 + (i / 8) * 4, data);
    }
    for (uint32_t g = 0; g < t.gpc_nr; ++g) {
        m.wr(gpc_unit(g, 0x0914), t.screen_tile_row_offset << 8 | t.tpc_nr[g]);
        m.wr(gpc_unit(g, 0x0910), 0x00040000 | t.tpc_total);
        m.wr(gpc_unit(g, 0x0918), magic);
    }
    m.wr(0x419bd4, magic);
}

void zbc_color(const Mmio& m, uint32_t idx, uint32_t fmt, const uint32_t ds[4], const uint32_t l2[4]) {
    m.mask(0x17ea44, 0xf, idx);
    for (uint32_t i = 0; i < 4; ++i) m.wr(0x17ea48 + i * 4, l2[i]);
    if (fmt)
        for (uint32_t i = 0; i < 4; ++i) m.wr(0x405804 + i * 4, ds[i]);
    m.wr(0x405814, fmt);
    m.wr(0x405820, idx);
    m.wr(0x405824, 4);
}

void zbc_depth(const Mmio& m, uint32_t idx, uint32_t fmt, uint32_t ds, uint32_t l2) {
    m.mask(0x17ea44, 0xf, idx);
    m.wr(0x17ea58, l2);
    if (fmt) m.wr(0x405818, ds);
    m.wr(0x40581c, fmt);
    m.wr(0x405820, idx);
    m.wr(0x405824, 5);
}

void init_zbc(const Mmio& m) {
    constexpr uint32_t zero[4]{}, one_f[4]{0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000};
    constexpr uint32_t ones[4]{~0u, ~0u, ~0u, ~0u};
    zbc_color(m, 1, 1, zero, zero);
    zbc_color(m, 2, 2, one_f, ones);
    zbc_color(m, 3, 4, zero, zero);
    zbc_color(m, 4, 4, one_f, one_f);
    for (uint32_t i = 5; i <= 15; ++i) {
        m.wr(0x405814, 0);
        m.wr(0x405820, i);
        m.wr(0x405824, 4);
    }
    zbc_depth(m, 1, 1, 0, 0);
    zbc_depth(m, 2, 1, 0x3f800000, 0x3f800000);
    for (uint32_t i = 3; i <= 15; ++i) {
        m.wr(0x40581c, 0);
        m.wr(0x405820, i);
        m.wr(0x405824, 5);
    }
}

bool init_ctxctl(Device& d) {
    const Mmio& m = d.mmio;
    m.wr(0x260, 0);
    falcon_load(m, kFecs, kNvGf100FecsData, sizeof(kNvGf100FecsData) / 4,
                kNvGf100FecsCode, sizeof(kNvGf100FecsCode) / 4);
    falcon_load(m, kGpccs, kNvGf100GpccsData, sizeof(kNvGf100GpccsData) / 4,
                kNvGf100GpccsCode, sizeof(kNvGf100GpccsCode) / 4);
    m.wr(0x260, 1);

    falcon_csdata(m, kNvGf100GrctxPackHub, kFecs, 0x000, 0x000000);
    falcon_csdata(m, kNvGf100GrctxPackGpc0, kGpccs, 0x000, 0x418000);
    falcon_csdata(m, kNvGf100GrctxPackGpc1, kGpccs, 0x000, 0x418000);
    falcon_csdata(m, kNvGf100GrctxPackTpc, kGpccs, 0x004, 0x419800);

    m.wr(0x409840, 0x80000000);
    m.wr(0x40910c, 0);
    m.wr(0x409100, 2);
    if (!m.wait_eq(0x409800, 0x80000000, 0x80000000)) return d.fail("gr: fecs boot timeout");
    d.gr.ctx_size = m.rd(0x409804);
    return d.gr.ctx_size ? true : d.fail("gr: zero context size");
}

void write_buffers(Device& d, auto&& wr) {
    const Gr& gr = d.gr;
    const GrTopo& t = gr.topo;
    const uint64_t pp = gr.pagepool.va(), cb = gr.bundle_cb.va(), ab = gr.attrib_cb.va();
    wr(0x40800c, static_cast<uint32_t>(pp >> 8));
    wr(0x408010, 0x80000000);
    wr(0x419004, static_cast<uint32_t>(pp >> 8));
    wr(0x419008, 0);
    wr(0x408004, static_cast<uint32_t>(cb >> 8));
    wr(0x408008, 0x80000000 | (kBundleSize >> 8));
    wr(0x418808, static_cast<uint32_t>(cb >> 8));
    wr(0x41880c, 0x80000000 | (kBundleSize >> 8));
    wr(0x418810, 0x80000000 | static_cast<uint32_t>(ab >> 12));
    wr(0x419848, 0x10000000 | static_cast<uint32_t>(ab >> 12));
    wr(0x405830, kAttribNr << 16);
    uint32_t bo = 0;
    for (uint32_t g = 0; g < t.gpc_nr; ++g)
        for (uint32_t tpc = 0; tpc < t.tpc_nr[g]; ++tpc, bo += kAttribNrMax)
            wr(tpc_unit(g, tpc, 0x520), (kAttribNr << 16) | bo);
}

void floorsweep(Device& d) {
    const Mmio& m = d.mmio;
    const GrTopo& t = d.gr.topo;
    for (uint32_t s = 0; s < t.sm_nr; ++s) {
        const uint32_t g = t.sm[s].gpc, tpc = t.sm[s].tpc;
        m.wr(tpc_unit(g, tpc, 0x698), s);
        m.wr(tpc_unit(g, tpc, 0x4e8), s);
        m.wr(gpc_unit(g, 0x0c10 + tpc * 4), s);
        m.wr(tpc_unit(g, tpc, 0x088), s);
        m.wr(gpc_unit(g, 0x0c08), t.tpc_nr[g]);
        m.wr(gpc_unit(g, 0x0c8c), t.tpc_nr[g]);
    }

    uint32_t per_gpc[4]{};
    for (uint32_t g = 0; g < t.gpc_nr && g < 32; ++g) per_gpc[g / 8] |= static_cast<uint32_t>(t.tpc_nr[g]) << ((g % 8) * 4);
    for (uint32_t i = 0; i < 4; ++i) m.wr(0x405870 + i * 4, per_gpc[i]);
    for (uint32_t i = 0; i < 4; ++i) m.wr(0x406028 + i * 4, per_gpc[i]);

    const uint8_t gpcmax = static_cast<uint8_t>(m.rd(0x022430));
    const uint8_t tpcmax = static_cast<uint8_t>(m.rd(0x022434) * gpcmax);
    for (uint32_t i = 0, s = 0; i < (tpcmax + 3u) / 4; ++i) {
        uint32_t v = 0;
        for (uint32_t j = 0; j < 4; ++j, ++s) v |= (s < t.sm_nr ? t.sm[s].gpc : 0x1fu) << (j * 8);
        m.wr(0x4060a8 + i * 4, v);
    }

    uint32_t data[6]{};
    for (uint32_t i = 0; i < 32; ++i) data[i / 6] |= static_cast<uint32_t>(t.tile[i] & 7) << ((i % 6) * 5);
    uint32_t shift = 0, ntpcv = t.tpc_total & 0xff;
    while (ntpcv && !(ntpcv & 0x10)) {
        ntpcv <<= 1;
        ++shift;
    }
    const uint32_t d20 = ntpcv << 16 | shift << 21 | ((1u << 5) % ntpcv) << 24;
    uint32_t d21 = 0;
    for (uint32_t i = 1; i <= 6; ++i) d21 |= ((1u << (i + 5)) % ntpcv) << ((i - 1) * 5);
    const uint32_t rows = t.tpc_total << 8 | t.screen_tile_row_offset;
    m.wr(0x418bb8, rows);
    for (uint32_t i = 0; i < 6; ++i) m.wr(0x418b08 + i * 4, data[i]);
    m.wr(0x419bd0, rows | d20);
    m.wr(0x419be4, d21);
    for (uint32_t i = 0; i < 6; ++i) m.wr(0x419b00 + i * 4, data[i]);
    m.wr(0x4078bc, rows);
    for (uint32_t i = 0; i < 6; ++i) m.wr(0x40780c + i * 4, data[i]);

    const AlphaBeta* ab = nullptr;
    for (const auto& e : kAlphaBeta)
        if (e.tpc_total == t.tpc_total) ab = &e;
    for (uint32_t i = 0; i < 32; ++i) {
        uint32_t atarget = ab ? ab->target[i] : t.tpc_total * i / 32;
        if (!atarget) atarget = 1;
        uint32_t abits[kGpcMax]{}, amask = 0, bmask = 0;
        while (atarget) {
            for (uint32_t g = 0; atarget && g < t.gpc_nr; ++g) {
                if (abits[g] < t.tpc_nr[g]) {
                    ++abits[g];
                    --atarget;
                }
            }
        }
        for (uint32_t g = 0; g < t.gpc_nr && g < 4; ++g) {
            amask |= ((1u << abits[g]) - 1) << (g * 8);
            bmask |= (((1u << (t.tpc_nr[g] - abits[g])) - 1) << abits[g]) << (g * 8);
        }
        m.wr(0x406800 + i * 0x20, amask);
        m.wr(0x406c00 + i * 0x20, bmask);
    }

    if (m.rd(0x121c74) == 1) m.mask(0x17e91c, 0x001f0000, 0x00090000);
}

void generate_main(Device& d) {
    const Mmio& m = d.mmio;
    m.wr(0x260, 0);
    apply_mmio(m, kNvGf100GrctxPackHub);
    apply_mmio(m, kNvGf100GrctxPackGpc0);
    apply_mmio(m, kNvGf100GrctxPackZcull);
    apply_mmio(m, kNvGf100GrctxPackGpc1);
    apply_mmio(m, kNvGf100GrctxPackTpc);
    (void)wait_idle(m);
    const uint32_t idle_timeout = m.mask(0x404154, ~0u, 0);
    write_buffers(d, [&](uint32_t r, uint32_t v) { m.wr(r, v); });
    floorsweep(d);
    (void)wait_idle(m);
    apply_icmd(m, kNvGf100GrctxPackIcmd);
    m.wr(0x404154, idle_timeout);
    apply_mthd(m, kNvGf100GrctxPackMthd);
    m.wr(0x260, 1);
    m.mask(0x419cb8, 0x00007c00, 0);
    (void)wait_idle(m);
}

} // namespace

bool gr_init(Device& d) {
    const Mmio& m = d.mmio;
    m.mask(0x200, 0x1000, 0);
    m.mask(0x200, 0x1000, 0x1000);
    (void)m.rd(0x200);

    discover(d);
    GrTopo& t = d.gr.topo;
    if (!t.gpc_nr || t.gpc_nr > kGpcMax || !t.tpc_total || t.tpc_total > kTpcMax) return d.fail("gr: bad topology");
    compute_tiles(t);

    Gr& gr = d.gr;
    gr.mmu_wr = d.alloc(d.gpu_heap, 0x20000);
    gr.mmu_rd = d.alloc(d.gpu_heap, 0x20000);
    gr.pagepool = d.alloc(d.gpu_heap, kPagepoolSize, 0x1000);
    gr.bundle_cb = d.alloc(d.gpu_heap, kBundleSize, 0x1000);
    gr.attrib_cb = d.alloc(d.gpu_heap, 0x20ull * kAttribNrMax * t.tpc_total, 0x1000);
    if (!gr.mmu_wr || !gr.mmu_rd || !gr.pagepool || !gr.bundle_cb || !gr.attrib_cb) return d.fail("gr: no vram");

    m.mask(0x400500, 0x00010001, 0);
    m.wr(0x418880, m.rd(0x100c80) & 1);
    m.wr(0x4188a4, 0x03000000);
    constexpr uint32_t kGpcMmu[] = {0x418888, 0x41888c, 0x418890, 0x418894};
    wr_all(m, kGpcMmu, 0);
    m.wr(0x4188b4, static_cast<uint32_t>(gr.mmu_wr.vram >> 8));
    m.wr(0x4188b8, static_cast<uint32_t>(gr.mmu_rd.vram >> 8));

    apply_mmio(m, kNvGf100GrPackMmio);
    (void)wait_idle(m);
    m.mask(tpc_unit(0, 0, 0x05c), 1, 1);
    init_zcull(d);
    m.wr(0x4188ac, m.rd(0x100800));
    m.wr(0x400500, 0x00010001);

    m.wr(0x400100, 0xffffffff);
    m.wr(0x40013c, 0xffffffff);
    m.wr(0x400124, 0x00000002);
    m.wr(0x409c24, 0x000e0001);
    constexpr uint32_t kHwwEsr[] = {0x404000, 0x404600, 0x408030, 0x40601c, 0x406018, 0x404490, 0x405840};
    wr_all(m, kHwwEsr, 0xc0000000);
    m.wr(0x405844, 0x00ffffff);
    m.mask(0x419cc0, 8, 8);
    for (uint32_t g = 0; g < t.gpc_nr; ++g)
        for (uint32_t tpc = 0; tpc < t.tpc_nr[g]; ++tpc) m.wr(tpc_unit(g, tpc, 0x48c), 0xc0000000);
    m.mask(0x419eb4, 0x1000, 0x1000);
    for (uint32_t g = 0; g < t.gpc_nr; ++g) {
        wr_all(m, kGpcEsr, 0xc0000000, gpc_unit(g, 0));
        for (uint32_t tpc = 0; tpc < t.tpc_nr[g]; ++tpc) {
            m.wr(tpc_unit(g, tpc, 0x508), 0xffffffff);
            m.wr(tpc_unit(g, tpc, 0x50c), 0xffffffff);
            m.wr(tpc_unit(g, tpc, 0x224), 0xc0000000);
            m.wr(tpc_unit(g, tpc, 0x084), 0xc0000000);
            m.wr(tpc_unit(g, tpc, 0x644), 0x001ffffe);
            m.wr(tpc_unit(g, tpc, 0x64c), 0x0000000f);
        }
        m.wr(gpc_unit(g, 0x2c90), 0xffffffff);
        m.wr(gpc_unit(g, 0x2c94), 0xffffffff);
    }
    for (uint32_t r = 0; r < t.rop_nr; ++r) {
        m.wr(rop_unit(r, 0x144), 0x40000000);
        m.wr(rop_unit(r, 0x070), 0x40000000);
        m.wr(rop_unit(r, 0x204), 0xffffffff);
        m.wr(rop_unit(r, 0x208), 0xffffffff);
    }
    constexpr uint32_t kTrapEn[] = {0x400108, 0x400138, 0x400118, 0x400130, 0x40011c, 0x400134};
    wr_all(m, kTrapEn, 0xffffffff);
    m.wr(0x400054, 0x34ce3464);
    init_zbc(m);
    return init_ctxctl(d);
}

// Generate the golden context directly into the single channel's context buffer.
bool gr_ctx_init(Device& d) {
    const Mmio& m = d.mmio;
    Gr& gr = d.gr;

    m.wr(0x404170, 0x12);
    if (!m.wait_eq(0x404170, 0x10, 0)) return d.fail("gr: fe power on timeout");
    m.wr(0x409614, 0x70);
    udelay(m, 10'000);
    m.mask(0x409614, 0x700, 0x700);
    udelay(m, 10'000);
    (void)m.rd(0x409614);
    m.wr(0x404170, 0x10);
    if (!m.wait_eq(0x404170, 0x10, 0)) return d.fail("gr: fe power auto timeout");
    m.wr(0x40802c, 1);

    gr.ctx = d.alloc(d.gpu_heap, gr.ctx_size, 0x1000);
    gr.mmio_list = d.alloc(d.gpu_heap, 0x1000, 0x1000);
    if (!gr.ctx || !gr.mmio_list) return d.fail("gr: no vram for context");
    d.vfill(gr.ctx);

    const uint64_t inst = d.chan.inst.vram;
    d.vwr32(inst + 0x210, static_cast<uint32_t>(gr.ctx.va()) | 4);
    d.vwr32(inst + 0x214, static_cast<uint32_t>(gr.ctx.va() >> 32));
    vm_flush(d);

    m.wr(0x409840, 0x80000000);
    m.wr(0x409500, 0x80000000 | static_cast<uint32_t>(inst >> 12));
    m.wr(0x409504, 1);
    if (!m.wait_eq(0x409800, 0x80000000, 0x80000000)) return d.fail("gr: fecs set channel timeout");

    generate_main(d);

    m.mask(0x409b04, 0x80000000, 0);
    m.wr(0x409000, 0x100);
    if (!m.wait_eq(0x409b00, 0x80000000, 0)) return d.fail("gr: golden context save timeout");

    uint32_t pairs = 0;
    write_buffers(d, [&](uint32_t r, uint32_t v) {
        d.vwr32(gr.mmio_list.vram + pairs * 8, r);
        d.vwr32(gr.mmio_list.vram + pairs * 8 + 4, v);
        ++pairs;
    });
    d.vwr32(gr.ctx.vram + 0x00, pairs);
    d.vwr32(gr.ctx.vram + 0x04, static_cast<uint32_t>(gr.mmio_list.va() >> 8));
    vm_flush(d);
    return true;
}

void gr_poll_errors(Device& d) {
    const Mmio& m = d.mmio;
    const uint32_t stat = m.rd(0x400100);
    if (!stat) return;
    if (stat & 0x00200000) {
        const uint32_t trap = m.rd(0x400108);
        constexpr uint32_t kUnitEsr[] = {0x404000, 0x404600, 0x408030, 0x405840, 0x40601c, 0x404490};
        wr_all(m, kUnitEsr, 0xc0000000);
        const GrTopo& t = d.gr.topo;
        for (uint32_t g = 0; g < t.gpc_nr; ++g) {
            for (uint32_t tpc = 0; tpc < t.tpc_nr[g]; ++tpc) {
                wr_all(m, kTpcEsr, 0xc0000000, tpc_unit(g, tpc, 0));
                m.wr(tpc_unit(g, tpc, 0x648), 0);
                m.wr(tpc_unit(g, tpc, 0x650), m.rd(tpc_unit(g, tpc, 0x650)));
            }
            wr_all(m, kGpcEsr, 0xc0000000, gpc_unit(g, 0));
            m.wr(gpc_unit(g, 0x2c90), m.rd(gpc_unit(g, 0x2c90)));
        }
        for (uint32_t r = 0; r < t.rop_nr; ++r) {
            m.wr(rop_unit(r, 0x070), 0xc0000000);
            m.wr(rop_unit(r, 0x144), 0xc0000000);
        }
        m.wr(0x400118, m.rd(0x400118));
        m.wr(0x400108, trap);
        d.fail("gr: trap");
    }
    if (stat & 0x00100000) d.fail("gr: data error");
    if (stat & 0x00000030) d.fail("gr: illegal method/class");
    if (stat & 0x00080000) {
        m.wr(0x409c20, m.rd(0x409c18));
        d.fail("gr: ctxsw error");
    }
    m.wr(0x400100, stat);
    m.wr(0x400500, 0x00010001);
}

} // namespace fb::nvf
