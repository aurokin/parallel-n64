/* Exercise instruction boundaries in both the predecoded and portable loops. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vu/add.c"
#include "vu/divide.c"
#include "vu/logical.c"
#include "vu/multiply.c"
#include "vu/select.c"
#include "vu/vu.c"
#include "su.c"

RSP_INFO RSP_INFO_NAME;
static ALIGNED u32 sp_memory[0x2000 / 4];
static ALIGNED u32 dram_memory[16];
static u32 cp0[16], pc, mi;
static unsigned messages, failures;

void message(const char *body) { (void)body; ++messages; }

static void expect(const char *what, u32 actual, u32 expected)
{
    if (actual != expected) {
        fprintf(stderr, "%s: got %08x, expected %08x\n", what,
                (unsigned)actual, (unsigned)expected);
        ++failures; /* Keep going so one run lists every failing case. */
    }
}

static void reset(void)
{
    unsigned i;
    memset(sp_memory, 0, sizeof sp_memory);
    memset(dram_memory, 0, sizeof dram_memory);
    memset(cp0, 0, sizeof cp0);
    memset(SR, 0, sizeof SR);
    memset(VR, 0, sizeof VR);
    memset(VACC, 0, sizeof VACC);
    memset(MFC0_count, 0, sizeof MFC0_count);
    memset(conf, 0, sizeof conf);
    for (i = 0; i < 16; ++i)
        CR[i] = &cp0[i];
    GET_RSP_INFO(SP_PC_REG) = &pc;
    GET_RSP_INFO(SP_STATUS_REG) = &cp0[4];
    GET_RSP_INFO(SP_RD_LEN_REG) = &cp0[2];
    GET_RSP_INFO(SP_DMA_BUSY_REG) = &cp0[6];
    GET_RSP_INFO(MI_INTR_REG) = &mi;
    DMEM = (pu8)sp_memory;
    IMEM = DMEM + 0x1000;
    DRAM = (pu8)dram_memory;
    pc = mi = messages = 0;
}

static void instruction(unsigned address, u32 word)
{
    sp_memory[(0x1000 + address) / 4] = word;
}

/* Vector loads and stores against a byte model written from
 * n64-systemtest's hardware-verified expectations (op_vector_loads.rs,
 * op_vector_stores.rs): every element, every misalignment, both a low
 * address and the end of DMEM, and positive, zero and negative offsets. */
enum { XFER_LOAD, XFER_STORE };
struct transfer {
    const char *name;
    unsigned kind, opcode, scale;
};
static const struct transfer transfers[] = {
    { "LBV", XFER_LOAD, 0x0, 1 },  { "LSV", XFER_LOAD, 0x1, 2 },
    { "LLV", XFER_LOAD, 0x2, 4 },  { "LDV", XFER_LOAD, 0x3, 8 },
    { "LQV", XFER_LOAD, 0x4, 16 }, { "LRV", XFER_LOAD, 0x5, 16 },
    { "LPV", XFER_LOAD, 0x6, 8 },  { "LUV", XFER_LOAD, 0x7, 8 },
    { "LHV", XFER_LOAD, 0x8, 16 }, { "LFV", XFER_LOAD, 0x9, 16 },
    { "LWV", XFER_LOAD, 0xA, 16 }, { "LTV", XFER_LOAD, 0xB, 16 },
    { "SBV", XFER_STORE, 0x0, 1 },  { "SSV", XFER_STORE, 0x1, 2 },
    { "SLV", XFER_STORE, 0x2, 4 },  { "SDV", XFER_STORE, 0x3, 8 },
    { "SQV", XFER_STORE, 0x4, 16 }, { "SRV", XFER_STORE, 0x5, 16 },
    { "SPV", XFER_STORE, 0x6, 8 },  { "SUV", XFER_STORE, 0x7, 8 },
    { "SHV", XFER_STORE, 0x8, 16 }, { "SFV", XFER_STORE, 0x9, 16 },
    { "SWV", XFER_STORE, 0xA, 16 }, { "STV", XFER_STORE, 0xB, 16 },
};

static unsigned char model_dmem[0x1000];
static unsigned char model_vr[32][16];

/* Big-endian views of the plugin's state, independent of its macros. */
static unsigned dmem_get(unsigned a)
{
    a &= 0xfff;
    return (sp_memory[a / 4] >> (24 - 8 * (a & 3))) & 0xff;
}
static void dmem_set(unsigned a, unsigned v)
{
    const unsigned shift = 24 - 8 * (a & 3);
    a &= 0xfff;
    sp_memory[a / 4] = (sp_memory[a / 4] & ~(0xffu << shift)) | (v << shift);
}
static unsigned vr_get(unsigned r, unsigned b)
{
    const u16 lane = (u16)VR[r][(b & 15) / 2];
    return (b & 1) ? (lane & 0xff) : (lane >> 8);
}
static void vr_set(unsigned r, unsigned b, unsigned v)
{
    u16 lane = (u16)VR[r][(b & 15) / 2];
    lane = (b & 1) ? (u16)((lane & 0xff00) | v) : (u16)((lane & 0x00ff) | v << 8);
    VR[r][(b & 15) / 2] = (i16)lane;
}
static unsigned model_lane(unsigned r, unsigned lane)
{
    return (unsigned)model_vr[r][2 * lane] << 8 | model_vr[r][2 * lane + 1];
}
static void model_set_lane(unsigned r, unsigned lane, unsigned v)
{
    model_vr[r][2 * lane] = (unsigned char)(v >> 8);
    model_vr[r][2 * lane + 1] = (unsigned char)v;
}

