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

	auto call = [this, helper, rt, e, offset, rs] {
		InvokeNode *node = invoke(reinterpret_cast<const void *>(helper),
		                          FuncSignature::build<void, CPUState *, unsigned, unsigned, int, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(e));
		node->set_arg(3, Imm(offset));
		node->set_arg(4, Imm(rs));
	};

	if (level.inline_vu)
	{
		begin_vu_instruction();
		if (emit_lwc2_inline(instr, call))
		{
			end_vu_instruction(i);
			return;
		}
	}

	sr_store(rs);
	before_helper(i);
	call();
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

	auto call = [this, helper, rt, e, offset, rs] {
		InvokeNode *node = invoke(reinterpret_cast<const void *>(helper),
		                          FuncSignature::build<void, CPUState *, unsigned, unsigned, int, unsigned>());
		node->set_arg(0, st);
		node->set_arg(1, Imm(rt));
		node->set_arg(2, Imm(e));
		node->set_arg(3, Imm(offset));
		node->set_arg(4, Imm(rs));
	};

	if (level.inline_vu)
	{
		begin_vu_instruction();
		if (emit_swc2_inline(instr, call))
		{
			end_vu_instruction(i);
			return;
		}
	}

	sr_store(rs);
	before_helper(i);
	call();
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

// VLT, VEQ, VNE, VGE (vcmp.h): VCC_LO = the comparison, which also picks vd
// from vs or vt. VCO_HI is the "not equal" and VCO_LO the "sign" of an
// earlier VSUBC or VCH. VCC_HI and VCO are cleared.
void BlockCompiler::vu_compare(unsigned op, unsigned vd, const Vec &vs, const Vec &vt)
{
	Vec eq = vu_read(UNIT_VCO_HI);
	Vec sign = vu_read(UNIT_VCO_LO);
	Vec equal = vtmp();
	Vec le = vtmp();
	uc.v_cmp_eq_i16(equal, vs, vt);

	switch (op)
	{
	case VLT:
	{
		Vec lt = vtmp();
		Vec tie = vtmp();
		uc.v_cmp_lt_i16(lt, vs, vt);
		uc.v_and_i32(tie, eq, equal);
		uc.v_and_i32(tie, sign, tie);
		uc.v_or_i32(le, lt, tie);
		break;
	}

	case VEQ:
		uc.v_andn_i32(le, eq, equal);
		break;

	case VNE:
	{
		Vec nequal = vtmp();
		uc.v_cmp_eq_i16(nequal, equal, vu_zero());
		uc.v_and_i32(le, eq, equal);
		uc.v_or_i32(le, le, nequal);
		break;
	}

	default: // VGE
	{
		Vec gt = vtmp();
		Vec eqsign = vtmp();
		Vec tie = vtmp();
		uc.v_cmp_gt_i16(gt, vs, vt);
		uc.v_and_i32(eqsign, eq, sign);
		uc.v_andn_i32(tie, eqsign, equal);
		uc.v_or_i32(le, gt, tie);
		break;
	}
	}

	if (vu_live(UNIT_VR0 + vd) || vu_live(UNIT_ACC_LO))
	{
		Vec result = vtmp();
		uc.v_blendv_u8(result, vt, vs, le);
		bind_if_live(UNIT_VR0 + vd, result);
		bind_if_live(UNIT_ACC_LO, result);
	}
	if (vu_live(UNIT_VCC_HI) || vu_live(UNIT_VCO_HI) || vu_live(UNIT_VCO_LO))
	{
		Vec zero = vu_zero();
		bind_if_live(UNIT_VCC_HI, zero);
		bind_if_live(UNIT_VCO_HI, zero);
		bind_if_live(UNIT_VCO_LO, zero);
	}
	bind_if_live(UNIT_VCC_LO, le);
}

