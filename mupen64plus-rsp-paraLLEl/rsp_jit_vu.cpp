// The RSP recompiler's vector unit: which state each instruction reads and
// writes, the host register cache for that state, and inline SIMD for the
// instructions microcode spends its time in. Instructions without an inline
// form call the C implementation in rsp/.
//
// The inline forms compute what those C implementations compute, lane for
// lane (they derive from CEN64's RSP by Tyler J. Stachecki, BSD 3-clause, as
// carried by paraLLEl-RSP under arch/simd/rsp), so the reference mode and the
// inline modes are interchangeable.

#include "rsp_jit_compiler.hpp"

using namespace asmjit;
using namespace asmjit::ujit;

namespace RSP
{
namespace JIT
{
using VUOp = void (*)(RSP::CPUState *, unsigned vd, unsigned vs, unsigned vt, unsigned e);
using LSOp = void (*)(RSP::CPUState *, unsigned rt, unsigned element, int offset, unsigned base);

static const VUOp vu_helpers[64] = {
	RSP_VMULF, RSP_VMULU, RSP_VRNDP, RSP_VMULQ, RSP_VMUDL, RSP_VMUDM, RSP_VMUDN, RSP_VMUDH,
	RSP_VMACF, RSP_VMACU, RSP_VRNDN, RSP_VMACQ, RSP_VMADL, RSP_VMADM, RSP_VMADN, RSP_VMADH,
	RSP_VADD,  RSP_VSUB,  nullptr,   RSP_VABS,  RSP_VADDC, RSP_VSUBC, nullptr,   nullptr,
	nullptr,   nullptr,   nullptr,   nullptr,   nullptr,   RSP_VSAR,  nullptr,   nullptr,
	RSP_VLT,   RSP_VEQ,   RSP_VNE,   RSP_VGE,   RSP_VCL,   RSP_VCH,   RSP_VCR,   RSP_VMRG,
	RSP_VAND,  RSP_VNAND, RSP_VOR,   RSP_VNOR,  RSP_VXOR,  RSP_VNXOR, nullptr,   nullptr,
	RSP_VRCP,  RSP_VRCPL, RSP_VRCPH, RSP_VMOV,  RSP_VRSQ,  RSP_VRSQL, RSP_VRSQH, RSP_VNOP,
	nullptr,   nullptr,   nullptr,   nullptr,   nullptr,   nullptr,   nullptr,   RSP_VNOP,
};

// LWV does nothing on the RSP.
static const LSOp lwc2_helpers[32] = {
	RSP_LBV, RSP_LSV, RSP_LLV, RSP_LDV, RSP_LQV, RSP_LRV, RSP_LPV, RSP_LUV, RSP_LHV, RSP_LFV, nullptr, RSP_LTV,
};

static const LSOp swc2_helpers[32] = {
	RSP_SBV, RSP_SSV, RSP_SLV, RSP_SDV, RSP_SQV, RSP_SRV, RSP_SPV, RSP_SUV, RSP_SHV, RSP_SFV, RSP_SWV, RSP_STV,
};

enum VUFunct : unsigned
{
	VMULF = 0, VMULU = 1, VRNDP = 2, VMULQ = 3, VMUDL = 4, VMUDM = 5, VMUDN = 6, VMUDH = 7,
	VMACF = 8, VMACU = 9, VRNDN = 10, VMACQ = 11, VMADL = 12, VMADM = 13, VMADN = 14, VMADH = 15,
	VADD = 16, VSUB = 17, VABS = 19, VADDC = 20, VSUBC = 21, VSAR = 29,
	VLT = 32, VEQ = 33, VNE = 34, VGE = 35, VCL = 36, VCH = 37, VCR = 38, VMRG = 39,
	VAND = 40, VNAND = 41, VOR = 42, VNOR = 43, VXOR = 44, VNXOR = 45,
	VRCP = 48, VRCPL = 49, VRCPH = 50, VMOV = 51, VRSQ = 52, VRSQL = 53, VRSQH = 54, VNOP = 55, VNULL = 63
};

static const UnitMask ACC = unit_bit(UNIT_ACC_HI) | unit_bit(UNIT_ACC_MD) | unit_bit(UNIT_ACC_LO);
static const UnitMask VCO = unit_bit(UNIT_VCO_HI) | unit_bit(UNIT_VCO_LO);
static const UnitMask VCC = unit_bit(UNIT_VCC_HI) | unit_bit(UNIT_VCC_LO);
static const UnitMask VCE = unit_bit(UNIT_VCE);

static inline UnitMask vr_bit(unsigned r)
{
	return unit_bit(UNIT_VR0 + r);
}

// The eight registers LTV and STV address.
static inline UnitMask vr_group(unsigned r)
{
	return UnitMask(0xff) << (r & ~7u);
}

static UnitMask flag_pair(unsigned control)
{
	switch (control & 3)
	{
	case 0:
		return VCO;
	case 1:
		return VCC;
	default:
		return VCE;
	}
}

UnitEffect unit_effect(uint32_t instr)
{
	UnitEffect fx = {};
	unsigned rd = (instr >> 11) & 31;
	unsigned rt = (instr >> 16) & 31;

	if ((instr >> 25) == 0x25)
	{
		unsigned op = instr & 63;
		unsigned vd = (instr >> 6) & 31;
		unsigned vs = (instr >> 11) & 31;
		unsigned vt = (instr >> 16) & 31;
		unsigned e = (instr >> 21) & 15;
		UnitMask sources = vr_bit(vs) | vr_bit(vt);

		switch (op)
		{
		case VMULF:
		case VMULU:
		case VMUDL:
		case VMUDM:
		case VMUDN:
		case VMUDH:
			fx.use = sources;
			fx.kill = vr_bit(vd) | ACC;
			break;

		case VMACF:
		case VMACU:
		case VMADL:
		case VMADM:
		case VMADN:
			fx.use = sources | ACC;
			fx.kill = vr_bit(vd) | ACC;
			break;

		case VMADH: // leaves the low accumulator slice alone
			fx.use = sources | unit_bit(UNIT_ACC_HI) | unit_bit(UNIT_ACC_MD);
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_HI) | unit_bit(UNIT_ACC_MD);
			break;

		case VADD:
		case VSUB:
			fx.use = sources | unit_bit(UNIT_VCO_LO);
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO) | VCO;
			break;

		case VABS:
		case VAND:
		case VNAND:
		case VOR:
		case VNOR:
		case VXOR:
		case VNXOR:
			fx.use = sources;
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO);
			break;