static void model_transfer(const struct transfer *t, unsigned vt, unsigned e, unsigned addr)
{
    static const signed char sfv_lanes[16][4] = {
        { 0, 1, 2, 3 }, { 6, 7, 4, 5 }, {-1,-1,-1,-1 }, {-1,-1,-1,-1 },
        { 1, 2, 3, 0 }, { 7, 4, 5, 6 }, {-1,-1,-1,-1 }, {-1,-1,-1,-1 },
        { 4, 5, 6, 7 }, {-1,-1,-1,-1 }, {-1,-1,-1,-1 }, { 3, 0, 1, 2 },
        { 5, 6, 7, 4 }, {-1,-1,-1,-1 }, {-1,-1,-1,-1 }, { 0, 1, 2, 3 },
    };
    const unsigned m16 = addr & 15, m8 = addr & 7;
    const unsigned line = addr & ~15u, base8 = addr & ~7u;
    const unsigned group = vt & ~7u;
    unsigned i, count;
#define MODEL_DMEM(a) model_dmem[(a) & 0xfff]

    if (t->kind == XFER_LOAD) {
        switch (t->opcode) {
        case 0x0: case 0x1: case 0x2: case 0x3: case 0x4:
            count = (t->opcode == 0x4) ? 16 - m16 : t->scale;
            for (i = 0; i < count && e + i < 16; i++)
                model_vr[vt][e + i] = MODEL_DMEM(addr + i);
            break;
        case 0x5: /* LRV */
            for (i = 16 - m16; i < 16 && e + i < 16; i++)
                model_vr[vt][e + i] = MODEL_DMEM(line + i - (16 - m16));
            break;
        case 0x6: case 0x7: case 0x8: { /* LPV, LUV, LHV */
            const unsigned shift = (t->opcode == 0x6) ? 8 : 7;
            const unsigned factor = (t->opcode == 0x8) ? 2 : 1;
            for (i = 0; i < 8; i++)
                model_set_lane(vt, i, (MODEL_DMEM(base8 + ((16 - e + i * factor + m8) & 15)) << shift) & 0xffff);
            break;
        }
        case 0x9: { /* LFV */
            static const unsigned step[8] = { 0, 4, 8, 12, 8, 12, 0, 4 };
            unsigned char temp[16];
            for (i = 0; i < 8; i++) {
                const unsigned v = MODEL_DMEM(base8 + ((m8 + step[i] - e) & 15)) << 7;
                temp[2 * i] = (unsigned char)(v >> 8);
                temp[2 * i + 1] = (unsigned char)v;
            }
            for (i = e; i < e + 8 && i < 16; i++)
                model_vr[vt][i] = temp[i];
            break;
        }
        case 0xA: /* LWV: no effect */
            break;
        case 0xB: /* LTV */
            for (i = 0; i < 8; i++) {
                const unsigned r = group + (((e >> 1) + i) & 7);
                model_vr[r][2 * i] = MODEL_DMEM(base8 + (((addr & 8) + e + 2 * i) & 15));
                model_vr[r][2 * i + 1] = MODEL_DMEM(base8 + (((addr & 8) + e + 2 * i + 1) & 15));
            }
            break;
        }
        return;
    }
    switch (t->opcode) {
    case 0x0: case 0x1: case 0x2: case 0x3: case 0x4:
        count = (t->opcode == 0x4) ? 16 - m16 : t->scale;
        for (i = 0; i < count; i++)
            MODEL_DMEM(addr + i) = model_vr[vt][(e + i) & 15];
        break;
    case 0x5: /* SRV */
        for (i = 0; i < m16; i++)
            MODEL_DMEM(line + i) = model_vr[vt][(e + 16 - m16 + i) & 15];
        break;
    case 0x6: case 0x7: /* SPV, SUV */
        for (i = 0; i < 8; i++) {
            const unsigned o = e + i;
            const int high = ((o & 15) < 8) == (t->opcode == 0x6);
            MODEL_DMEM(addr + i) = (unsigned char)(model_lane(vt, o & 7) >> (high ? 8 : 7));
        }
        break;
    case 0x8: /* SHV */
        for (i = 0; i < 8; i++) {
            const unsigned b = e + 2 * i;
            MODEL_DMEM(base8 + ((m8 + 2 * i) & 15)) = (unsigned char)(
                model_vr[vt][b & 15] << 1 | model_vr[vt][(b + 1) & 15] >> 7);
        }
        break;
    case 0x9: /* SFV */
        for (i = 0; i < 4; i++) {
            const int lane = sfv_lanes[e][i];
            MODEL_DMEM(base8 + ((m8 + 4 * i) & 15)) =
                (lane < 0) ? 0 : (unsigned char)(model_lane(vt, (unsigned)lane) >> 7);
        }
        break;
    case 0xA: /* SWV */
        for (i = 0; i < 16; i++)
            MODEL_DMEM(base8 + ((m8 + i) & 15)) = model_vr[vt][(e + i) & 15];
        break;
    case 0xB: /* STV */
        for (i = 0; i < 16; i++) {
            const unsigned r = group + (((i >> 1) - ((addr & 8) >> 1) + (e >> 1)) & 7);
            MODEL_DMEM(base8 + ((m16 + i) & 15)) = model_vr[r][(i + (addr & 8)) & 15];
        }
        break;
    }
#undef MODEL_DMEM
}