// VCH, VCL, VCR (vch.h, vcl.h, vcr.h): clip tests. Every mask here is a
// whole-lane flag, so v_blendv_u8 is the same select at every level.
void BlockCompiler::vu_clip(unsigned op, unsigned vd, const Vec &vs, const Vec &vt)
{
	Vec zero = vu_zero();
	Vec ge = vtmp();
	Vec le = vtmp();
	Vec result = vtmp();

	if (op == VCH)
	{
		// sign: vs and vt have different signs; vt is negated (two's
		// complement) where they do.
		Vec sign = vtmp();
		Vec negvt = vtmp();
		Vec diff = vtmp();
		Vec diff_zero = vtmp();
		Vec vt_neg = vtmp();
		Vec diff_gtz = vtmp();
		Vec diff_gez = vtmp();
		Vec diff_lez = vtmp();
		uc.v_xor_i32(sign, vs, vt);
		uc.v_cmp_lt_i16(sign, sign, zero);
		uc.v_xor_i32(negvt, vt, sign);
		uc.v_sub_i16(negvt, negvt, sign);
		uc.v_sub_i16(diff, vs, negvt);
		uc.v_cmp_eq_i16(diff_zero, diff, zero);
		uc.v_cmp_lt_i16(vt_neg, vt, zero);
		uc.v_cmp_gt_i16(diff_gtz, diff, zero);
		uc.v_or_i32(diff_gez, diff_gtz, diff_zero);
		uc.v_cmp_eq_i16(diff_lez, zero, diff_gtz);
		uc.v_blendv_u8(ge, diff_gez, vt_neg, sign);
		uc.v_blendv_u8(le, vt_neg, diff_lez, sign);

		Vec vce = vtmp();
		uc.v_cmp_eq_i16(vce, diff, sign);
		uc.v_and_i32(vce, vce, sign);
		if (vu_live(UNIT_VCO_HI))
		{
			Vec ne = vtmp();
			uc.v_or_i32(ne, diff_zero, vce);
			uc.v_cmp_eq_i16(ne, ne, zero);
			vu_bind(UNIT_VCO_HI, ne);
		}
		if (vu_live(UNIT_VR0 + vd) || vu_live(UNIT_ACC_LO))
		{
			Vec select = vtmp();
			uc.v_blendv_u8(select, ge, le, sign);
			uc.v_blendv_u8(result, vs, negvt, select);
		}
		bind_if_live(UNIT_VCO_LO, sign);
		bind_if_live(UNIT_VCE, vce);
	}
	else if (op == VCL)
	{
		// Reads the flags of the VCH before it: keeps the old le where
		// sign && eq, the old ge where sign || eq.
		Vec old_ge = vu_read(UNIT_VCC_HI);
		Vec old_le = vu_read(UNIT_VCC_LO);
		Vec eq = vu_read(UNIT_VCO_HI);
		Vec sign = vu_read(UNIT_VCO_LO);
		Vec vce = vu_read(UNIT_VCE);

		Vec negvt = vtmp();
		Vec diff = vtmp();
		Vec ncarry = vtmp();
		Vec nvce = vtmp();
		Vec diff_zero = vtmp();
		uc.v_xor_i32(negvt, vt, sign);
		uc.v_sub_i16(negvt, negvt, sign);
		uc.v_sub_i16(diff, vs, negvt);
		uc.v_adds_u16(ncarry, vs, vt);
		uc.v_cmp_eq_i16(ncarry, diff, ncarry);
		uc.v_cmp_eq_i16(nvce, vce, zero);
		uc.v_cmp_eq_i16(diff_zero, diff, zero);

		Vec case1 = vtmp();
		Vec case2 = vtmp();
		Vec le_eq = vtmp();
		uc.v_and_i32(case1, diff_zero, ncarry);
		uc.v_and_i32(case1, nvce, case1);
		uc.v_or_i32(case2, diff_zero, ncarry);
		uc.v_and_i32(case2, vce, case2);
		uc.v_or_i32(le_eq, case1, case2);

		Vec ge_eq = vtmp();
		uc.v_subs_u16(ge_eq, vt, vs);
		uc.v_cmp_eq_i16(ge_eq, ge_eq, zero);

		Vec do_le = vtmp();
		Vec do_ge = vtmp();
		uc.v_andn_i32(do_le, eq, sign);
		uc.v_blendv_u8(le, old_le, le_eq, do_le);
		uc.v_or_i32(do_ge, sign, eq);
		uc.v_blendv_u8(ge, ge_eq, old_ge, do_ge);

		if (vu_live(UNIT_VR0 + vd) || vu_live(UNIT_ACC_LO))
		{
			Vec select = vtmp();
			uc.v_blendv_u8(select, ge, le, sign);
			uc.v_blendv_u8(result, vs, negvt, select);
		}
	}
	else // VCR
	{
		// vt is negated in ones' complement where the signs differ.
		Vec sign = vtmp();
		Vec t = vtmp();
		Vec notvt = vtmp();
		uc.v_xor_i32(sign, vs, vt);
		uc.v_srai_i16(sign, sign, 15);
		uc.v_and_i32(t, vs, sign);
		uc.v_add_i16(t, t, vt);
		uc.v_srai_i16(le, t, 15);
		Vec u = vtmp();
		uc.v_or_i32(u, vs, sign);
		uc.v_min_i16(u, u, vt);
		uc.v_cmp_eq_i16(ge, u, vt);
		uc.v_xor_i32(notvt, vt, sign);
		if (vu_live(UNIT_VR0 + vd) || vu_live(UNIT_ACC_LO))
		{
			Vec select = vtmp();
			uc.v_blendv_u8(select, ge, le, sign);
			uc.v_blendv_u8(result, vs, notvt, select);
		}
	}

	if (op != VCH)
	{
		bind_if_live(UNIT_VCO_HI, zero);
		bind_if_live(UNIT_VCO_LO, zero);
		bind_if_live(UNIT_VCE, zero);
	}
	bind_if_live(UNIT_VCC_HI, ge);
	bind_if_live(UNIT_VCC_LO, le);
	bind_if_live(UNIT_VR0 + vd, result);
	bind_if_live(UNIT_ACC_LO, result);
}