		case VADDC:
		case VSUBC:
			fx.use = sources;
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO) | VCO;
			break;

		case VSAR:
			if (e >= 8 && e <= 10)
				fx.use = unit_bit(UNIT_ACC_HI + (e - 8));
			fx.kill = vr_bit(vd);
			break;

		case VLT:
		case VEQ:
		case VNE:
		case VGE:
			fx.use = sources | VCO;
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO) | VCC | VCO;
			break;

		case VCL:
			fx.use = sources | VCC | VCO | VCE;
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO) | VCC | VCO | VCE;
			break;

		case VCH:
		case VCR:
			fx.use = sources;
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO) | VCC | VCO | VCE;
			break;

		case VMRG:
			fx.use = sources | unit_bit(UNIT_VCC_LO);
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO) | VCO;
			break;

		case VRCP:
		case VRCPL:
		case VRCPH:
		case VRSQ:
		case VRSQL:
		case VRSQH:
		case VMOV:
			// One lane of vd is replaced; the low accumulator slice takes vt.
			fx.use = vr_bit(vt) | vr_bit(vd);
			fx.kill = unit_bit(UNIT_ACC_LO);
			fx.mod = vr_bit(vd);
			break;

		case VNOP:
		case VNULL:
			break;

		case VRNDP:
		case VRNDN:
		case VMULQ:
		case VMACQ:
			// Rare, always through the helper: no claim about what it leaves alone.
			fx.use = UNIT_ALL;
			fx.mod = UNIT_ALL;
			break;

		default:
			// Reserved encodings: the low accumulator slice takes vs + vt, vd is cleared.
			fx.use = sources;
			fx.kill = vr_bit(vd) | unit_bit(UNIT_ACC_LO);
			break;
		}
	}
	else
	{
		switch (instr >> 26)
		{
		case 022: // COP2
			switch ((instr >> 21) & 31)
			{
			case 000: // MFC2
				fx.use = vr_bit(rd);
				break;
			case 002: // CFC2
				fx.use = flag_pair(rd);
				break;
			case 004: // MTC2
				fx.use = vr_bit(rd);
				fx.mod = vr_bit(rd);
				break;
			case 006: // CTC2
				fx.kill = flag_pair(rd);
				break;
			default:
				break;
			}
			break;

		case 062: // LWC2
			if (rd == 11) // LTV
			{
				fx.use = vr_group(rt);
				fx.mod = vr_group(rt);
			}
			else if (rd >= 6 && rd <= 8) // LPV, LUV, LHV write all eight lanes
				fx.kill = vr_bit(rt);
			else if (lwc2_helpers[rd])
			{
				fx.use = vr_bit(rt);
				fx.mod = vr_bit(rt);
			}
			break;

		case 072: // SWC2
			if (rd == 11) // STV
				fx.use = vr_group(rt);
			else if (swc2_helpers[rd])
				fx.use = vr_bit(rt);
			break;

		default:
			break;
		}
	}

	fx.mod |= fx.kill;
	return fx;
}