static unsigned check_transfers(void)
{
    static const int offsets[3] = { 0, 1, -2 };
    static const unsigned regions[2] = { 0x020, 0xff0 };
    static const unsigned vts[3] = { 13, 0, 31 };
    unsigned t, region, mis, e, o, v, i, r, bad = 0, seed = 12345;

    for (t = 0; t < sizeof transfers / sizeof transfers[0]; t++) {
        unsigned failures_here = 0;
        for (region = 0; region < 2; region++)
        for (mis = 0; mis < 16; mis++)
        for (e = 0; e < 16; e++)
        for (o = 0; o < 3; o++)
        for (v = 0; v < 3; v++) {
            const struct transfer *x = &transfers[t];
            /* Only the transposes address more than one register. */
            if (v > 0 && x->opcode != 0xB)
                continue;
            const unsigned vt = vts[v], addr = regions[region] + mis;
            const int offset = offsets[o];
            reset();
            for (i = 0; i < 0x1000; i++) {
                seed = seed * 1103515245u + 12345u;
                dmem_set(i, model_dmem[i] = (unsigned char)(seed >> 16));
            }
            for (r = 0; r < 32; r++)
                for (i = 0; i < 16; i++) {
                    seed = seed * 1103515245u + 12345u;
                    vr_set(r, i, model_vr[r][i] = (unsigned char)(seed >> 16));
                }
            SR[1] = addr - (u32)(offset * (int)x->scale);
            instruction(0, (x->kind == XFER_LOAD ? 0xc8000000u : 0xe8000000u) |
                           (1u << 21) | (vt << 16) | (x->opcode << 11) |
                           (e << 7) | ((u32)offset & 0x7f));
            instruction(4, 0x0000000d);
            model_transfer(x, vt, e, addr);
            run_task();
            for (i = 0; i < 0x1000 && failures_here < 3; i++)
                if (dmem_get(i) != model_dmem[i]) {
                    fprintf(stderr, "%s e=%u addr=%03x offset=%d vt=%u: DMEM[%03x] got %02x, expected %02x\n",
                            x->name, e, addr, offset, vt, i, dmem_get(i), model_dmem[i]);
                    ++failures_here;
                }
            for (r = 0; r < 32; r++)
                for (i = 0; i < 16 && failures_here < 3; i++)
                    if (vr_get(r, i) != model_vr[r][i]) {
                        fprintf(stderr, "%s e=%u addr=%03x offset=%d vt=%u: v%u byte %u got %02x, expected %02x\n",
                                x->name, e, addr, offset, vt, r, i, vr_get(r, i), model_vr[r][i]);
                        ++failures_here;
                    }
            if (messages != 0 && failures_here < 3) {
                fprintf(stderr, "%s e=%u addr=%03x: reported as unsupported\n", x->name, e, addr);
                ++failures_here;
            }
        }
        bad += failures_here != 0;
    }
    return bad;
}

/* Lane of vt that element selector e feeds to lane i (COP2 vt[e] forms). */
static unsigned shuffled_lane(unsigned e, unsigned i)
{
    if (e < 2) return i;
    if (e < 4) return (i & ~1u) | (e & 1);
    if (e < 8) return (i & ~3u) | (e & 3);
    return e & 7;
}

static u32 vector_op(unsigned e, unsigned vt, unsigned vs, unsigned vd, unsigned funct)
{
    return 0x4a000000u | (e << 21) | (vt << 16) | (vs << 11) | (vd << 6) | funct;
}

static void run_one(u32 word)
{
    pc = cp0[4] = 0;
    instruction(0, word);
    instruction(4, 0x0000000d);
    run_task();
}

static void load_lanes(unsigned r, const u16 lanes[8])
{
    unsigned i;
    for (i = 0; i < 8; i++)
        VR[r][i] = (i16)lanes[i];
}

/* VABS, VCH, VMRG and VMOV per lane, against n64-systemtest's models
 * (op_vector_arithmetic.rs "RSP VABS", "RSP VCH", "RSP VMRG";
 * op_vmov_vrcp.rs "RSP VMOV"), for vector, quarter, half and scalar
 * element selectors. */