// acc + value, wrapping. `overflow` becomes 0xffff where the unsigned sum
// wrapped: the carry the next accumulator slice takes.
Vec BlockCompiler::vu_carry_add(const Vec &acc, const Vec &value, const Vec &zero, Vec &overflow)
{
	Vec sum = vtmp();
	Vec sat = vtmp();
	overflow = vtmp();
	uc.v_adds_u16(sat, acc, value);
	uc.v_add_i16(sum, acc, value);
	uc.v_cmp_eq_i16(overflow, sum, sat);
	uc.v_cmp_eq_i16(overflow, overflow, zero);
	return sum;
}

// The accumulator's bits 31..16, saturated to 16 signed bits (clamp.h,
// rsp_sclamp_acc_tomd).
Vec BlockCompiler::vu_signed_clamp(const Vec &md, const Vec &hi)
{
	Vec low = vtmp();
	Vec high = vtmp();
	Vec result = vtmp();
	uc.v_interleave_lo_u16(low, md, hi);
	uc.v_interleave_hi_u16(high, md, hi);
	uc.v_packs_i32_i16(result, low, high);
	return result;
}

// The low slice where HI is the sign extension of MD, else 0x0000 for a
// negative accumulator and 0xffff for a positive one (clamp.h,
// rsp_uclamp_acc).
Vec BlockCompiler::vu_unsigned_clamp(const Vec &lo, const Vec &md, const Vec &hi, const Vec &zero)
{
	Vec hi_negative = vtmp();
	Vec md_negative = vtmp();
	Vec hi_check = vtmp();
	Vec md_check = vtmp();
	Vec keep = vtmp();
	Vec clamped = vtmp();
	Vec result = vtmp();
	uc.v_srai_i16(hi_negative, hi, 15);
	uc.v_srai_i16(md_negative, md, 15);
	uc.v_cmp_eq_i16(hi_check, hi_negative, hi);
	uc.v_cmp_eq_i16(md_check, hi_negative, md_negative);
	uc.v_and_i32(keep, md_check, hi_check);
	uc.v_cmp_eq_i16(clamped, hi_negative, zero);
	uc.v_blendv_u8(result, clamped, lo, keep);
	return result;
}