int32_t unit_offset(unsigned unit)
{
	const int32_t cp2 = int32_t(offsetof(CPUState, cp2));
	const int32_t flags = cp2 + int32_t(offsetof(CP2, flags));
	if (unit < 32)
		return cp2 + int32_t(offsetof(CP2, regs)) + 16 * int32_t(unit);

	switch (unit)
	{
	case UNIT_ACC_HI:
		return cp2 + int32_t(offsetof(CP2, acc));
	case UNIT_ACC_MD:
		return cp2 + int32_t(offsetof(CP2, acc)) + 16;
	case UNIT_ACC_LO:
		return cp2 + int32_t(offsetof(CP2, acc)) + 32;
	// A flag register is two halves of eight lanes: the high half first.
	case UNIT_VCO_HI:
		return flags + 32 * RSP_VCO;
	case UNIT_VCO_LO:
		return flags + 32 * RSP_VCO + 16;
	case UNIT_VCC_HI:
		return flags + 32 * RSP_VCC;
	case UNIT_VCC_LO:
		return flags + 32 * RSP_VCC + 16;
	default: // UNIT_VCE: only the low half is state
		return flags + 32 * RSP_VCE + 16;
	}
}

// ------------------------------------------------------------- register cache

Vec BlockCompiler::vtmp()
{
	return uc.new_vec128("v");
}

Mem BlockCompiler::const_ptr(size_t offset)
{
	return mem_ptr(st, int32_t(offsetof(Context, k) + offset));
}

bool BlockCompiler::vu_live(unsigned unit) const
{
	return (live_out[cur] & unit_bit(unit)) != 0;
}

void BlockCompiler::begin_vu_instruction()
{
	vinstr = ++vclock;
}

// After an inline instruction: a unit it writes that was not bound is one
// whose new value nobody reads, and the cached old value must not survive.
void BlockCompiler::end_vu_instruction(unsigned i)
{
	for (unsigned u = 0; u < UNIT_COUNT; u++)
		if ((effect[i].mod & unit_bit(u)) && vslot[u].valid && vslot[u].bound < vinstr)
			vu_drop(u);
}

void BlockCompiler::vu_drop(unsigned unit)
{
	if (vslot[unit].valid)
	{
		vslot[unit] = {};
		vcount--;
	}
}

// Makes room in the cache: the unit used longest ago goes back to memory.
// Units the current instruction touched stay.
void BlockCompiler::vu_evict()
{
	while (vcount >= vcap)
	{
		unsigned victim = UNIT_COUNT;
		for (unsigned u = 0; u < UNIT_COUNT; u++)
		{
			if (!vslot[u].valid || vslot[u].used >= vinstr)
				continue;
			if (victim == UNIT_COUNT || vslot[u].used < vslot[victim].used)
				victim = u;
		}
		if (victim == UNIT_COUNT)
			return;

		if (vslot[victim].dirty && ((live_in[cur] | live_out[cur]) & unit_bit(victim)))
			uc.v_storea128(mem_ptr(st, unit_offset(victim)), vslot[victim].reg);
		vu_drop(victim);
	}
}