static void check_select_ops(void)
{
    static const u16 vs_lanes[8] = { 0x0000, 0x8000, 0x7ffe, 0x7fff, 0x0000, 0xfffe, 0xffff, 0x0001 };
    static const u16 vt_lanes[8] = { 0x8000, 0x0000, 0xffff, 0x8000, 0x8000, 0x0001, 0x7ffe, 0xfffe };
    static const unsigned selectors[5] = { 0, 3, 5, 8, 12 };
    unsigned s, i;

    for (s = 0; s < 5; s++) {
        const unsigned e = selectors[s];
        char what[64];

        /* VABS v3, v1, v2[e] */
        reset();
        load_lanes(1, vs_lanes);
        load_lanes(2, vt_lanes);
        run_one(vector_op(e, 2, 1, 3, 0x13));
        for (i = 0; i < 8; i++) {
            const i16 vs = (i16)vs_lanes[i], vt = (i16)vt_lanes[shuffled_lane(e, i)];
            const u16 acc = vs < 0 ? (u16)(0 - (u16)vt) : vs > 0 ? (u16)vt : 0;
            const u16 vd = (vs < 0 && vt == -32768) ? 0x7fff : acc;
            snprintf(what, sizeof what, "VABS e=%u lane %u vd", e, i);
            expect(what, (u16)VR[3][i], vd);
            snprintf(what, sizeof what, "VABS e=%u lane %u ACC low", e, i);
            expect(what, (u16)VACC_L[i], acc);
        }

        /* VCH v3, v1, v2[e] */
        reset();
        load_lanes(1, vs_lanes);
        load_lanes(2, vt_lanes);
        run_one(vector_op(e, 2, 1, 3, 0x25));
        {
            u32 vco = 0, vcc = 0, vce = 0;
            for (i = 0; i < 8; i++) {
                const int vs = (i16)vs_lanes[i], vt = (i16)vt_lanes[shuffled_lane(e, i)];
                unsigned co, ne, comp, clip, ce;
                u16 result;
                if ((vs ^ vt) < 0) {
                    const int sum = vs + vt;
                    co = 1; clip = vt < 0; comp = sum <= 0; ce = sum == -1;
                    ne = sum != 0 && (i16)vs != (i16)~vt;
                    result = comp ? (u16)(0 - (u16)vt) : (u16)vs;
                } else {
                    const int diff = vs - vt;
                    co = 0; comp = vt < 0; clip = diff >= 0; ce = 0; ne = diff != 0;
                    result = clip ? (u16)vt : (u16)vs;
                }
                vco |= co << i | ne << (i + 8);
                vcc |= comp << i | clip << (i + 8);
                vce |= ce << i;
                snprintf(what, sizeof what, "VCH e=%u lane %u vd", e, i);
                expect(what, (u16)VR[3][i], result);
                snprintf(what, sizeof what, "VCH e=%u lane %u ACC low", e, i);
                expect(what, (u16)VACC_L[i], result);
            }
            snprintf(what, sizeof what, "VCH e=%u VCO", e);
            expect(what, get_VCO(), vco);
            snprintf(what, sizeof what, "VCH e=%u VCC", e);
            expect(what, get_VCC(), vcc);
            snprintf(what, sizeof what, "VCH e=%u VCE", e);
            expect(what, get_VCE(), vce);
        }

        /* VMRG v3, v1, v2[e] selects by VCC low and clears VCO. */
        reset();
        load_lanes(1, vs_lanes);
        load_lanes(2, vt_lanes);
        set_VCC(0xff5a);
        set_VCO(0xffff);
        run_one(vector_op(e, 2, 1, 3, 0x27));
        for (i = 0; i < 8; i++) {
            const u16 result = ((0x5a >> i) & 1) ? vs_lanes[i] : vt_lanes[shuffled_lane(e, i)];
            snprintf(what, sizeof what, "VMRG e=%u lane %u vd", e, i);
            expect(what, (u16)VR[3][i], result);
            snprintf(what, sizeof what, "VMRG e=%u lane %u ACC low", e, i);
            expect(what, (u16)VACC_L[i], result);
        }
        snprintf(what, sizeof what, "VMRG e=%u clears VCO", e);
        expect(what, get_VCO(), 0);
        snprintf(what, sizeof what, "VMRG e=%u keeps VCC", e);
        expect(what, get_VCC(), 0xff5a);

        /* VMOV v3[de], v2[e] moves lane de of the shuffled vt. */
        for (i = 0; i < 8; i += 3) {
            unsigned lane;
            reset();
            load_lanes(2, vt_lanes);
            load_lanes(3, vs_lanes);
            run_one(vector_op(e, 2, i, 3, 0x33));
            for (lane = 0; lane < 8; lane++) {
                snprintf(what, sizeof what, "VMOV e=%u de=%u lane %u vd", e, i, lane);
                expect(what, (u16)VR[3][lane],
                       lane == i ? vt_lanes[shuffled_lane(e, i)] : vs_lanes[lane]);
                snprintf(what, sizeof what, "VMOV e=%u de=%u lane %u ACC low", e, i, lane);
                expect(what, (u16)VACC_L[lane], vt_lanes[shuffled_lane(e, lane)]);
            }
        }
    }
}