// VMULF, VMULU, VMUDL, VMUDM, VMUDN, VMUDH (vmul.h, vmull.h, vmulm.h,
// vmuln.h, vmulh.h): the product replaces the accumulator.
void BlockCompiler::vu_multiply(unsigned op, unsigned vd, const Vec &vs, const Vec &vt)
{
	Vec zero = vu_zero();
	Vec acc_lo, acc_md, acc_hi, result;

	switch (op)
	{
	case VMULF:
	case VMULU:
	{
		// (vs * vt * 2 + 0x8000) in 48 bits. 0x8000 * 0x8000 is the corner
		// the eq and neg terms handle.
		Vec lo = vtmp();
		Vec hi = vtmp();
		Vec sign1 = vtmp();
		Vec sign2 = vtmp();
		Vec doubled = vtmp();
		Vec round = vtmp();
		uc.v_mul_i16(lo, vs, vt);
		uc.v_srli_u16(sign1, lo, 15);
		uc.v_add_i16(doubled, lo, lo);
		uc.v_mulh_i16(hi, vs, vt);
		uc.v_srli_u16(sign2, doubled, 15);
		if (vu_live(UNIT_ACC_LO))
		{
			uc.v_slli_i16(round, vu_ones(), 15);
			acc_lo = vtmp();
			uc.v_add_i16(acc_lo, round, doubled);
		}
		uc.v_add_i16(sign1, sign1, sign2);
		uc.v_slli_i16(hi, hi, 1);
		Vec eq = vtmp();
		Vec neg = vtmp();
		acc_md = vtmp();
		acc_hi = vtmp();
		result = vtmp();
		uc.v_cmp_eq_i16(eq, vs, vt);
		uc.v_add_i16(acc_md, hi, sign1);
		uc.v_srai_i16(neg, acc_md, 15);
		uc.v_andn_i32(acc_hi, eq, neg);
		if (op == VMULU)
		{
			Vec t = vtmp();
			uc.v_or_i32(t, acc_md, neg);
			uc.v_andn_i32(result, acc_hi, t);
		}
		else
		{
			Vec t = vtmp();
			uc.v_and_i32(t, eq, neg);
			uc.v_add_i16(result, acc_md, t);
		}
		break;
	}

	case VMUDL:
		// Unsigned high half of the product into the low slice.
		result = vtmp();
		uc.v_mulh_u16(result, vs, vt);
		acc_lo = result;
		acc_md = zero;
		acc_hi = zero;
		break;

	case VMUDM:
	case VMUDN:
	{
		// Signed by unsigned: the unsigned high half, corrected by the
		// unsigned operand where the signed one is negative. VMUDM's vs is
		// signed, VMUDN's vt.
		const Vec &is_signed = op == VMUDM ? vs : vt;
		const Vec &is_unsigned = op == VMUDM ? vt : vs;
		Vec lo = vtmp();
		Vec hi = vtmp();
		Vec sign = vtmp();
		Vec fix = vtmp();
		uc.v_mul_i16(lo, vs, vt);
		uc.v_mulh_u16(hi, vs, vt);
		uc.v_srai_i16(sign, is_signed, 15);
		uc.v_and_i32(fix, is_unsigned, sign);
		uc.v_sub_i16(hi, hi, fix);
		acc_lo = lo;
		acc_md = hi;
		if (vu_live(UNIT_ACC_HI))
		{
			acc_hi = vtmp();
			uc.v_srai_i16(acc_hi, hi, 15);
		}
		result = op == VMUDM ? hi : lo;
		break;
	}

	default: // VMUDH
	{
		Vec lo = vtmp();
		Vec hi = vtmp();
		uc.v_mul_i16(lo, vs, vt);
		uc.v_mulh_i16(hi, vs, vt);
		acc_lo = zero;
		acc_md = lo;
		acc_hi = hi;
		if (vu_live(UNIT_VR0 + vd))
			result = vu_signed_clamp(lo, hi);
		break;
	}
	}

	if (vu_live(UNIT_ACC_LO))
		vu_bind(UNIT_ACC_LO, acc_lo);
	if (vu_live(UNIT_ACC_MD))
		vu_bind(UNIT_ACC_MD, acc_md);
	if (vu_live(UNIT_ACC_HI))
		vu_bind(UNIT_ACC_HI, acc_hi);
	if (vu_live(UNIT_VR0 + vd))
		vu_bind(UNIT_VR0 + vd, result);
}