// The unit's value in a host register. The register is shared: never write to it.
Vec BlockCompiler::vu_read(unsigned unit)
{
	VSlot &slot = vslot[unit];
	if (!slot.valid)
	{
		vu_evict();
		slot.reg = vtmp();
		uc.v_loada128(slot.reg, mem_ptr(st, unit_offset(unit)));
		slot.valid = true;
		slot.dirty = false;
		vcount++;
	}
	slot.used = ++vclock;
	return slot.reg;
}

// The unit takes a new value. `value` must not be written to afterwards.
void BlockCompiler::vu_bind(unsigned unit, const Vec &value)
{
	VSlot &slot = vslot[unit];
	if (!slot.valid)
	{
		vu_evict();
		slot.valid = true;
		vcount++;
	}
	slot.reg = value;
	slot.dirty = true;
	slot.used = slot.bound = ++vclock;
}

// ------------------------------------------------------------------ dispatch

void BlockCompiler::emit_vu(unsigned i, uint32_t instr)
{
	unsigned op = instr & 63;
	unsigned vd = (instr >> 6) & 31;
	unsigned vs = (instr >> 11) & 31;
	unsigned vt = (instr >> 16) & 31;
	unsigned e = (instr >> 21) & 15;

	if (op == VNOP || op == VNULL)
		return;

	if (level.inline_vu)
	{
		begin_vu_instruction();
		if (emit_vu_inline(instr))
		{
			end_vu_instruction(i);
			return;
		}
	}

	VUOp helper = vu_helpers[op];
	if (!helper)
		helper = RSP_RESERVED;

	before_helper(i);
	InvokeNode *node = invoke(reinterpret_cast<const void *>(helper),
	                          FuncSignature::build<void, CPUState *, unsigned, unsigned, unsigned, unsigned>());
	node->set_arg(0, st);
	node->set_arg(1, Imm(vd));
	node->set_arg(2, Imm(vs));
	node->set_arg(3, Imm(vt));
	node->set_arg(4, Imm(e));
}

void BlockCompiler::emit_cop2(unsigned i, uint32_t instr)
{
	unsigned rd = (instr >> 11) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned rt = (instr >> 16) & 31;
	unsigned e = (instr >> 7) & 15;

	if (rs != 000 && rs != 002 && rs != 004 && rs != 006)
		return;

	if (level.inline_vu)
	{
		begin_vu_instruction();
		if (emit_cop2_inline(instr))
		{
			end_vu_instruction(i);
			return;
		}
	}

	before_helper(i);
	InvokeNode *node;
	switch (rs)
	{
	case 000: // MFC2
		node = invoke(reinterpret_cast<const void *>(RSP_MFC2),
		              FuncSignature::build<void, CPUState *, unsigned, unsigned, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(rd));
		node->set_arg(3, Imm(e));
		svalid &= ~(1u << rt);
		sdirty &= ~(1u << rt);
		break;

	case 002: // CFC2
		node = invoke(reinterpret_cast<const void *>(RSP_CFC2), FuncSignature::build<void, CPUState *, unsigned, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(rd));
		svalid &= ~(1u << rt);
		sdirty &= ~(1u << rt);
		break;

	case 004: // MTC2
		sr_store(rt);
		node = invoke(reinterpret_cast<const void *>(RSP_MTC2),
		              FuncSignature::build<void, CPUState *, unsigned, unsigned, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(rd));
		node->set_arg(3, Imm(e));
		break;

	default: // CTC2
		sr_store(rt);
		node = invoke(reinterpret_cast<const void *>(RSP_CTC2), FuncSignature::build<void, CPUState *, unsigned, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(rd));
		break;
	}
}

void BlockCompiler::emit_lwc2(unsigned i, uint32_t instr)
{
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned rd = (instr >> 11) & 31;
	unsigned e = (instr >> 7) & 15;
	// Seven-bit signed offset, scaled by the access size in the helper.
	int offset = int(int16_t(instr << 9)) >> 9;

	LSOp helper = lwc2_helpers[rd];
	if (!helper)
		return;

	if (level.inline_vu)
	{
		begin_vu_instruction();
		if (emit_lwc2_inline(instr))
		{
			end_vu_instruction(i);
			return;
		}
	}

	sr_store(rs);
	before_helper(i);
	InvokeNode *node = invoke(reinterpret_cast<const void *>(helper),
	                          FuncSignature::build<void, CPUState *, unsigned, unsigned, int, unsigned>());
	node->set_arg(0, st);
	node->set_arg(1, Imm(rt));
	node->set_arg(2, Imm(e));
	node->set_arg(3, Imm(offset));
	node->set_arg(4, Imm(rs));
}