static void expect_lanes(const char *what, const i16 *actual, const u16 expected[8])
{
    char label[96];
    unsigned i;
    for (i = 0; i < 8; i++) {
        snprintf(label, sizeof label, "%s lane %u", what, i);
        expect(label, (u16)actual[i], expected[i]);
    }
}

/* n64-systemtest op_vmacq.rs simulate(), translated: the expected
 * vd/ACC for one lane of VMACQ from the 48-bit accumulator. */
static void vmacq_model(u16 top, u16 mid, u16 low, u16 out[4])
{
    const s64 in = (s64)((u64)top << 48 | (u64)mid << 32 | (u64)low << 16) >> 16;
    s64 acc = in;
    u16 clamped;
    if ((in & 0x200000) == 0) {
        if ((in >> 22) < 0) acc = in + 0x200000;
        else if ((in >> 22) > 0) acc = in - 0x200000;
    }
    if (acc < 0)
        clamped = ((~acc) >> 32) != 0 ? 0x8000 : (u16)(acc >> 17);
    else
        clamped = (acc >> 32) != 0 ? 0x7fff : (u16)(acc >> 17);
    out[0] = clamped & 0xfff0;
    out[1] = (u16)(acc >> 32);
    out[2] = (u16)(acc >> 16);
    out[3] = (u16)acc;
}

/* VMULQ, VMACQ, VRNDP and VRNDN against n64-systemtest's hardware tables
 * (op_vmulq.rs, op_vrndp.rs, op_vrndn.rs) and its VMACQ model. */