// VMACF, VMACU, VMADL, VMADM, VMADN, VMADH (vmac.h, vmull.h, vmulm.h,
// vmuln.h, vmulh.h): the product is added to the 48-bit accumulator, slice
// by slice with the carries of each chain as the helper computes them.
void BlockCompiler::vu_multiply_accumulate(unsigned op, unsigned vd, const Vec &vs, const Vec &vt)
{
	// VMADH leaves the low slice alone and does not read it.
	Vec acc_lo = op == VMADH ? Vec() : vu_read(UNIT_ACC_LO);
	Vec acc_md = vu_read(UNIT_ACC_MD);
	Vec acc_hi = vu_read(UNIT_ACC_HI);
	Vec zero = vu_zero();
	Vec overflow;
	Vec new_lo, new_md, new_hi, result;
	bool want_vd = vu_live(UNIT_VR0 + vd);

	switch (op)
	{
	case VMACF:
	case VMACU:
	{
		// The product doubled, as lo, md and a sign-extended hi.
		Vec lo = vtmp();
		Vec hi = vtmp();
		Vec md = vtmp();
		Vec carry = vtmp();
		uc.v_mul_i16(lo, vs, vt);
		uc.v_mulh_i16(hi, vs, vt);
		uc.v_slli_i16(md, hi, 1);
		uc.v_srli_u16(carry, lo, 15);
		uc.v_srai_i16(hi, hi, 15);
		uc.v_or_i32(md, md, carry);
		uc.v_slli_i16(lo, lo, 1);

		new_lo = vu_carry_add(acc_lo, lo, zero, overflow);
		// A carry into an md of 0xffff carries on into hi.
		Vec md_zero = vtmp();
		uc.v_sub_i16(md, md, overflow);
		uc.v_cmp_eq_i16(md_zero, md, zero);
		uc.v_and_i32(md_zero, md_zero, overflow);
		uc.v_sub_i16(hi, hi, md_zero);

		new_md = vu_carry_add(acc_md, md, zero, overflow);
		new_hi = vtmp();
		uc.v_add_i16(new_hi, acc_hi, hi);
		uc.v_sub_i16(new_hi, new_hi, overflow);

		if (want_vd && op == VMACU)
		{
			Vec hi_negative = vtmp();
			Vec md_negative = vtmp();
			Vec positive = vtmp();
			Vec t = vtmp();
			result = vtmp();
			uc.v_srai_i16(hi_negative, new_hi, 15);
			uc.v_srai_i16(md_negative, new_md, 15);
			uc.v_or_i32(t, md_negative, new_md);
			uc.v_cmp_gt_i16(positive, new_hi, zero);
			uc.v_andn_i32(t, hi_negative, t);
			uc.v_or_i32(result, positive, t);
		}
		else if (want_vd)
			result = vu_signed_clamp(new_md, new_hi);
		break;
	}

	case VMADL:
	{
		// The unsigned high half of the product into lo; its carry ripples
		// up as +1. Unsigned, so nothing borrows.
		Vec hi = vtmp();
		uc.v_mulh_u16(hi, vs, vt);
		new_lo = vu_carry_add(acc_lo, hi, zero, overflow);
		Vec one = vtmp();
		uc.v_sub_i16(one, zero, overflow);
		new_md = vu_carry_add(acc_md, one, zero, overflow);
		new_hi = vtmp();
		uc.v_sub_i16(new_hi, acc_hi, overflow);
		if (want_vd)
			result = vu_unsigned_clamp(new_lo, new_md, new_hi, zero);
		break;
	}

	case VMADM:
	case VMADN:
	{
		// Signed by unsigned as in VMUDM and VMUDN; the carry out of lo
		// cannot pass bit 32, so it joins the product's high half.
		const Vec &is_signed = op == VMADM ? vs : vt;
		const Vec &is_unsigned = op == VMADM ? vt : vs;
		Vec lo = vtmp();
		Vec hi = vtmp();
		Vec sign = vtmp();
		Vec fix = vtmp();
		uc.v_mul_i16(lo, vs, vt);
		uc.v_mulh_u16(hi, vs, vt);
		uc.v_srai_i16(sign, is_signed, 15);
		uc.v_and_i32(fix, is_unsigned, sign);
		uc.v_sub_i16(hi, hi, fix);

		new_lo = vu_carry_add(acc_lo, lo, zero, overflow);
		uc.v_sub_i16(hi, hi, overflow);
		new_md = vu_carry_add(acc_md, hi, zero, overflow);
		Vec hi_sign = vtmp();
		new_hi = vtmp();
		uc.v_srai_i16(hi_sign, hi, 15);
		uc.v_add_i16(new_hi, acc_hi, hi_sign);
		uc.v_sub_i16(new_hi, new_hi, overflow);
		if (want_vd)
			result = op == VMADM ? vu_signed_clamp(new_md, new_hi) : vu_unsigned_clamp(new_lo, new_md, new_hi, zero);
		break;
	}

	default: // VMADH
	{
		Vec lo = vtmp();
		Vec hi = vtmp();
		uc.v_mul_i16(lo, vs, vt);
		uc.v_mulh_i16(hi, vs, vt);
		new_md = vu_carry_add(acc_md, lo, zero, overflow);
		uc.v_sub_i16(hi, hi, overflow);
		new_hi = vtmp();
		uc.v_add_i16(new_hi, acc_hi, hi);
		if (want_vd)
			result = vu_signed_clamp(new_md, new_hi);
		break;
	}
	}

	if (op != VMADH)
		bind_if_live(UNIT_ACC_LO, new_lo);
	bind_if_live(UNIT_ACC_MD, new_md);
	bind_if_live(UNIT_ACC_HI, new_hi);
	if (want_vd)
		vu_bind(UNIT_VR0 + vd, result);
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
	case VLT:
	case VEQ:
	case VNE:
	case VGE:
	case VCH:
	case VCL:
	case VCR:
	case VMULF:
	case VMULU:
	case VMUDL:
	case VMUDM:
	case VMUDN:
	case VMUDH:
	case VMACF:
	case VMACU:
	case VMADL:
	case VMADM:
	case VMADN:
	case VMADH:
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

	case VLT:
	case VEQ:
	case VNE:
	case VGE:
		vu_compare(op, vd, s, t);
		break;

	case VCH:
	case VCL:
	case VCR:
		vu_clip(op, vd, s, t);
		break;

	case VMULF:
	case VMULU:
	case VMUDL:
	case VMUDM:
	case VMUDN:
	case VMUDH:
		vu_multiply(op, vd, s, t);
		break;

	case VMACF:
	case VMACU:
	case VMADL:
	case VMADM:
	case VMADN:
	case VMADH:
		vu_multiply_accumulate(op, vd, s, t);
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

// Sign-extends the low 16 bits of `value` into scalar register rt.
void BlockCompiler::sr_write_i16(unsigned rt, const Gp &value)
{
	Gp dst = sr_write(rt);
	uc.shl(dst, value, Imm(16));
	uc.sar(dst, dst, Imm(16));
}

// MFC2 and MTC2 with an even element, CFC2, CTC2. An odd element moves
// bytes across two lanes; that stays with the helper.
bool BlockCompiler::emit_cop2_inline(uint32_t instr)
{
	unsigned rd = (instr >> 11) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned rt = (instr >> 16) & 31;
	unsigned e = (instr >> 7) & 15;

	switch (rs)
	{
	case 000: // MFC2: lane e/2 of vd, sign-extended. Never writes r0.
	{
		if (e & 1)
			return false;
		if (rt == 0)
			return true;
		Gp value = uc.new_gp32("lane");
		uc.s_extract_u16(value, vu_read(UNIT_VR0 + rd), e >> 1);
		sr_write_i16(rt, value);
		return true;
	}

	case 004: // MTC2: lane e/2 of vd takes the low 16 bits of rt.
	{
		if (e & 1)
			return false;
		if (!vu_live(UNIT_VR0 + rd))
			return true;
		Gp value = sr_read(rt);
		Vec merged = vtmp();
		uc.v_mov(merged, vu_read(UNIT_VR0 + rd));
		uc.s_insert_u16(merged, value, e >> 1);
		vu_bind(UNIT_VR0 + rd, merged);
		return true;
	}

	case 002: // CFC2: bit i is lane i of the low half, bit 8 + i lane i of the high half.
	{
		if (rt == 0)
			return true;
		Vec lo, hi;
		switch (rd & 3)
		{
		case 0:
			lo = vu_read(UNIT_VCO_LO);
			hi = vu_read(UNIT_VCO_HI);
			break;
		case 1:
			lo = vu_read(UNIT_VCC_LO);
			hi = vu_read(UNIT_VCC_HI);
			break;
		default:
			// VCE's high half is not a unit; the helper reads it from memory.
			lo = vu_read(UNIT_VCE);
			hi = vtmp();
			uc.v_loada128(hi, mem_ptr(st, unit_offset(UNIT_VCE) - 16));
			break;
		}

		// No portable movemask: give each lane its bit, then OR the lanes.
		Vec bits = vtmp();
		Vec low = vtmp();
		Vec high = vtmp();
		Vec fold = vtmp();
		uc.v_loada128(bits, const_ptr(offsetof(Constants, lane_bit)));
		uc.v_and_i32(low, lo, bits);
		uc.v_and_i32(high, hi, bits);
		uc.v_slli_i16(high, high, 8);
		uc.v_or_i32(low, low, high);
		for (unsigned bytes = 8; bytes >= 2; bytes >>= 1)
		{
			uc.v_srlb_u128(fold, low, bytes);
			uc.v_or_i32(low, low, fold);
		}
		Gp value = uc.new_gp32("flags");
		uc.s_extract_u16(value, low, 0);
		sr_write_i16(rt, value);
		return true;
	}

	default: // CTC2: the low 16 bits of rt, 8 for VCE, one bit per lane.
	{
		unsigned control = rd & 3;
		unsigned lo_unit = control == 0 ? UNIT_VCO_LO : control == 1 ? UNIT_VCC_LO : UNIT_VCE;
		unsigned hi_unit = control == 0 ? UNIT_VCO_HI : UNIT_VCC_HI;
		Gp value = sr_read(rt);
		Vec bits = vtmp();
		Vec spread = vtmp();
		uc.v_loada128(bits, const_ptr(offsetof(Constants, lane_bit)));
		uc.v_broadcast_u16(spread, value);

		if (vu_live(lo_unit))
		{
			Vec lo = vtmp();
			uc.v_and_i32(lo, spread, bits);
			uc.v_cmp_eq_i16(lo, lo, bits);
			vu_bind(lo_unit, lo);
		}

		if (control >= 2)
		{
			// The helper clears VCE's high half in memory; nothing caches it.
			uc.v_storea128(mem_ptr(st, unit_offset(UNIT_VCE) - 16), vu_zero());
		}
		else if (vu_live(hi_unit))
		{
			Vec hi = vtmp();
			uc.v_srli_u16(hi, spread, 8);
			uc.v_and_i32(hi, hi, bits);
			uc.v_cmp_eq_i16(hi, hi, bits);
			vu_bind(hi_unit, hi);
		}
		return true;
	}
	}
}

// DMEM holds big-endian words in host order. An aligned run of halfwords
// therefore reaches the vector lanes with the two 16-bit halves of each
// 32-bit word swapped; this swap is its own inverse.
Vec BlockCompiler::vu_swap_halves(const Vec &value)
{
	Vec swapped = vtmp();
	uc.v_swizzle_lo_u16x4(swapped, value, swizzle(2, 3, 0, 1));
	uc.v_swizzle_hi_u16x4(swapped, swapped, swizzle(2, 3, 0, 1));
	return swapped;
}

// The access size an LWC2/SWC2 offset is scaled by, and the alignment the
// inline path needs, for the forms with an inline path; 0 for the others.
// See rsp/ls.cpp for the scales.
struct VectorAccess
{
	unsigned scale;
	unsigned align;
};

static VectorAccess vector_access(unsigned opcode, unsigned e)
{
	switch (opcode)
	{
	case 1: // LSV, SSV
		return { 2, (e & 1) ? 0u : 2u };
	case 2: // LLV, SLV
		return { 4, (e & 1) ? 0u : 4u };
	case 3: // LDV, SDV
		return { 8, (e == 0 || e == 8) ? 8u : 0u };
	case 4: // LQV, SQV
		return { 16, e == 0 ? 16u : 0u };
	case 6: // LPV, SPV
	case 7: // LUV, SUV
		return { 8, e == 0 ? 8u : 0u };
	default:
		return { 0, 0 };
	}
}

// The vector loads and stores whose address is aligned run inline; the
// rest (a misaligned address, which may also wrap at the end of DMEM) run
// the C helper on a cold path. The helper reads sr[base] and the vector
// register from memory, so the cold path stores them first if they are
// dirty, and a load reloads the register from memory into the same host
// register the inline path writes.
void BlockCompiler::emit_vector_memory(uint32_t instr, bool store, const Fallback &fallback)
{
	unsigned rt = (instr >> 16) & 31;
	unsigned rs = (instr >> 21) & 31;
	unsigned opcode = (instr >> 11) & 31;
	unsigned e = (instr >> 7) & 15;
	int offset = int(int16_t(instr << 9)) >> 9;
	VectorAccess access = vector_access(opcode, e);
	unsigned vt = UNIT_VR0 + rt;

	Gp address = dmem_address(sr_read(rs), offset * int(access.scale));
	// Loads that replace only some lanes, and every store, need the old value.
	bool whole = !store && (opcode == 4 || opcode == 6 || opcode == 7);
	Vec old = whole ? Vec() : vu_read(vt);

	Gp dirty_base = (sdirty & (1u << rs)) ? sreg[rs] : Gp();
	Vec dirty_vt = (vslot[vt].valid && vslot[vt].dirty) ? vslot[vt].reg : Vec();
	int32_t base_offset = int32_t(offsetof(CPUState, sr) + 4 * rs);

	Label slow = uc.new_label();
	Label done = uc.new_label();
	Vec result = store ? Vec() : vtmp();
	uc.j(slow, test_nz(address, Imm(access.align - 1)));

	if (!store)
	{
		switch (opcode)
		{
		case 1: // LSV: lane e/2
		{
			Gp flipped = uc.new_gp32("flipped");
			Gp value = uc.new_gp32("value");
			uc.xor_(flipped, address, Imm(2));
			uc.load_u16(value, dmem_ptr(flipped));
			uc.v_mov(result, old);
			uc.s_insert_u16(result, value, e >> 1);
			break;
		}

		case 2: // LLV: lanes e/2 and e/2 + 1, the second dropped past lane 7
		{
			Gp value = uc.new_gp32("value");
			Gp high = uc.new_gp32("high");
			uc.load_u32(value, dmem_ptr(address));
			uc.shr(high, value, Imm(16));
			uc.v_mov(result, old);
			uc.s_insert_u16(result, high, e >> 1);
			if (e < 14)
				uc.s_insert_u16(result, value, (e >> 1) + 1);
			break;
		}

		case 3: // LDV: lanes 0..3 or 4..7
		{
			Vec loaded = vtmp();
			uc.v_loadu64(loaded, dmem_ptr(address));
			Vec lanes = vu_swap_halves(loaded);
			if (e == 0)
			{
				Vec mask = vtmp();
				uc.v_loada128(mask, const_ptr(offsetof(Constants, lane_mask) + 4 * sizeof(uint16_t[8])));
				uc.v_blendv_u8(result, old, lanes, mask);
			}
			else
				uc.v_interleave_lo_u64(result, old, lanes);
			break;
		}

		case 4: // LQV: the whole register
		{
			Vec loaded = vtmp();
			uc.v_loadu128(loaded, dmem_ptr(address));
			uc.v_swizzle_lo_u16x4(result, loaded, swizzle(2, 3, 0, 1));
			uc.v_swizzle_hi_u16x4(result, result, swizzle(2, 3, 0, 1));
			break;
		}

		default: // LPV, LUV: byte i into the top of lane i (LUV: one bit lower)
		{
			// Bytes in host order, each in the high half of a lane, then the
			// four lanes of each word reversed (DMEM byte a is host byte a ^ 3).
			Vec loaded = vtmp();
			Vec bytes = vtmp();
			uc.v_loadu64(loaded, dmem_ptr(address));
			uc.v_interleave_lo_u8(bytes, vu_zero(), loaded);
			uc.v_swizzle_lo_u16x4(bytes, bytes, swizzle(0, 1, 2, 3));
			if (opcode == 6)
				uc.v_swizzle_hi_u16x4(result, bytes, swizzle(0, 1, 2, 3));
			else
			{
				uc.v_swizzle_hi_u16x4(bytes, bytes, swizzle(0, 1, 2, 3));
				uc.v_srli_u16(result, bytes, 1);
			}
			break;
		}
		}
	}
	else
	{
		switch (opcode)
		{
		case 1: // SSV: lane e/2
		{
			Gp flipped = uc.new_gp32("flipped");
			Gp value = uc.new_gp32("value");
			uc.xor_(flipped, address, Imm(2));
			uc.s_extract_u16(value, old, e >> 1);
			uc.store_u16(dmem_ptr(flipped), value);
			break;
		}

		case 2: // SLV: lanes e/2 and e/2 + 1, wrapping from lane 7 to lane 0
		{
			Gp high = uc.new_gp32("high");
			Gp low = uc.new_gp32("low");
			uc.s_extract_u16(high, old, e >> 1);
			uc.s_extract_u16(low, old, ((e >> 1) + 1) & 7);
			uc.shl(high, high, Imm(16));
			uc.or_(high, high, low);
			uc.store_u32(dmem_ptr(address), high);
			break;
		}

		case 3: // SDV: lanes 0..3 or 4..7
		{
			Vec lanes = old;
			if (e == 8)
			{
				lanes = vtmp();
				uc.v_srlb_u128(lanes, old, 8);
			}
			uc.v_storeu64(dmem_ptr(address), vu_swap_halves(lanes));
			break;
		}

		case 4: // SQV: the whole register
			uc.v_storeu128(dmem_ptr(address), vu_swap_halves(old));
			break;

		default: // SPV, SUV: bits 15..8 (SPV) or 14..7 (SUV) of each lane
		{
			// Lanes reversed within each word first, so packing them to bytes
			// gives host byte order (DMEM byte a is host byte a ^ 3).
			Vec bytes = vtmp();
			Vec packed = vtmp();
			if (opcode == 6)
				uc.v_srli_u16(bytes, old, 8);
			else
			{
				Vec low_byte = vtmp();
				uc.v_srli_u16(low_byte, vu_ones(), 8);
				uc.v_srli_u16(bytes, old, 7);
				uc.v_and_i32(bytes, bytes, low_byte);
			}
			uc.v_swizzle_lo_u16x4(bytes, bytes, swizzle(0, 1, 2, 3));
			uc.v_swizzle_hi_u16x4(bytes, bytes, swizzle(0, 1, 2, 3));
			uc.v_packs_i16_u8(packed, bytes, bytes);
			uc.v_storeu64(dmem_ptr(address), packed);
			break;
		}
		}
	}
	uc.bind(done);

	deferred.push_back([this, slow, done, dirty_base, dirty_vt, base_offset, result, vt, fallback] {
		uc.bind(slow);
		if (dirty_base.is_valid())
			uc.store_u32(mem_ptr(st, base_offset), dirty_base);
		if (dirty_vt.is_valid())
			uc.v_storea128(mem_ptr(st, unit_offset(vt)), dirty_vt);
		fallback();
		if (result.is_valid())
			uc.v_loada128(result, mem_ptr(st, unit_offset(vt)));
		uc.j(done);
	});

	if (!store)
		vu_bind(vt, result);
}

bool BlockCompiler::emit_lwc2_inline(uint32_t instr, const Fallback &fallback)
{
	unsigned rt = (instr >> 16) & 31;
	unsigned opcode = (instr >> 11) & 31;
	unsigned e = (instr >> 7) & 15;
	if (vector_access(opcode, e).align == 0)
		return false;
	// A load with no reader of its result changes nothing.
	if (vu_live(UNIT_VR0 + rt))
		emit_vector_memory(instr, false, fallback);
	return true;
}

bool BlockCompiler::emit_swc2_inline(uint32_t instr, const Fallback &fallback)
{
	unsigned opcode = (instr >> 11) & 31;
	unsigned e = (instr >> 7) & 15;
	if (vector_access(opcode, e).align == 0)
		return false;
	emit_vector_memory(instr, true, fallback);
	return true;
}
} // namespace JIT
} // namespace RSP