void BlockCompiler::emit_swc2(unsigned i, uint32_t instr)
{
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned rd = (instr >> 11) & 31;
	unsigned e = (instr >> 7) & 15;
	int offset = int(int16_t(instr << 9)) >> 9;

	LSOp helper = swc2_helpers[rd];
	if (!helper)
		return;

	if (level.inline_vu)
	{
		begin_vu_instruction();
		if (emit_swc2_inline(instr))
		{
			end_vu_instruction(i);
			return;
		}
	}

	sr_store(rs);
	before_helper(i);
	InvokeNode *node = invoke(reinterpret_cast<const void *>(helper),
	                          FuncSignature::build<void, CPUState *, unsigned, unsigned, int, unsigned>());
	node->set_arg(0, st);
	node->set_arg(1, Imm(rt));
	node->set_arg(2, Imm(e));
	node->set_arg(3, Imm(offset));
	node->set_arg(4, Imm(rs));
}

// ------------------------------------------------------------ inline emission

Vec BlockCompiler::vu_zero()
{
	Vec zero = vtmp();
	uc.v_zero_i(zero);
	return zero;
}

Vec BlockCompiler::vu_ones()
{
	Vec ones = vtmp();
	uc.v_ones_i(ones);
	return ones;
}

void BlockCompiler::bind_if_live(unsigned unit, const Vec &value)
{
	if (vu_live(unit))
		vu_bind(unit, value);
}

// The vt operand of a computational instruction: lane i is lane L[e][i] of
// vt, the element specifier's broadcast (Constants::element_key).
Vec BlockCompiler::vu_read_element(unsigned vt, unsigned e)
{
	Vec src = vu_read(UNIT_VR0 + vt);
	if (e < 2)
		return src;

	Vec dst = vtmp();
	if (has_byte_shuffle)
	{
		Vec key = vtmp();
		uc.v_loada128(key, const_ptr(offsetof(Constants, element_key) + 16 * e));
		uc.v_swizzlev_u8(dst, src, key);
		return dst;
	}

	// Without a byte shuffle: 16-bit shuffles within each half, then a 32-bit
	// one to spread a single lane over both halves. swizzle(d, c, b, a)
	// names the source of lanes 3, 2, 1, 0.
	if (e < 8)
	{
		unsigned k = e - 4;
		Swizzle4 pattern = e == 2 ? swizzle(2, 2, 0, 0) : e == 3 ? swizzle(3, 3, 1, 1) : swizzle(k, k, k, k);
		uc.v_swizzle_lo_u16x4(dst, src, pattern);
		uc.v_swizzle_hi_u16x4(dst, dst, pattern);
	}
	else
	{
		unsigned lane = e - 8;
		unsigned k = lane & 3;
		if (lane < 4)
		{
			uc.v_swizzle_lo_u16x4(dst, src, swizzle(k, k, k, k));
			uc.v_swizzle_u32x4(dst, dst, swizzle(0, 0, 0, 0));
		}
		else
		{
			uc.v_swizzle_hi_u16x4(dst, src, swizzle(k, k, k, k));
			uc.v_swizzle_u32x4(dst, dst, swizzle(2, 2, 2, 2));
		}
	}
	return dst;
}

// VAND, VNAND, VOR, VNOR, VXOR, VNXOR: vd and the low accumulator slice.
void BlockCompiler::vu_logical(unsigned op, unsigned vd, const Vec &vs, const Vec &vt)
{
	Vec result = vtmp();
	switch (op)
	{
	case VAND:
	case VNAND:
		uc.v_and_i32(result, vs, vt);
		break;
	case VOR:
	case VNOR:
		uc.v_or_i32(result, vs, vt);
		break;
	default:
		uc.v_xor_i32(result, vs, vt);
		break;
	}

	if (op == VNAND || op == VNOR || op == VNXOR)
	{
		Vec inverted = vtmp();
		uc.v_xor_i32(inverted, result, vu_ones());
		result = inverted;
	}

	bind_if_live(UNIT_VR0 + vd, result);
	bind_if_live(UNIT_ACC_LO, result);
}