static void check_mpeg_ops(void)
{
    static const u16 mulq_a[8] = { 0x0000, 0x0001, 0x7fff, 0x7fff, 0x8000, 0x8000, 0xfffe, 0xffff };
    static const u16 mulq_b[8] = { 0x0000, 0x0001, 0x7fff, 0xffff, 0x7fff, 0x7fff, 0x0001, 0x0001 };
    static const struct { unsigned e; u16 vd[8], top[8], mid[8]; } mulq[2] = {
        { 0, { 0, 0, 0x7ff0, 0xc010, 0x8000, 0x8000, 0, 0 },
             { 0, 0, 0x3fff, 0xffff, 0xc000, 0xc000, 0, 0 },
             { 0, 1, 1, 0x8020, 0x801f, 0x801f, 0x1d, 0x1e } },
        { 5, { 0, 0, 0x3ff0, 0, 0x8000, 0x8000, 0xc000, 0xc000 },
             { 0, 0, 0, 0, 0xc000, 0xc000, 0xffff, 0xffff },
             { 0, 1, 0x7fff, 0x1e, 0x801f, 0x801f, 0x801f, 0x801f } },
    };
    static const u16 zero[8] = { 0 };
    static const u16 rnd_a[8] = { 0x0000, 0x0001, 0x0001, 0x7fff, 0xffff, 0x7fff, 0x3fff, 0x8000 };
    static const u16 rnd_b[8] = { 0x0000, 0x0001, 0xffff, 0xffff, 0xffff, 0x7fff, 0x7fff, 0x7fff };
    static const u16 rnd_in[8] = { 0x0000, 0x0001, 0x0002, 0x7fff, 0xffff, 0x8000, 0x8001, 0x8002 };
    static const u16 garbage[8] = { 0x1357, 0x9bdf, 0x2468, 0xace0, 0x0f0f, 0xf0f0, 0x5a5a, 0xa5a5 };
    static const struct { const char *name; unsigned funct, vs, vt; u16 vd[8], top[8], mid[8], low[8]; } rnd[6] = {
        { "VRNDP even vs", 0x02, 4, 0,
          { 0, 1, 0xffff, 0x8001, 1, 0x7fff, 0x7fff, 0x8000 }, { 0, 0, 0xffff, 0xffff, 0, 0x3fff, 0x1fff, 0xc000 },
          { 0, 1, 0xffff, 0x8001, 1, 0, 0x4000, 0x8000 }, { 0, 1, 0, 0x7ffe, 0xfffd, 0xbfff, 0xa000, 0x3fff } },
        { "VRNDP even vs = v0, vt = v1", 0x02, 0, 1,
          { 0, 1, 0xffff, 0x8001, 1, 0x7fff, 0x7fff, 0x8000 }, { 0, 0, 0xffff, 0xffff, 0, 0x3fff, 0x1fff, 0xc000 },
          { 0, 1, 0xffff, 0x8001, 1, 0, 0x4000, 0x8000 }, { 0, 1, 0, 0x7ffe, 0xfffd, 0xbfff, 0xa000, 0x3fff } },
        { "VRNDP odd vs", 0x02, 5, 0,
          { 0, 2, 0xffff, 0x8001, 0, 0x7fff, 0x7fff, 0x8000 }, { 0, 0, 0xffff, 0xffff, 0, 0x3ffe, 0x1ffe, 0xc000 },
          { 0, 2, 0xffff, 0x8001, 0, 0x8001, 0xc002, 0x8000 }, { 0, 0, 0, 0x7ffe, 0xfffe, 0x3fff, 0x1fff, 0x3fff } },
        { "VRNDN even vs", 0x0a, 4, 0,
          { 0, 1, 0xffff, 0x8001, 1, 0x7fff, 0x7fff, 0x8000 }, { 0, 0, 0xffff, 0xffff, 0, 0x3fff, 0x1fff, 0xc000 },
          { 0, 1, 0xffff, 0x8001, 1, 1, 0x4001, 0x7fff }, { 0, 0, 2, 0xfffd, 0xfffe, 0x3fff, 0x1fff, 0xc001 } },
        { "VRNDN even vs = v0, vt = v1", 0x0a, 0, 1,
          { 0, 1, 0xffff, 0x8001, 1, 0x7fff, 0x7fff, 0x8000 }, { 0, 0, 0xffff, 0xffff, 0, 0x3fff, 0x1fff, 0xc000 },
          { 0, 1, 0xffff, 0x8001, 1, 1, 0x4001, 0x7fff }, { 0, 0, 2, 0xfffd, 0xfffe, 0x3fff, 0x1fff, 0xc001 } },
        { "VRNDN odd vs", 0x0a, 5, 0,
          { 0, 1, 1, 0, 1, 0x7fff, 0x7fff, 0x8000 }, { 0, 0, 0, 0, 0, 0x3fff, 0x1fff, 0xc000 },
          { 0, 1, 1, 0, 1, 1, 0x4001, 2 }, { 0, 0, 0, 0x7ffe, 0xfffe, 0x3fff, 0x1fff, 0x3fff } },
    };
    static const u16 macq_acc[16][3] = {
        { 0x0000, 0x0020, 0x0000 }, { 0x0000, 0x0000, 0x0000 }, { 0xffff, 0xffff, 0xffff },
        { 0x7fff, 0xffff, 0xffff }, { 0x8000, 0x0000, 0x0000 }, { 0x0000, 0x001f, 0x1234 },
        { 0x0000, 0x0040, 0x5678 }, { 0xffff, 0xffc0, 0x0001 }, { 0xffff, 0xffe0, 0x0000 },
        { 0x0001, 0x0000, 0x0000 }, { 0xffff, 0xffdf, 0xffff }, { 0x0000, 0x7fff, 0x8000 },
        { 0xfffe, 0x0000, 0x0000 }, { 0x0000, 0xffff, 0x00ff }, { 0xffff, 0x0001, 0x0000 },
        { 0x0000, 0x0021, 0x0001 },
    };
    unsigned c, i;

    for (c = 0; c < 2; c++) {
        char what[64];
        reset();
        load_lanes(0, mulq_a);
        load_lanes(1, mulq_b);
        run_one(vector_op(mulq[c].e, 0, 1, 2, 0x03)); /* VMULQ v2, v1, v0[e] */
        snprintf(what, sizeof what, "VMULQ e=%u vd", mulq[c].e);
        expect_lanes(what, VR[2], mulq[c].vd);
        snprintf(what, sizeof what, "VMULQ e=%u ACC high", mulq[c].e);
        expect_lanes(what, VACC_H, mulq[c].top);
        snprintf(what, sizeof what, "VMULQ e=%u ACC mid", mulq[c].e);
        expect_lanes(what, VACC_M, mulq[c].mid);
        snprintf(what, sizeof what, "VMULQ e=%u ACC low", mulq[c].e);
        expect_lanes(what, VACC_L, zero);
        load_lanes(6, mulq_a);
        run_one(vector_op(mulq[c].e, 6, 1, 6, 0x03)); /* VMULQ v6, v1, v6[e] */
        snprintf(what, sizeof what, "VMULQ e=%u vd overwrites vt", mulq[c].e);
        expect_lanes(what, VR[6], mulq[c].vd);
    }

    for (c = 0; c < 16; c += 8) {
        u16 expected[4][8];
        reset();
        for (i = 0; i < 8; i++) {
            u16 out[4];
            unsigned k;
            VACC_H[i] = (i16)macq_acc[c + i][0];
            VACC_M[i] = (i16)macq_acc[c + i][1];
            VACC_L[i] = (i16)macq_acc[c + i][2];
            vmacq_model(macq_acc[c + i][0], macq_acc[c + i][1], macq_acc[c + i][2], out);
            for (k = 0; k < 4; k++)
                expected[k][i] = out[k];
        }
        run_one(vector_op(0, 0, 0, 3, 0x0b)); /* VMACQ v3 */
        expect_lanes("VMACQ vd", VR[3], expected[0]);
        expect_lanes("VMACQ ACC high", VACC_H, expected[1]);
        expect_lanes("VMACQ ACC mid", VACC_M, expected[2]);
        expect_lanes("VMACQ ACC low", VACC_L, expected[3]);
    }

    for (c = 0; c < 6; c++) {
        char what[64];
        reset();
        load_lanes(0, rnd_a);
        load_lanes(1, rnd_b);
        run_one(vector_op(0, 0, 1, 2, 0x07)); /* VMUDH v2, v1, v0 */
        run_one(vector_op(0, 0, 1, 2, 0x0c)); /* VMADL v2, v1, v0 */
        load_lanes(rnd[c].vt, rnd_in);
        load_lanes(rnd[c].vs, garbage);
        run_one(vector_op(0, rnd[c].vt, rnd[c].vs, 2, rnd[c].funct));
        snprintf(what, sizeof what, "%s vd", rnd[c].name);
        expect_lanes(what, VR[2], rnd[c].vd);
        snprintf(what, sizeof what, "%s ACC high", rnd[c].name);
        expect_lanes(what, VACC_H, rnd[c].top);
        snprintf(what, sizeof what, "%s ACC mid", rnd[c].name);
        expect_lanes(what, VACC_M, rnd[c].mid);
        snprintf(what, sizeof what, "%s ACC low", rnd[c].name);
        expect_lanes(what, VACC_L, rnd[c].low);
    }
}