// VADD, VSUB, VADDC, VSUBC, VABS (vadd.h, vsub.h, vaddc.h, vsubc.h, vabs.h).
void BlockCompiler::vu_add_sub(unsigned op, unsigned vd, const Vec &vs, const Vec &vt)
{
	Vec zero = vu_zero();
	Vec result = vtmp();
	Vec acc = vtmp();

	switch (op)
	{
	case VADD:
	{
		// vd saturates vs + vt + carry: the smaller operand takes the carry
		// first. The accumulator wraps.
		Vec carry = vu_read(UNIT_VCO_LO);
		Vec sum = vtmp();
		uc.v_add_i16(sum, vs, vt);
		uc.v_sub_i16(acc, sum, carry);
		Vec lo = vtmp();
		Vec hi = vtmp();
		uc.v_min_i16(lo, vs, vt);
		uc.v_max_i16(hi, vs, vt);
		uc.v_subs_i16(lo, lo, carry);
		uc.v_adds_i16(result, lo, hi);
		break;
	}

	case VSUB:
	{
		// vd saturates vs - vt - carry, corrected where vt - carry itself
		// saturated. The accumulator wraps.
		Vec carry = vu_read(UNIT_VCO_LO);
		Vec unsat = vtmp();
		Vec sat = vtmp();
		uc.v_sub_i16(unsat, vt, carry);
		uc.v_subs_i16(sat, vt, carry);
		uc.v_sub_i16(acc, vs, unsat);
		Vec diff = vtmp();
		uc.v_subs_i16(diff, vs, sat);
		Vec overflow = vtmp();
		uc.v_cmp_gt_i16(overflow, sat, unsat);
		uc.v_adds_i16(result, diff, overflow);
		break;
	}

	case VADDC:
	{
		// VCO_LO is the unsigned carry out.
		Vec sat = vtmp();
		uc.v_adds_u16(sat, vs, vt);
		uc.v_add_i16(result, vs, vt);
		if (vu_live(UNIT_VCO_LO))
		{
			Vec same = vtmp();
			Vec carry = vtmp();
			uc.v_cmp_eq_i16(same, sat, result);
			uc.v_cmp_eq_i16(carry, same, zero);
			vu_bind(UNIT_VCO_LO, carry);
		}
		bind_if_live(UNIT_VCO_HI, zero);
		acc = result;
		break;
	}

	case VSUBC:
	{
		// VCO_LO is the unsigned borrow, VCO_HI "not equal".
		Vec equal = vtmp();
		uc.v_cmp_eq_i16(equal, vs, vt);
		if (vu_live(UNIT_VCO_LO))
		{
			Vec udiff = vtmp();
			Vec udiff_zero = vtmp();
			Vec borrow = vtmp();
			uc.v_subs_u16(udiff, vs, vt);
			uc.v_cmp_eq_i16(udiff_zero, udiff, zero);
			uc.v_andn_i32(borrow, equal, udiff_zero);
			vu_bind(UNIT_VCO_LO, borrow);
		}
		if (vu_live(UNIT_VCO_HI))
		{
			Vec not_equal = vtmp();
			uc.v_cmp_eq_i16(not_equal, equal, zero);
			vu_bind(UNIT_VCO_HI, not_equal);
		}
		uc.v_sub_i16(result, vs, vt);
		acc = result;
		break;
	}

	default: // VABS
	{
		// vt with the sign of vs, zero where vs is zero. The accumulator
		// wraps (-(-32768) is 0x8000), vd saturates (0x7fff).
		Vec vs_zero = vtmp();
		Vec sign = vtmp();
		Vec value = vtmp();
		uc.v_cmp_eq_i16(vs_zero, vs, zero);
		uc.v_srai_i16(sign, vs, 15);
		uc.v_andn_i32(value, vs_zero, vt);
		uc.v_xor_i32(value, value, sign);
		uc.v_sub_i16(acc, value, sign);
		uc.v_subs_i16(result, value, sign);
		break;
	}
	}

	if (op == VADD || op == VSUB)
	{
		bind_if_live(UNIT_VCO_HI, zero);
		bind_if_live(UNIT_VCO_LO, zero);
	}
	bind_if_live(UNIT_VR0 + vd, result);
	bind_if_live(UNIT_ACC_LO, acc);
}

bool BlockCompiler::emit_vu_inline(uint32_t instr)
{
	unsigned op = instr & 63;
	unsigned vd = (instr >> 6) & 31;
	unsigned vs = (instr >> 11) & 31;
	unsigned vt = (instr >> 16) & 31;
	unsigned e = (instr >> 21) & 15;

	switch (op)
	{
	case VAND:
	case VNAND:
	case VOR:
	case VNOR:
	case VXOR:
	case VNXOR:
	case VSAR:
	case VMRG:
	case VMOV:
	case VADD:
	case VSUB:
	case VADDC:
	case VSUBC:
	case VABS:
		break;

	case VRCP:
	case VRCPL:
	case VRCPH:
	case VRSQ:
	case VRSQL:
	case VRSQH:
	case VRNDP:
	case VRNDN:
	case VMULQ:
	case VMACQ:
		return false;

	default:
		if (vu_helpers[op])
			return false;
		break; // a reserved encoding
	}

	// Nothing the instruction writes is read before it is overwritten.
	if (!(effect[cur].mod & live_out[cur]))
		return true;

	switch (op)
	{
	case VSAR:
		// e picks an accumulator slice; any other e gives zero. Only vd changes.
		if (e >= 8 && e <= 10)
			vu_bind(UNIT_VR0 + vd, vu_read(UNIT_ACC_HI + (e - 8)));
		else
			vu_bind(UNIT_VR0 + vd, vu_zero());
		return true;

	case VMOV:
	{
		// The low accumulator slice takes the shuffled vt; one lane of vd
		// takes that lane of it.
		Vec shuffled = vu_read_element(vt, e);
		if (vu_live(UNIT_VR0 + vd))
		{
			unsigned lane = vs & 7;
			Vec old = vu_read(UNIT_VR0 + vd);
			Gp value = uc.new_gp32("lane");
			uc.s_extract_u16(value, shuffled, lane);
			Vec merged = vtmp();
			uc.v_mov(merged, old);
			uc.s_insert_u16(merged, value, lane);
			vu_bind(UNIT_VR0 + vd, merged);
		}
		bind_if_live(UNIT_ACC_LO, shuffled);
		return true;
	}

	default:
		break;
	}

	Vec s = vu_read(UNIT_VR0 + vs);
	Vec t = vu_read_element(vt, e);

	switch (op)
	{
	case VAND:
	case VNAND:
	case VOR:
	case VNOR:
	case VXOR:
	case VNXOR:
		vu_logical(op, vd, s, t);
		break;

	case VADD:
	case VSUB:
	case VADDC:
	case VSUBC:
	case VABS:
		vu_add_sub(op, vd, s, t);
		break;

	case VMRG:
	{
		// vd = VCC_LO ? vs : vt; VCO is cleared.
		Vec le = vu_read(UNIT_VCC_LO);
		Vec result = vtmp();
		uc.v_blendv_u8(result, t, s, le);
		if (vu_live(UNIT_VCO_HI) || vu_live(UNIT_VCO_LO))
		{
			Vec zero = vu_zero();
			bind_if_live(UNIT_VCO_HI, zero);
			bind_if_live(UNIT_VCO_LO, zero);
		}
		bind_if_live(UNIT_VR0 + vd, result);
		bind_if_live(UNIT_ACC_LO, result);
		break;
	}

	default:
		// Reserved encodings: the low accumulator slice takes vs + vt
		// (wrapping), vd is cleared.
		if (vu_live(UNIT_ACC_LO))
		{
			Vec sum = vtmp();
			uc.v_add_i16(sum, s, t);
			vu_bind(UNIT_ACC_LO, sum);
		}
		bind_if_live(UNIT_VR0 + vd, vu_zero());
		break;
	}
	return true;
}

bool BlockCompiler::emit_cop2_inline(uint32_t)
{
	return false;
}

bool BlockCompiler::emit_lwc2_inline(uint32_t)
{
	return false;
}

bool BlockCompiler::emit_swc2_inline(uint32_t)
{
	return false;
}
} // namespace JIT
} // namespace RSP