int main(void)
{
    unsigned i;

    reset();
    instruction(0, 0x34010007);  /* ORI r1, zero, 7 */
    instruction(4, 0x24220003);  /* ADDIU r2, r1, 3 */
    instruction(8, 0x00221821);  /* ADDU r3, r1, r2 */
    instruction(12, 0xac030000); /* SW r3, 0(zero) */
    instruction(16, 0x8c040000); /* LW r4, 0(zero) */
    instruction(20, 0x0000000d); /* BREAK */
    run_task();
    expect("scalar dispatch", SR[4], 17);
    expect("BREAK PC", pc, 0x04001018);
    expect("BREAK status", cp0[4], SP_STATUS_BROKE | SP_STATUS_HALT);

    reset();
    instruction(0, 0x10000003); /* BEQ zero, zero, 16 */
    instruction(4, 0x34010007);
    instruction(8, 0x34010009);
    instruction(16, 0x0000000d);
    run_task();
    expect("taken branch delay slot", SR[1], 7);
    expect("branch BREAK PC", pc, 0x04001014);

    /* Slice after a taken branch, then sample the CPU's yield request in
     * the delay slot. The microcode writes its completion signal later. */
    reset();
    instruction(0, 0x10000003); /* BEQ zero,zero,16 */
    instruction(4, 0x40012000); /* MFC0 r1,SP_STATUS */
    instruction(16,0x34024000); /* ORI r2,zero,SET_SIG2 */
    instruction(20,0x40822000); /* MTC0 r2,SP_STATUS */
    instruction(24,0x0000000d);
    cxd4_run_slice(1);
    expect("HALT clear while active",cp0[4],0);
    expect("next PC is the delay slot",pc & 0xfff,4);
    cp0[4] = SP_STATUS_SIG0;
    cxd4_run_slice(1);
    expect("yield sampled by running code",SR[1],SP_STATUS_SIG0);
    expect("resume taken target",pc & 0xfff,16);
    cxd4_run_slice(1);
    cp0[4] &= ~SP_STATUS_SIG2;
    cxd4_run_slice(1);
    expect("later microcode SET wins",cp0[4],SP_STATUS_SIG0 | SP_STATUS_SIG2);
    cxd4_run_slice(1);
    expect("BREAK halts",cp0[4] & 3,3);

    /* CXD4 executes the first target as the second jump's delay slot. */
    reset();
    instruction(0, 0x08000004); /* J 16 */
    instruction(4, 0x08000008); /* J 32 */
    instruction(16, 0x3402000b);
    instruction(20, 0x3402000d);
    instruction(32, 0x0000000d);
    run_task();
    expect("branch in delay slot", SR[2], 11);
    expect("nested branch PC", pc, 0x04001024);

    reset();
    pc = 0xffc;
    instruction(0xffc, 0x34030005);
    instruction(0, 0x0000000d);
    run_task();
    expect("IMEM wrap", SR[3], 5);
    expect("wrapped PC", pc, 0x04001004);

    reset();
    instruction(0, 0x48000000 | (24u << 21) | (2u << 16) |
                   (3u << 11) | (4u << 6) | 0x33); /* VMOV v4[3], v2[0] */
    instruction(4, 0x0000000d);
    VR[2][0] = 123;
    VR[4][2] = 456;
    run_task();
    expect("helper reads inst_word", VR[4][3], 123);
    expect("partial vector write", VR[4][2], 456);
    expect("published final instruction", inst_word, 0x0000000d);

    pc = cp0[4] = 0;
    VR[2][0] = 321;
    run_task();
    expect("same instruction reads current register", VR[4][3], 321);
    pc = cp0[4] = 0;
    instruction(0, 0x48000000 | (25u << 21) | (3u << 16) |
                   (5u << 11) | (6u << 6) | 0x33); /* VMOV v6[5], v3[1] */
    VR[3][1] = 654;
    run_task();
    expect("rewritten vector operands and selector", VR[6][5], 654);
    expect("previous destination preserved", VR[4][3], 321);

    /* A plugin-side DMA in a delay slot replaces the target before fetching it. */
    reset();
    cp0[0] = 0x1010;
    SR[1] = 7;
    dram_memory[0] = 0x3405002a;
    dram_memory[1] = 0x0000000d;
    instruction(0, 0x08000004);
    instruction(4, 0x40811000); /* MTC0 r1, SP_RD_LEN */
    instruction(16, 0x3405000d);
    instruction(20, 0x0000000d);
    run_task();
    expect("DMA replaces target instruction", SR[5], 42);

    /* Reuse the same PC after a direct IMEM write between tasks. */
    pc = cp0[4] = 0;
    instruction(0, 0x34050063);
    instruction(4, 0x0000000d);
    run_task();
    expect("direct IMEM write", SR[5], 99);

    reset();
    MF_SP_STATUS_TIMEOUT = 2;
    instruction(0, 0x40012000); /* MFC0 r1, SP_STATUS */
    instruction(4, 0x40012000);
    instruction(8, 0x34020001);
    run_task();
    expect("COP0 timeout yield", cp0[4], SP_STATUS_HALT);
    expect("yield PC", pc, 0x04001008);
    expect("no instruction after yield", SR[2], 0);

    /* A reserved vector slot (VSAC) puts vs + vt into the accumulator's low
     * lane and zeroes vd; VNULL (0x3f) changes nothing (n64-systemtest
     * run_vzero and run_noop; ares VZERO and VNOP). */
    reset();
    for (i = 0; i < 8; ++i) {
        VR[1][i] = (i16)(0x7fff - i);
        VR[2][i] = (i16)(0x0010 * (i + 1));
        VR[3][i] = 0x5555;
        VR[4][i] = 0x1234;
    }
    instruction(0, 0x4a000000 | (2u << 16) | (1u << 11) | (3u << 6) | 0x1b); /* VSAC v3, v1, v2 */
    instruction(4, 0x4a000000 | (2u << 16) | (1u << 11) | (4u << 6) | 0x3f); /* VNULL v4, v1, v2 */
    instruction(8, 0x0000000d);
    run_task();
    for (i = 0; i < 8; ++i) {
        expect("reserved slot zeroes vd", (u16)VR[3][i], 0);
        expect("reserved slot sums into ACC low", (u16)VACC_L[i],
               (u16)((0x7fff - i) + 0x0010 * (i + 1)));
        expect("VNULL leaves vd", (u16)VR[4][i], 0x1234);
    }

    /* Scalar unit (n64-systemtest op_sltiu.rs, op_lwu.rs, op_jr_jalr.rs,
     * op_branches.rs). SLTIU sign-extends its immediate before the unsigned
     * compare. */
    reset();
    SR[1] = 0xfffffff0;
    instruction(0, 0x2c22fff1); /* SLTIU r2, r1, 0xfff1 */
    instruction(4, 0x2c230010); /* SLTIU r3, r1, 0x0010 */
    instruction(8, 0x0000000d);
    run_task();
    expect("SLTIU sign-extended immediate", SR[2], 1);
    expect("SLTIU small immediate", SR[3], 0);

    /* LWU loads a word like LW. */
    reset();
    sp_memory[1] = 0xbaddecaf;
    instruction(0, 0x9c030004); /* LWU r3, 4(zero) */
    instruction(4, 0x0000000d);
    run_task();
    expect("LWU", SR[3], 0xbaddecaf);
    expect("LWU is not reserved", messages, 0);

    /* JALR r1, r1 jumps to the old r1, then links. */
    reset();
    SR[1] = 0x10;
    instruction(0, 0x00200809);  /* JALR r1, r1 */
    instruction(4, 0x34020001);  /* ORI r2, zero, 1 (delay slot) */
    instruction(8, 0x34030001);  /* ORI r3, zero, 1 (skipped) */
    instruction(16, 0x0000000d);
    run_task();
    expect("JALR rd == rs target", SR[3], 0);
    expect("JALR rd == rs delay slot", SR[2], 1);
    expect("JALR rd == rs link", SR[1], 8);

    /* BLTZAL/BGEZAL on RA test the old RA, and link either way. */
    reset();
    SR[31] = 0xffffffff;
    instruction(0, 0x07f00002);  /* BLTZAL ra, +2 */
    instruction(8, 0x34030001);  /* ORI r3, zero, 1 (skipped) */
    instruction(12, 0x0000000d);
    run_task();
    expect("BLTZAL ra taken", SR[3], 0);
    expect("BLTZAL ra link", SR[31], 8);

    reset();
    SR[31] = 0xffffffff;
    instruction(0, 0x07f10002);  /* BGEZAL ra, +2 */
    instruction(8, 0x34030001);  /* ORI r3, zero, 1 (runs) */
    instruction(12, 0x0000000d);
    run_task();
    expect("BGEZAL ra not taken", SR[3], 1);
    expect("BGEZAL ra link", SR[31], 8);

    expect("vector transfers that differ from the model", check_transfers(), 0);
    check_select_ops();
    check_mpeg_ops();

    reset();
    instruction(0, 0xfc000000); /* Reserved primary opcode. */
    instruction(4, 0x0000000d);
    run_task();
    expect("reserved opcode reports once", messages, 1);
    return failures ? 1 : 0;
}
