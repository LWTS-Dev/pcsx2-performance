// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <bit>
#include <ctime>

#include "iR3000A.h"
#include "IopMem.h"
#include "IopDma.h"
#include "IopGte.h"

#include "common/Console.h"

using namespace x86Emitter;

extern int g_psxWriteOk;
extern u32 g_psxMaxRecMem;

// R3000A instruction implementation
#define REC_FUNC(f) \
	static void rpsx##f() \
	{ \
		xMOV(ptr32[&psxRegs.code], (u32)psxRegs.code); \
		_psxFlushCall(FLUSH_EVERYTHING); \
		xFastCall(reinterpret_cast<void*>(psx##f)); \
		PSX_DEL_CONST(MIPS_Rt); \
		/*	branch = 2; */ \
	}

// Same as above but with a different naming convension (to avoid various rename)
#define REC_GTE_FUNC(f) \
	static void rgte##f() \
	{ \
		xMOV(ptr32[&psxRegs.code], (u32)psxRegs.code); \
		_psxFlushCall(FLUSH_EVERYTHING); \
		xFastCall(reinterpret_cast<void*>(gte##f)); \
		PSX_DEL_CONST(MIPS_Rt); \
		/*	branch = 2; */ \
	}

extern void psxLWL();
extern void psxLWR();
extern void psxSWL();
extern void psxSWR();

// TODO(Stenzek): Operate directly on mem when destination register is not live.
// Do we want aligned targets? Seems wasteful...
#ifdef PCSX2_DEBUG
#define x86SetJ32A x86SetJ32
#endif

static int rpsxAllocRegIfUsed(int reg, int mode)
{
	if (EEINST_USEDTEST(reg))
	{
		return _allocX86reg(X86TYPE_PSX, reg, mode);
	}
	else
	{
		return _checkX86reg(X86TYPE_PSX, reg, mode);
	}
}

static void rpsxMoveStoT(int info)
{
	if (EEREC_T == EEREC_S)
	{
		return;
	}

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister32(EEREC_T), xRegister32(EEREC_S));
	}
	else
	{
		xMOV(xRegister32(EEREC_T), ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
	}
}

static void rpsxMoveStoD(int info)
{
	if (EEREC_D == EEREC_S)
	{
		return;
	}

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
	}
	else
	{
		xMOV(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
	}
}

static void rpsxMoveTtoD(int info)
{
	if (EEREC_D == EEREC_T)
	{
		return;
	}

	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xMOV(xRegister32(EEREC_D), xRegister32(EEREC_T));
	}
	else
	{
		xMOV(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}
}

static void rpsxMoveSToECX(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(ecx, xRegister32(EEREC_S));
	}
	else
	{
		xMOV(ecx, ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
	}
}

static void rpsxCopyReg(int dest, int src)
{
	// try a simple rename first...
	const int roldsrc = _checkX86reg(X86TYPE_PSX, src, MODE_READ);
	if (roldsrc >= 0 && psxTryRenameReg(dest, src, roldsrc, 0, 0) >= 0)
	{
		return;
	}

	const int rdest = rpsxAllocRegIfUsed(dest, MODE_WRITE);
	if (PSX_IS_CONST1(src))
	{
		if (dest < 32)
		{
			g_psxConstRegs[dest] = g_psxConstRegs[src];
			PSX_SET_CONST(static_cast<u32>(dest));
		}
		else
		{
			if (rdest >= 0)
			{
				xMOV(xRegister32(rdest), g_psxConstRegs[src]);
			}
			else
			{
				xMOV(ptr32[&psxRegs.GPR.r[dest]], g_psxConstRegs[src]);
			}
		}

		return;
	}

	if (dest < 32)
	{
		PSX_DEL_CONST(dest);
	}

	const int rsrc = rpsxAllocRegIfUsed(src, MODE_READ);
	if (rsrc >= 0 && rdest >= 0)
	{
		xMOV(xRegister32(rdest), xRegister32(rsrc));
	}
	else if (rdest >= 0)
	{
		xMOV(xRegister32(rdest), ptr32[&psxRegs.GPR.r[src]]);
	}
	else if (rsrc >= 0)
	{
		xMOV(ptr32[&psxRegs.GPR.r[dest]], xRegister32(rsrc));
	}
	else
	{
		xMOV(eax, ptr32[&psxRegs.GPR.r[src]]);
		xMOV(ptr32[&psxRegs.GPR.r[dest]], eax);
	}
}

////
static void rpsxADDIU_const()
{
	g_psxConstRegs[MIPS_Rt] = g_psxConstRegs[MIPS_Rs] + MIPS_Imm;
}

static void rpsxADDIU_(int info)
{
	// Rt = Rs + Im
	rpsxMoveStoT(info);
	if (MIPS_Imm != 0)
	{
		xADD(xRegister32(EEREC_T), MIPS_Imm);
	}
}

PSXRECOMPILE_CONSTCODE1(ADDIU, XMMINFO_WRITET | XMMINFO_READS);

void rpsxADDI() { rpsxADDIU(); }

//// SLTI
static void rpsxSLTI_const()
{
	g_psxConstRegs[MIPS_Rt] = *(int*)&g_psxConstRegs[MIPS_Rs] < MIPS_Imm;
}

static void rpsxSLTI_(int info)
{
	const xRegister32 dreg((MIPS_Rt == MIPS_Rs) ? _allocX86reg(X86TYPE_TEMP, 0, 0) : EEREC_T);
	xXOR(dreg, dreg);

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xCMP(xRegister32(EEREC_S), MIPS_Imm);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], MIPS_Imm);
	}

	xSETL(xRegister8(dreg));

	if (dreg.GetId() != EEREC_T)
	{
		std::swap(x86regs[dreg.GetId()], x86regs[EEREC_T]);
		_freeX86reg(EEREC_T);
	}
}

PSXRECOMPILE_CONSTCODE1(SLTI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_NORENAME);

//// SLTIU
static void rpsxSLTIU_const()
{
	g_psxConstRegs[MIPS_Rt] = g_psxConstRegs[MIPS_Rs] < (u32)MIPS_Imm;
}

static void rpsxSLTIU_(int info)
{
	const xRegister32 dreg((MIPS_Rt == MIPS_Rs) ? _allocX86reg(X86TYPE_TEMP, 0, 0) : EEREC_T);
	xXOR(dreg, dreg);

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xCMP(xRegister32(EEREC_S), MIPS_Imm);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], MIPS_Imm);
	}

	xSETB(xRegister8(dreg));

	if (dreg.GetId() != EEREC_T)
	{
		std::swap(x86regs[dreg.GetId()], x86regs[EEREC_T]);
		_freeX86reg(EEREC_T);
	}
}

PSXRECOMPILE_CONSTCODE1(SLTIU, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_NORENAME);

enum class ImmediateLogic : u8
{
	And,
	Or,
	Xor
};
enum class Signedness : u8
{
	Unsigned,
	Signed
};
enum class ConstantSide : u8
{
	Left,
	Right
};
enum class ConstantSource : u8
{
	None,
	Left,
	Right
};

static void rpsxLogicalOpI(u64 info, ImmediateLogic op)
{
	if (MIPS_ImmU != 0)
	{
		rpsxMoveStoT(std::bit_cast<s32>(static_cast<u32>(info)));
		switch (op)
		{
			case ImmediateLogic::And:
				xAND(xRegister32(EEREC_T), MIPS_ImmU);
				break;
			case ImmediateLogic::Or:
				xOR(xRegister32(EEREC_T), MIPS_ImmU);
				break;
			case ImmediateLogic::Xor:
				xXOR(xRegister32(EEREC_T), MIPS_ImmU);
				break;

				jNO_DEFAULT
		}
	}
	else
	{
		if (op == ImmediateLogic::And)
		{
			xXOR(xRegister32(EEREC_T), xRegister32(EEREC_T));
		}
		else if (EEREC_T != EEREC_S)
		{
			rpsxMoveStoT(std::bit_cast<s32>(static_cast<u32>(info)));
		}
	}
}

//// ANDI
static void rpsxANDI_const()
{
	g_psxConstRegs[MIPS_Rt] = g_psxConstRegs[MIPS_Rs] & MIPS_ImmU;
}

static void rpsxANDI_(int info)
{
	rpsxLogicalOpI(info, ImmediateLogic::And);
}

PSXRECOMPILE_CONSTCODE1(ANDI, XMMINFO_WRITET | XMMINFO_READS);

//// ORI
static void rpsxORI_const()
{
	g_psxConstRegs[MIPS_Rt] = g_psxConstRegs[MIPS_Rs] | MIPS_ImmU;
}

static void rpsxORI_(int info)
{
	rpsxLogicalOpI(info, ImmediateLogic::Or);
}

PSXRECOMPILE_CONSTCODE1(ORI, XMMINFO_WRITET | XMMINFO_READS);

static void rpsxXORI_const()
{
	g_psxConstRegs[MIPS_Rt] = g_psxConstRegs[MIPS_Rs] ^ MIPS_ImmU;
}

static void rpsxXORI_(int info)
{
	rpsxLogicalOpI(info, ImmediateLogic::Xor);
}

PSXRECOMPILE_CONSTCODE1(XORI, XMMINFO_WRITET | XMMINFO_READS);

void rpsxLUI()
{
	if (!MIPS_Rt)
	{
		return;
	}
	_psxOnWriteReg(MIPS_Rt);
	_psxDeleteReg(MIPS_Rt, 0);
	PSX_SET_CONST(MIPS_Rt);
	g_psxConstRegs[MIPS_Rt] = psxRegs.code << 16u;
}

static void rpsxADDU_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rs] + g_psxConstRegs[MIPS_Rt];
}

static void rpsxADDU_consts(int info)
{
	const s32 cval = static_cast<s32>(g_psxConstRegs[MIPS_Rs]);
	rpsxMoveTtoD(info);
	if (cval != 0)
	{
		xADD(xRegister32(EEREC_D), cval);
	}
}

static void rpsxADDU_constt(int info)
{
	const s32 cval = static_cast<s32>(g_psxConstRegs[MIPS_Rt]);
	rpsxMoveStoD(info);
	if (cval != 0)
	{
		xADD(xRegister32(EEREC_D), cval);
	}
}

void rpsxADDU_(int info)
{
	if ((static_cast<u32>(info) & PROCESS_EE_S) && (static_cast<u32>(info) & PROCESS_EE_T))
	{
		if (EEREC_D == EEREC_S)
		{
			xADD(xRegister32(EEREC_D), xRegister32(EEREC_T));
		}
		else if (EEREC_D == EEREC_T)
		{
			xADD(xRegister32(EEREC_D), xRegister32(EEREC_S));
		}
		else
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
			xADD(xRegister32(EEREC_D), xRegister32(EEREC_T));
		}
	}
	else if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
		xADD(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}
	else if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xMOV(xRegister32(EEREC_D), xRegister32(EEREC_T));
		xADD(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
	}
	else
	{
		xMOV(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
		xADD(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}
}

PSXRECOMPILE_CONSTCODE0(ADDU, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

void rpsxADD() { rpsxADDU(); }

static void rpsxSUBU_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rs] - g_psxConstRegs[MIPS_Rt];
}

static void rpsxSUBU_consts(int info)
{
	// more complex because Rt can be Rd, and we're reversing the op
	const s32 sval = std::bit_cast<s32>(g_psxConstRegs[MIPS_Rs]);
	const xRegister32 dreg((MIPS_Rt == MIPS_Rd) ? eax.GetId() : EEREC_D);
	xMOV(dreg, sval);

	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xSUB(dreg, xRegister32(EEREC_T));
	}
	else
	{
		xSUB(dreg, ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}

	xMOV(xRegister32(EEREC_D), dreg);
}

static void rpsxSUBU_constt(int info)
{
	const s32 tval = std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt]);
	rpsxMoveStoD(info);
	if (tval != 0)
	{
		xSUB(xRegister32(EEREC_D), tval);
	}
}

static void rpsxSUBU_(int info)
{
	// Rd = Rs - Rt
	if (MIPS_Rs == MIPS_Rt)
	{
		xXOR(xRegister32(EEREC_D), xRegister32(EEREC_D));
		return;
	}

	// a bit messier here because it's not commutative..
	if ((static_cast<u32>(info) & PROCESS_EE_S) && (static_cast<u32>(info) & PROCESS_EE_T))
	{
		if (EEREC_D == EEREC_S)
		{
			xSUB(xRegister32(EEREC_D), xRegister32(EEREC_T));
		}
		else if (EEREC_D == EEREC_T)
		{
			// D might equal T
			const xRegister32 dreg((MIPS_Rt == MIPS_Rd) ? eax.GetId() : EEREC_D);
			xMOV(dreg, xRegister32(EEREC_S));
			xSUB(dreg, xRegister32(EEREC_T));
			xMOV(xRegister32(EEREC_D), dreg);
		}
		else
		{
			xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
			xSUB(xRegister32(EEREC_D), xRegister32(EEREC_T));
		}
	}
	else if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister32(EEREC_D), xRegister32(EEREC_S));
		xSUB(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}
	else if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		// D might equal T
		const xRegister32 dreg((MIPS_Rt == MIPS_Rd) ? eax.GetId() : EEREC_D);
		xMOV(dreg, ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
		xSUB(dreg, xRegister32(EEREC_T));
		xMOV(xRegister32(EEREC_D), dreg);
	}
	else
	{
		xMOV(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
		xSUB(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}
}

PSXRECOMPILE_CONSTCODE0(SUBU, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

void rpsxSUB() { rpsxSUBU(); }

namespace
{
	enum class LogicalOp : u8
	{
		AND,
		OR,
		XOR,
		NOR
	};
} // namespace

struct LogicalRegisters
{
	u32 constant;
	u32 variable;
	int host;
};

static void rpsxLogicalOp_constv(LogicalOp op, int info, const LogicalRegisters& regs)
{
	xImpl_G1Logic const* bad = nullptr;
	const xImpl_G1Logic& xOP = op == LogicalOp::AND ? xAND : op == LogicalOp::OR ? xOR :
	                                                     op == LogicalOp::XOR    ? xXOR :
	                                                     op == LogicalOp::NOR    ? xOR :
	                                                                               *bad;
	s32 fixedInput, fixedOutput, identityInput;
	bool hasFixed = true;
	switch (op)
	{
		case LogicalOp::AND:
			fixedInput = 0;
			fixedOutput = 0;
			identityInput = -1;
			break;
		case LogicalOp::OR:
			fixedInput = -1;
			fixedOutput = -1;
			identityInput = 0;
			break;
		case LogicalOp::XOR:
			hasFixed = false;
			identityInput = 0;
			break;
		case LogicalOp::NOR:
			fixedInput = -1;
			fixedOutput = 0;
			identityInput = 0;
			break;
		default:
			pxAssert(0);
	}

	const s32 cval = static_cast<s32>(g_psxConstRegs[regs.constant]);

	if (hasFixed && cval == fixedInput)
	{
		xMOV(xRegister32(EEREC_D), fixedOutput);
	}
	else
	{
		if (regs.host >= 0)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(regs.host));
		}
		else
		{
			xMOV(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[regs.variable]]);
		}
		if (cval != identityInput)
		{
			xOP(xRegister32(EEREC_D), cval);
		}
		if (op == LogicalOp::NOR)
		{
			xNOT(xRegister32(EEREC_D));
		}
	}
}

static void rpsxLogicalOp(LogicalOp op, int info)
{
	pxAssert(!(static_cast<u32>(info) & PROCESS_EE_XMM));

	xImpl_G1Logic const* bad = nullptr;
	const xImpl_G1Logic& xOP = op == LogicalOp::AND ? xAND : op == LogicalOp::OR ? xOR :
	                                                     op == LogicalOp::XOR    ? xXOR :
	                                                     op == LogicalOp::NOR    ? xOR :
	                                                                               *bad;
	pxAssert(&xOP != bad);

	// swap because it's commutative and Rd might be Rt
	u32 rs = MIPS_Rs, rt = MIPS_Rt;
	int regs = (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : -1, regt = (static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1;
	if (MIPS_Rd == MIPS_Rt)
	{
		std::swap(rs, rt);
		std::swap(regs, regt);
	}

	if (op == LogicalOp::XOR && rs == rt)
	{
		xXOR(xRegister32(EEREC_D), xRegister32(EEREC_D));
	}
	else
	{
		if (regs >= 0)
		{
			xMOV(xRegister32(EEREC_D), xRegister32(regs));
		}
		else
		{
			xMOV(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[rs]]);
		}

		if (regt >= 0)
		{
			xOP(xRegister32(EEREC_D), xRegister32(regt));
		}
		else
		{
			xOP(xRegister32(EEREC_D), ptr32[&psxRegs.GPR.r[rt]]);
		}

		if (op == LogicalOp::NOR)
		{
			xNOT(xRegister32(EEREC_D));
		}
	}
}

static void rpsxAND_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rs] & g_psxConstRegs[MIPS_Rt];
}

static void rpsxAND_consts(int info)
{
	rpsxLogicalOp_constv(LogicalOp::AND, info, {MIPS_Rs, MIPS_Rt, (static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1});
}

static void rpsxAND_constt(int info)
{
	rpsxLogicalOp_constv(LogicalOp::AND, info, {MIPS_Rt, MIPS_Rs, (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : -1});
}

static void rpsxAND_(int info)
{
	rpsxLogicalOp(LogicalOp::AND, info);
}

PSXRECOMPILE_CONSTCODE0(AND, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

static void rpsxOR_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rs] | g_psxConstRegs[MIPS_Rt];
}

static void rpsxOR_consts(int info)
{
	rpsxLogicalOp_constv(LogicalOp::OR, info, {MIPS_Rs, MIPS_Rt, (static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1});
}

static void rpsxOR_constt(int info)
{
	rpsxLogicalOp_constv(LogicalOp::OR, info, {MIPS_Rt, MIPS_Rs, (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : -1});
}

static void rpsxOR_(int info)
{
	rpsxLogicalOp(LogicalOp::OR, info);
}

PSXRECOMPILE_CONSTCODE0(OR, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

//// XOR
static void rpsxXOR_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rs] ^ g_psxConstRegs[MIPS_Rt];
}

static void rpsxXOR_consts(int info)
{
	rpsxLogicalOp_constv(LogicalOp::XOR, info, {MIPS_Rs, MIPS_Rt, (static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1});
}

static void rpsxXOR_constt(int info)
{
	rpsxLogicalOp_constv(LogicalOp::XOR, info, {MIPS_Rt, MIPS_Rs, (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : -1});
}

static void rpsxXOR_(int info)
{
	rpsxLogicalOp(LogicalOp::XOR, info);
}

PSXRECOMPILE_CONSTCODE0(XOR, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

//// NOR
static void rpsxNOR_const()
{
	g_psxConstRegs[MIPS_Rd] = ~(g_psxConstRegs[MIPS_Rs] | g_psxConstRegs[MIPS_Rt]);
}

static void rpsxNOR_consts(int info)
{
	rpsxLogicalOp_constv(LogicalOp::NOR, info, {MIPS_Rs, MIPS_Rt, (static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1});
}

static void rpsxNOR_constt(int info)
{
	rpsxLogicalOp_constv(LogicalOp::NOR, info, {MIPS_Rt, MIPS_Rs, (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : -1});
}

static void rpsxNOR_(int info)
{
	rpsxLogicalOp(LogicalOp::NOR, info);
}

PSXRECOMPILE_CONSTCODE0(NOR, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);

//// SLT
static void rpsxSLT_const()
{
	g_psxConstRegs[MIPS_Rd] = *(int*)&g_psxConstRegs[MIPS_Rs] < *(int*)&g_psxConstRegs[MIPS_Rt];
}

static void rpsxSLTs_const(int info, Signedness sign, ConstantSide st)
{
	const s32 cval = std::bit_cast<s32>(g_psxConstRegs[st == ConstantSide::Right ? MIPS_Rt : MIPS_Rs]);

	const xImpl_Set& SET = st == ConstantSide::Right ? (sign == Signedness::Signed ? xSETL : xSETB) : (sign == Signedness::Signed ? xSETG : xSETA);

	const xRegister32 dreg((MIPS_Rd == (st == ConstantSide::Right ? MIPS_Rs : MIPS_Rt)) ? _allocX86reg(X86TYPE_TEMP, 0, 0) : EEREC_D);
	const int regs = st == ConstantSide::Right ? ((static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : -1) : ((static_cast<u32>(info) & PROCESS_EE_T) ? EEREC_T : -1);
	xXOR(dreg, dreg);

	if (regs >= 0)
	{
		xCMP(xRegister32(regs), cval);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[st == ConstantSide::Right ? MIPS_Rs : MIPS_Rt]], cval);
	}
	SET(xRegister8(dreg));

	if (dreg.GetId() != EEREC_D)
	{
		std::swap(x86regs[dreg.GetId()], x86regs[EEREC_D]);
		_freeX86reg(EEREC_D);
	}
}

static void rpsxSLTs_(int info, Signedness sign)
{
	const xImpl_Set& SET = sign == Signedness::Signed ? xSETL : xSETB;

	// need to keep Rs/Rt around.
	const xRegister32 dreg((MIPS_Rd == MIPS_Rt || MIPS_Rd == MIPS_Rs) ? _allocX86reg(X86TYPE_TEMP, 0, 0) : EEREC_D);

	// force Rs into a register, may as well cache it since we're loading anyway.
	const int regs = (static_cast<u32>(info) & PROCESS_EE_S) ? EEREC_S : _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);

	xXOR(dreg, dreg);
	if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xCMP(xRegister32(regs), xRegister32(EEREC_T));
	}
	else
	{
		xCMP(xRegister32(regs), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}

	SET(xRegister8(dreg));

	if (dreg.GetId() != EEREC_D)
	{
		std::swap(x86regs[dreg.GetId()], x86regs[EEREC_D]);
		_freeX86reg(EEREC_D);
	}
}

static void rpsxSLT_consts(int info)
{
	rpsxSLTs_const(info, Signedness::Signed, ConstantSide::Left);
}

static void rpsxSLT_constt(int info)
{
	rpsxSLTs_const(info, Signedness::Signed, ConstantSide::Right);
}

static void rpsxSLT_(int info)
{
	rpsxSLTs_(info, Signedness::Signed);
}

PSXRECOMPILE_CONSTCODE0(SLT, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT | XMMINFO_NORENAME);

//// SLTU
static void rpsxSLTU_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rs] < g_psxConstRegs[MIPS_Rt];
}

static void rpsxSLTU_consts(int info)
{
	rpsxSLTs_const(info, Signedness::Unsigned, ConstantSide::Left);
}

static void rpsxSLTU_constt(int info)
{
	rpsxSLTs_const(info, Signedness::Unsigned, ConstantSide::Right);
}

static void rpsxSLTU_(int info)
{
	rpsxSLTs_(info, Signedness::Unsigned);
}

PSXRECOMPILE_CONSTCODE0(SLTU, XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT | XMMINFO_NORENAME);

//// MULT
static void rpsxMULT_const()
{
	_deletePSXtoX86reg(PSX_HI, DELETE_REG_FREE_NO_WRITEBACK);
	_deletePSXtoX86reg(PSX_LO, DELETE_REG_FREE_NO_WRITEBACK);

	u64 const res = (s64)((s64) * (int*)&g_psxConstRegs[MIPS_Rs] * (s64) * (int*)&g_psxConstRegs[MIPS_Rt]);

	xMOV(ptr32[&psxRegs.GPR.n.hi], (u32)((res >> 32u) & 0xffffffff));
	xMOV(ptr32[&psxRegs.GPR.n.lo], (u32)(res & 0xffffffff));
}

static void rpsxWritebackHILO(int info)
{
	if (EEINST_LIVETEST(PSX_LO))
	{
		if (static_cast<u32>(info) & PROCESS_EE_LO)
		{
			xMOV(xRegister32(EEREC_LO), eax);
		}
		else
		{
			xMOV(ptr32[&psxRegs.GPR.n.lo], eax);
		}
	}

	if (EEINST_LIVETEST(PSX_HI))
	{
		if (static_cast<u32>(info) & PROCESS_EE_HI)
		{
			xMOV(xRegister32(EEREC_HI), edx);
		}
		else
		{
			xMOV(ptr32[&psxRegs.GPR.n.hi], edx);
		}
	}
}

struct MultiplyInput
{
	u32 reg;
	int immediate;
};

static void rpsxMULTsuperconst(int info, MultiplyInput input, Signedness sign)
{
	// Lo/Hi = Rs * Rt (signed)
	xMOV(eax, input.immediate);

	const int regs = rpsxAllocRegIfUsed(static_cast<int>(input.reg), MODE_READ);
	if (sign == Signedness::Signed)
	{
		if (regs >= 0)
		{
			xMUL(xRegister32(regs));
		}
		else
		{
			xMUL(ptr32[&psxRegs.GPR.r[input.reg]]);
		}
	}
	else
	{
		if (regs >= 0)
		{
			xUMUL(xRegister32(regs));
		}
		else
		{
			xUMUL(ptr32[&psxRegs.GPR.r[input.reg]]);
		}
	}

	rpsxWritebackHILO(info);
}

static void rpsxMULTsuper(int info, Signedness sign)
{
	// Lo/Hi = Rs * Rt (signed)
	_psxMoveGPRtoR(eax, MIPS_Rs);

	const int regt = rpsxAllocRegIfUsed(MIPS_Rt, MODE_READ);
	if (sign == Signedness::Signed)
	{
		if (regt >= 0)
		{
			xMUL(xRegister32(regt));
		}
		else
		{
			xMUL(ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
		}
	}
	else
	{
		if (regt >= 0)
		{
			xUMUL(xRegister32(regt));
		}
		else
		{
			xUMUL(ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
		}
	}

	rpsxWritebackHILO(info);
}

static void rpsxMULT_consts(int info)
{
	rpsxMULTsuperconst(info, {MIPS_Rt, std::bit_cast<s32>(g_psxConstRegs[MIPS_Rs])}, Signedness::Signed);
}

static void rpsxMULT_constt(int info)
{
	rpsxMULTsuperconst(info, {MIPS_Rs, std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt])}, Signedness::Signed);
}

static void rpsxMULT_(int info)
{
	rpsxMULTsuper(info, Signedness::Signed);
}

PSXRECOMPILE_CONSTCODE3_PENALTY(MULT, 1, psxInstCycles_Mult);

//// MULTU
static void rpsxMULTU_const()
{
	_deletePSXtoX86reg(PSX_HI, DELETE_REG_FREE_NO_WRITEBACK);
	_deletePSXtoX86reg(PSX_LO, DELETE_REG_FREE_NO_WRITEBACK);

	u64 const res = (u64)((u64)g_psxConstRegs[MIPS_Rs] * (u64)g_psxConstRegs[MIPS_Rt]);

	xMOV(ptr32[&psxRegs.GPR.n.hi], (u32)((res >> 32u) & 0xffffffff));
	xMOV(ptr32[&psxRegs.GPR.n.lo], (u32)(res & 0xffffffff));
}

static void rpsxMULTU_consts(int info)
{
	rpsxMULTsuperconst(info, {MIPS_Rt, std::bit_cast<s32>(g_psxConstRegs[MIPS_Rs])}, Signedness::Unsigned);
}

static void rpsxMULTU_constt(int info)
{
	rpsxMULTsuperconst(info, {MIPS_Rs, std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt])}, Signedness::Unsigned);
}

static void rpsxMULTU_(int info)
{
	rpsxMULTsuper(info, Signedness::Unsigned);
}

PSXRECOMPILE_CONSTCODE3_PENALTY(MULTU, 1, psxInstCycles_Mult);

//// DIV
static void rpsxDIV_const()
{
	_deletePSXtoX86reg(PSX_HI, DELETE_REG_FREE_NO_WRITEBACK);
	_deletePSXtoX86reg(PSX_LO, DELETE_REG_FREE_NO_WRITEBACK);

	u32 lo, hi;

	/*
	 * Normally, when 0x80000000(-2147483648), the signed minimum value, is divided by 0xFFFFFFFF(-1), the
	 * 	operation will result in overflow. However, in this instruction an overflow exception does not occur and the
	 * 	result will be as follows:
	 * 	Quotient: 0x80000000 (-2147483648), and remainder: 0x00000000 (0)
	 */
	// Of course x86 cpu does overflow !
	if (g_psxConstRegs[MIPS_Rs] == 0x80000000u && g_psxConstRegs[MIPS_Rt] == 0xFFFFFFFFu)
	{
		xMOV(ptr32[&psxRegs.GPR.n.hi], 0);
		xMOV(ptr32[&psxRegs.GPR.n.lo], 0x80000000);
		return;
	}

	if (g_psxConstRegs[MIPS_Rt] != 0)
	{
		lo = *(int*)&g_psxConstRegs[MIPS_Rs] / *(int*)&g_psxConstRegs[MIPS_Rt];
		hi = *(int*)&g_psxConstRegs[MIPS_Rs] % *(int*)&g_psxConstRegs[MIPS_Rt];
		xMOV(ptr32[&psxRegs.GPR.n.hi], hi);
		xMOV(ptr32[&psxRegs.GPR.n.lo], lo);
	}
	else
	{
		xMOV(ptr32[&psxRegs.GPR.n.hi], g_psxConstRegs[MIPS_Rs]);
		if (g_psxConstRegs[MIPS_Rs] & 0x80000000u)
		{
			xMOV(ptr32[&psxRegs.GPR.n.lo], 0x1);
		}
		else
		{
			xMOV(ptr32[&psxRegs.GPR.n.lo], 0xFFFFFFFFu);
		}
	}
}

static void rpsxDIVsuper(int info, Signedness sign, ConstantSource process = ConstantSource::None)
{
	// Lo/Hi = Rs / Rt (signed)
	if (process == ConstantSource::Right)
	{
		xMOV(ecx, g_psxConstRegs[MIPS_Rt]);
	}
	else if (static_cast<u32>(info) & PROCESS_EE_T)
	{
		xMOV(ecx, xRegister32(EEREC_T));
	}
	else
	{
		xMOV(ecx, ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}

	if (process == ConstantSource::Left)
	{
		xMOV(eax, g_psxConstRegs[MIPS_Rs]);
	}
	else if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(eax, xRegister32(EEREC_S));
	}
	else
	{
		xMOV(eax, ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
	}

	u8* end1;
	if (sign == Signedness::Signed) //test for overflow (x86 will just throw an exception)
	{
		xCMP(eax, std::bit_cast<s32>(0x80000000u));
		u8* cont1 = JNE8(0);
		xCMP(ecx, -1);
		u8* cont2 = JNE8(0);
		//overflow case:
		xXOR(edx, edx); //EAX remains 0x80000000
		end1 = JMP8(0);

		x86SetJ8(cont1);
		x86SetJ8(cont2);
	}

	xCMP(ecx, 0);
	u8* cont3 = JNE8(0);

	//divide by zero
	xMOV(edx, eax);
	if (sign == Signedness::Signed) //set EAX to (EAX < 0)?1:-1
	{
		xSAR(eax, 31); //(EAX < 0)?-1:0
		xSHL(eax, 1); //(EAX < 0)?-2:0
		xNOT(eax); //(EAX < 0)?1:-1
	}
	else
	{
		xMOV(eax, 0xffffffff);
	}
	u8* end2 = JMP8(0);

	// Normal division
	x86SetJ8(cont3);
	if (sign == Signedness::Signed)
	{
		xCDQ();
		xDIV(ecx);
	}
	else
	{
		xXOR(edx, edx);
		xUDIV(ecx);
	}

	if (sign == Signedness::Signed)
	{
		x86SetJ8(end1);
	}
	x86SetJ8(end2);

	rpsxWritebackHILO(info);
}

static void rpsxDIV_consts(int info)
{
	rpsxDIVsuper(info, Signedness::Signed, ConstantSource::Left);
}

static void rpsxDIV_constt(int info)
{
	rpsxDIVsuper(info, Signedness::Signed, ConstantSource::Right);
}

static void rpsxDIV_(int info)
{
	rpsxDIVsuper(info, Signedness::Signed);
}

PSXRECOMPILE_CONSTCODE3_PENALTY(DIV, 1, psxInstCycles_Div);

//// DIVU
void rpsxDIVU_const()
{
	u32 lo, hi;

	_deletePSXtoX86reg(PSX_HI, DELETE_REG_FREE_NO_WRITEBACK);
	_deletePSXtoX86reg(PSX_LO, DELETE_REG_FREE_NO_WRITEBACK);

	if (g_psxConstRegs[MIPS_Rt] != 0)
	{
		lo = g_psxConstRegs[MIPS_Rs] / g_psxConstRegs[MIPS_Rt];
		hi = g_psxConstRegs[MIPS_Rs] % g_psxConstRegs[MIPS_Rt];
		xMOV(ptr32[&psxRegs.GPR.n.hi], hi);
		xMOV(ptr32[&psxRegs.GPR.n.lo], lo);
	}
	else
	{
		xMOV(ptr32[&psxRegs.GPR.n.hi], g_psxConstRegs[MIPS_Rs]);
		xMOV(ptr32[&psxRegs.GPR.n.lo], 0xFFFFFFFFu);
	}
}

void rpsxDIVU_consts(int info)
{
	rpsxDIVsuper(info, Signedness::Unsigned, ConstantSource::Left);
}

void rpsxDIVU_constt(int info)
{
	rpsxDIVsuper(info, Signedness::Unsigned, ConstantSource::Right);
}

void rpsxDIVU_(int info)
{
	rpsxDIVsuper(info, Signedness::Unsigned);
}

PSXRECOMPILE_CONSTCODE3_PENALTY(DIVU, 1, psxInstCycles_Div);

// TLB loadstore functions

static u8* rpsxGetConstantAddressOperand(bool store)
{
#if 0
	if (!PSX_IS_CONST1(MIPS_Rs))
		return nullptr;

	const u32 addr = g_psxConstRegs[MIPS_Rs];
	return store ? iopVirtMemW<u8>(addr) : const_cast<u8*>(iopVirtMemR<u8>(addr));
#else
	return nullptr;
#endif
}

static void rpsxCalcAddressOperand()
{
	// if it's a const register, just flush it, since we'll need to do that
	// when we call the load/store function anyway
	int rs;
	if (PSX_IS_CONST1(MIPS_Rs))
	{
		rs = _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	}
	else
	{
		rs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	}

	_freeX86reg(arg1regd);

	if (rs >= 0)
	{
		xMOV(arg1regd, xRegister32(rs));
	}
	else
	{
		xMOV(arg1regd, ptr32[&psxRegs.GPR.r[MIPS_Rs]]);
	}

	if (MIPS_Imm)
	{
		xADD(arg1regd, MIPS_Imm);
	}
}

static void rpsxCalcStoreOperand()
{
	int rt;
	if (PSX_IS_CONST1(MIPS_Rt))
	{
		rt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	}
	else
	{
		rt = _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
	}

	_freeX86reg(arg2regd);

	if (rt >= 0)
	{
		xMOV(arg2regd, xRegister32(rt));
	}
	else
	{
		xMOV(arg2regd, ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
	}
}

static void rpsxLoad(int size, bool sign)
{
	rpsxCalcAddressOperand();

	if (MIPS_Rt != 0)
	{
		PSX_DEL_CONST(MIPS_Rt);
		_deletePSXtoX86reg(MIPS_Rt, DELETE_REG_FREE_NO_WRITEBACK);
	}

	_psxFlushCall(FLUSH_FULLVTLB);
	xTEST(arg1regd, 0x10000000);
	xForwardJZ8 const is_ram_read;

	switch (size)
	{
		case 8:
			xFastCall((void*)iopMemRead8);
			break;
		case 16:
			xFastCall((void*)iopMemRead16);
			break;
		case 32:
			xFastCall((void*)iopMemRead32);
			break;

			jNO_DEFAULT
	}

	if (MIPS_Rt == 0)
	{
		// dummy read
		is_ram_read.SetTarget();
		return;
	}

	xForwardJump8 const done;
	is_ram_read.SetTarget();

	// read from psM directly
	xAND(arg1regd, static_cast<int>(Ps2MemSize::ExposedIopRam - 1));

	auto const addr = xComplexAddress(rax, iopMem->Main, arg1reg);
	switch (size)
	{
		case 8:
			xMOVZX(eax, ptr8[addr]);
			break;
		case 16:
			xMOVZX(eax, ptr16[addr]);
			break;
		case 32:
			xMOV(eax, ptr32[addr]);
			break;

			jNO_DEFAULT
	}

	done.SetTarget();

	const int rt = rpsxAllocRegIfUsed(MIPS_Rt, MODE_WRITE);
	const xRegister32 dreg((rt < 0) ? eax.GetId() : rt);

	// sign/zero extend as needed
	switch (size)
	{
		case 8:
			sign ? xMOVSX(dreg, al) : xMOVZX(dreg, al);
			break;
		case 16:
			sign ? xMOVSX(dreg, ax) : xMOVZX(dreg, ax);
			break;
		case 32:
			xMOV(dreg, eax);
			break;
			jNO_DEFAULT
	}

	// if not caching, write back
	if (rt < 0)
	{
		xMOV(ptr32[&psxRegs.GPR.r[MIPS_Rt]], eax);
	}
}


REC_FUNC(LWL);
REC_FUNC(LWR);
REC_FUNC(SWL);
REC_FUNC(SWR);

static void rpsxLB()
{
	rpsxLoad(8, true);
}

static void rpsxLBU()
{
	rpsxLoad(8, false);
}

static void rpsxLH()
{
	rpsxLoad(16, true);
}

static void rpsxLHU()
{
	rpsxLoad(16, false);
}

static void rpsxLW()
{
	rpsxLoad(32, false);
}

static void rpsxSB()
{
	rpsxCalcAddressOperand();
	rpsxCalcStoreOperand();
	_psxFlushCall(FLUSH_FULLVTLB);
	xFastCall((void*)iopMemWrite8);
}

static void rpsxSH()
{
	rpsxCalcAddressOperand();
	rpsxCalcStoreOperand();
	_psxFlushCall(FLUSH_FULLVTLB);
	xFastCall((void*)iopMemWrite16);
}

static void rpsxSW()
{
	u8 const* ptr = rpsxGetConstantAddressOperand(true);
	if (ptr)
	{
		const int rt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
		xMOV(ptr32[ptr], xRegister32(rt));
		return;
	}

	rpsxCalcAddressOperand();
	rpsxCalcStoreOperand();
	_psxFlushCall(FLUSH_FULLVTLB);
	xFastCall((void*)iopMemWrite32);
}

//// SLL
static void rpsxSLL_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rt] << MIPS_Sa;
}

static void rpsxSLLs_(int info, int sa)
{
	rpsxMoveTtoD(info);
	if (sa != 0)
	{
		xSHL(xRegister32(EEREC_D), sa);
	}
}

static void rpsxSLL_(int info)
{
	rpsxSLLs_(info, MIPS_Sa);
}

PSXRECOMPILE_CONSTCODE2(SLL, XMMINFO_WRITED | XMMINFO_READS);

//// SRL
static void rpsxSRL_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rt] >> MIPS_Sa;
}

static void rpsxSRLs_(int info, int sa)
{
	rpsxMoveTtoD(info);
	if (sa != 0)
	{
		xSHR(xRegister32(EEREC_D), sa);
	}
}

static void rpsxSRL_(int info)
{
	rpsxSRLs_(info, MIPS_Sa);
}

PSXRECOMPILE_CONSTCODE2(SRL, XMMINFO_WRITED | XMMINFO_READS);

// C++20 signed right shift rounds toward negative infinity, as guest SRA requires.
//// SRA
static void rpsxSRA_const()
{
	g_psxConstRegs[MIPS_Rd] = std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt]) >> MIPS_Sa;
}

static void rpsxSRAs_(int info, int sa)
{
	rpsxMoveTtoD(info);
	if (sa != 0)
	{
		xSAR(xRegister32(EEREC_D), sa);
	}
}

static void rpsxSRA_(int info)
{
	rpsxSRAs_(info, MIPS_Sa);
}

PSXRECOMPILE_CONSTCODE2(SRA, XMMINFO_WRITED | XMMINFO_READS);

//// SLLV
static void rpsxShiftV_constt(int info, const xImpl_Group2& shift)
{
	pxAssert(MIPS_Rs != 0);
	rpsxMoveSToECX(info);
	xMOV(xRegister32(EEREC_D), g_psxConstRegs[MIPS_Rt]);
	shift(xRegister32(EEREC_D), cl);
}

static void rpsxShiftV(int info, const xImpl_Group2& shift)
{
	pxAssert(MIPS_Rs != 0);

	rpsxMoveSToECX(info);
	rpsxMoveTtoD(info);
	shift(xRegister32(EEREC_D), cl);
}

static void rpsxSLLV_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rt] << (g_psxConstRegs[MIPS_Rs] & 0x1fu);
}

static void rpsxSLLV_consts(int info)
{
	rpsxSLLs_(info, static_cast<int>(g_psxConstRegs[MIPS_Rs] & 0x1fu));
}

static void rpsxSLLV_constt(int info)
{
	rpsxShiftV_constt(info, xSHL);
}

static void rpsxSLLV_(int info)
{
	rpsxShiftV(info, xSHL);
}

PSXRECOMPILE_CONSTCODE0(SLLV, XMMINFO_WRITED | XMMINFO_READS);

//// SRLV
static void rpsxSRLV_const()
{
	g_psxConstRegs[MIPS_Rd] = g_psxConstRegs[MIPS_Rt] >> (g_psxConstRegs[MIPS_Rs] & 0x1fu);
}

static void rpsxSRLV_consts(int info)
{
	rpsxSRLs_(info, static_cast<int>(g_psxConstRegs[MIPS_Rs] & 0x1fu));
}

static void rpsxSRLV_constt(int info)
{
	rpsxShiftV_constt(info, xSHR);
}

static void rpsxSRLV_(int info)
{
	rpsxShiftV(info, xSHR);
}

PSXRECOMPILE_CONSTCODE0(SRLV, XMMINFO_WRITED | XMMINFO_READS);

// C++20 signed right shift rounds toward negative infinity, as guest SRA requires.
//// SRAV
static void rpsxSRAV_const()
{
	g_psxConstRegs[MIPS_Rd] = std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt]) >> (g_psxConstRegs[MIPS_Rs] & 0x1fu);
}

static void rpsxSRAV_consts(int info)
{
	rpsxSRAs_(info, static_cast<int>(g_psxConstRegs[MIPS_Rs] & 0x1fu));
}

static void rpsxSRAV_constt(int info)
{
	rpsxShiftV_constt(info, xSAR);
}

static void rpsxSRAV_(int info)
{
	rpsxShiftV(info, xSAR);
}

PSXRECOMPILE_CONSTCODE0(SRAV, XMMINFO_WRITED | XMMINFO_READS);

extern void rpsxSYSCALL();
extern void rpsxBREAK();

static void rpsxMFHI()
{
	if (!MIPS_Rd)
	{
		return;
	}

	rpsxCopyReg(MIPS_Rd, PSX_HI);
}

static void rpsxMTHI()
{
	rpsxCopyReg(PSX_HI, MIPS_Rs);
}

static void rpsxMFLO()
{
	if (!MIPS_Rd)
	{
		return;
	}

	rpsxCopyReg(MIPS_Rd, PSX_LO);
}

static void rpsxMTLO()
{
	rpsxCopyReg(PSX_LO, MIPS_Rs);
}

static void rpsxJ()
{
	// j target
	u32 const newpc = MIPS_InstrucTarget * 4 + (psxpc & 0xf0000000);
	psxRecompileNextInstruction(true, false);
	psxSetBranchImm(newpc);
}

static void rpsxJAL()
{
	u32 const newpc = (MIPS_InstrucTarget << 2u) + (psxpc & 0xf0000000);
	_psxDeleteReg(31, DELETE_REG_FREE_NO_WRITEBACK);
	PSX_SET_CONST(31u);
	g_psxConstRegs[31] = psxpc + 4;

	psxRecompileNextInstruction(true, false);
	psxSetBranchImm(newpc);
}

static void rpsxJR()
{
	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);

	if (!swap)
	{
		const int wbreg = _allocX86reg(X86TYPE_PCWRITEBACK, 0, MODE_WRITE | MODE_CALLEESAVED);
		_psxMoveGPRtoR(xRegister32(wbreg), MIPS_Rs);

		psxRecompileNextInstruction(true, false);

		if (x86regs[wbreg].inuse && x86regs[wbreg].type == X86TYPE_PCWRITEBACK)
		{
			xMOV(eax, xRegister32(wbreg));
			x86regs[wbreg].inuse = 0;
		}
		else
		{
			xMOV(eax, ptr32[&psxRegs.pcWriteback]);
		}
	}
	else
	{
		if (PSX_IS_DIRTY_CONST(MIPS_Rs) || _hasX86reg(X86TYPE_PSX, MIPS_Rs, 0))
		{
			const int x86reg = _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
			xMOV(eax, xRegister32(x86reg));
		}
		else
		{
			_psxMoveGPRtoR(eax, MIPS_Rs);
		}
	}

	psxSetBranchReg();
}

static void rpsxJALR()
{
	const u32 newpc = psxpc + 4;
	const bool swap = (MIPS_Rd == MIPS_Rs) ? false : psxTrySwapDelaySlot(MIPS_Rs, 0, MIPS_Rd);

	// jalr Rs
	int wbreg = -1;
	if (!swap)
	{
		wbreg = _allocX86reg(X86TYPE_PCWRITEBACK, 0, MODE_WRITE | MODE_CALLEESAVED);
		_psxMoveGPRtoR(xRegister32(wbreg), MIPS_Rs);
	}

	if (MIPS_Rd)
	{
		_psxDeleteReg(MIPS_Rd, DELETE_REG_FREE_NO_WRITEBACK);
		PSX_SET_CONST(MIPS_Rd);
		g_psxConstRegs[MIPS_Rd] = newpc;
	}

	if (!swap)
	{
		psxRecompileNextInstruction(true, false);

		if (x86regs[wbreg].inuse && x86regs[wbreg].type == X86TYPE_PCWRITEBACK)
		{
			xMOV(eax, xRegister32(wbreg));
			x86regs[wbreg].inuse = 0;
		}
		else
		{
			xMOV(eax, ptr32[&psxRegs.pcWriteback]);
		}
	}
	else
	{
		if (PSX_IS_DIRTY_CONST(MIPS_Rs) || _hasX86reg(X86TYPE_PSX, MIPS_Rs, 0))
		{
			const int x86reg = _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
			xMOV(eax, xRegister32(x86reg));
		}
		else
		{
			_psxMoveGPRtoR(eax, MIPS_Rs);
		}
	}

	psxSetBranchReg();
}

//// BEQ
static u32* s_pbranchjmp;

static void rpsxSetBranchEQ(int process)
{
	if (static_cast<u32>(process) & static_cast<u32>(PROCESS_CONSTS))
	{
		const int regt = _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
		if (regt >= 0)
		{
			xCMP(xRegister32(regt), std::bit_cast<s32>(g_psxConstRegs[MIPS_Rs]));
		}
		else
		{
			xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rt]], std::bit_cast<s32>(g_psxConstRegs[MIPS_Rs]));
		}
	}
	else if (static_cast<u32>(process) & static_cast<u32>(PROCESS_CONSTT))
	{
		const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
		if (regs >= 0)
		{
			xCMP(xRegister32(regs), std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt]));
		}
		else
		{
			xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], std::bit_cast<s32>(g_psxConstRegs[MIPS_Rt]));
		}
	}
	else
	{
		// force S into register, since we need to load it, may as well cache.
		const int regs = _allocX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
		const int regt = _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);

		if (regt >= 0)
		{
			xCMP(xRegister32(regs), xRegister32(regt));
		}
		else
		{
			xCMP(xRegister32(regs), ptr32[&psxRegs.GPR.r[MIPS_Rt]]);
		}
	}

	s_pbranchjmp = JNE32(0);
}

static void rpsxBEQ_const()
{
	u32 branchTo;

	if (g_psxConstRegs[MIPS_Rs] == g_psxConstRegs[MIPS_Rt])
	{
		branchTo = ((s32)MIPS_Imm * 4) + psxpc;
	}
	else
	{
		branchTo = psxpc + 4;
	}

	psxRecompileNextInstruction(true, false);
	psxSetBranchImm(branchTo);
}

static void rpsxBEQ_process(int process)
{
	u32 const branchTo = ((s32)MIPS_Imm * 4) + psxpc;

	if (MIPS_Rs == MIPS_Rt)
	{
		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
	}
	else
	{
		const bool swap = psxTrySwapDelaySlot(MIPS_Rs, MIPS_Rt, 0);
		_psxFlushAllDirty();
		rpsxSetBranchEQ(process);

		if (!swap)
		{
			psxSaveBranchState();
			psxRecompileNextInstruction(true, false);
		}

		psxSetBranchImm(branchTo);

		x86SetJ32A(s_pbranchjmp);

		if (!swap)
		{
			// recopy the next inst
			psxpc -= 4;
			psxLoadBranchState();
			psxRecompileNextInstruction(true, false);
		}

		psxSetBranchImm(psxpc);
	}
}

static void rpsxBEQ()
{
	// prefer using the host register over an immediate, it'll be smaller code.
	if (PSX_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		rpsxBEQ_const();
	}
	else if (PSX_IS_CONST1(MIPS_Rs) && _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ) < 0)
	{
		rpsxBEQ_process(PROCESS_CONSTS);
	}
	else if (PSX_IS_CONST1(MIPS_Rt) && _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ) < 0)
	{
		rpsxBEQ_process(PROCESS_CONSTT);
	}
	else
	{
		rpsxBEQ_process(0);
	}
}

//// BNE
static void rpsxBNE_const()
{
	u32 branchTo;

	if (g_psxConstRegs[MIPS_Rs] != g_psxConstRegs[MIPS_Rt])
	{
		branchTo = ((s32)MIPS_Imm * 4) + psxpc;
	}
	else
	{
		branchTo = psxpc + 4;
	}

	psxRecompileNextInstruction(true, false);
	psxSetBranchImm(branchTo);
}

static void rpsxBNE_process(int process)
{
	const u32 branchTo = ((s32)MIPS_Imm * 4) + psxpc;

	if (MIPS_Rs == MIPS_Rt)
	{
		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(psxpc);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, MIPS_Rt, 0);
	_psxFlushAllDirty();
	rpsxSetBranchEQ(process);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(s_pbranchjmp);

	if (!swap)
	{
		// recopy the next inst
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

static void rpsxBNE()
{
	if (PSX_IS_CONST2(MIPS_Rs, MIPS_Rt))
	{
		rpsxBNE_const();
	}
	else if (PSX_IS_CONST1(MIPS_Rs) && _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ) < 0)
	{
		rpsxBNE_process(PROCESS_CONSTS);
	}
	else if (PSX_IS_CONST1(MIPS_Rt) && _checkX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ) < 0)
	{
		rpsxBNE_process(PROCESS_CONSTT);
	}
	else
	{
		rpsxBNE_process(0);
	}
}

//// BLTZ
static void rpsxBLTZ()
{
	// Branch if Rs < 0
	u32 branchTo = (s32)MIPS_Imm * 4 + psxpc;

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		if ((int)g_psxConstRegs[MIPS_Rs] >= 0)
		{
			branchTo = psxpc + 4;
		}

		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);
	_psxFlushAllDirty();

	const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		xCMP(xRegister32(regs), 0);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], 0);
	}

	u32* pjmp = JL32(0);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(pjmp);

	if (!swap)
	{
		// recopy the next inst
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

//// BGEZ
static void rpsxBGEZ()
{
	u32 branchTo = ((s32)MIPS_Imm * 4) + psxpc;

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		if ((int)g_psxConstRegs[MIPS_Rs] < 0)
		{
			branchTo = psxpc + 4;
		}

		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);
	_psxFlushAllDirty();

	const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		xCMP(xRegister32(regs), 0);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], 0);
	}

	u32* pjmp = JGE32(0);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(pjmp);

	if (!swap)
	{
		// recopy the next inst
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

//// BLTZAL
static void rpsxBLTZAL()
{
	// Branch if Rs < 0
	u32 branchTo = (s32)MIPS_Imm * 4 + psxpc;

	_psxDeleteReg(31, DELETE_REG_FREE_NO_WRITEBACK);

	PSX_SET_CONST(31u);
	g_psxConstRegs[31] = psxpc + 4;

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		if ((int)g_psxConstRegs[MIPS_Rs] >= 0)
		{
			branchTo = psxpc + 4;
		}

		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);
	_psxFlushAllDirty();

	const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		xCMP(xRegister32(regs), 0);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], 0);
	}

	u32* pjmp = JL32(0);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(pjmp);

	if (!swap)
	{
		// recopy the next inst
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

//// BGEZAL
static void rpsxBGEZAL()
{
	u32 branchTo = ((s32)MIPS_Imm * 4) + psxpc;

	_psxDeleteReg(31, DELETE_REG_FREE_NO_WRITEBACK);

	PSX_SET_CONST(31u);
	g_psxConstRegs[31] = psxpc + 4;

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		if ((int)g_psxConstRegs[MIPS_Rs] < 0)
		{
			branchTo = psxpc + 4;
		}

		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);
	_psxFlushAllDirty();

	const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		xCMP(xRegister32(regs), 0);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], 0);
	}

	u32* pjmp = JGE32(0);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(pjmp);

	if (!swap)
	{
		// recopy the next inst
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

//// BLEZ
static void rpsxBLEZ()
{
	// Branch if Rs <= 0
	u32 branchTo = (s32)MIPS_Imm * 4 + psxpc;

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		if ((int)g_psxConstRegs[MIPS_Rs] > 0)
		{
			branchTo = psxpc + 4;
		}

		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);
	_psxFlushAllDirty();

	const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		xCMP(xRegister32(regs), 0);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], 0);
	}

	u32* pjmp = JLE32(0);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(pjmp);

	if (!swap)
	{
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

//// BGTZ
static void rpsxBGTZ()
{
	// Branch if Rs > 0
	u32 branchTo = (s32)MIPS_Imm * 4 + psxpc;

	_psxFlushAllDirty();

	if (PSX_IS_CONST1(MIPS_Rs))
	{
		if ((int)g_psxConstRegs[MIPS_Rs] <= 0)
		{
			branchTo = psxpc + 4;
		}

		psxRecompileNextInstruction(true, false);
		psxSetBranchImm(branchTo);
		return;
	}

	const bool swap = psxTrySwapDelaySlot(MIPS_Rs, 0, 0);
	_psxFlushAllDirty();

	const int regs = _checkX86reg(X86TYPE_PSX, MIPS_Rs, MODE_READ);
	if (regs >= 0)
	{
		xCMP(xRegister32(regs), 0);
	}
	else
	{
		xCMP(ptr32[&psxRegs.GPR.r[MIPS_Rs]], 0);
	}

	u32* pjmp = JG32(0);

	if (!swap)
	{
		psxSaveBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(psxpc);

	x86SetJ32A(pjmp);

	if (!swap)
	{
		psxpc -= 4;
		psxLoadBranchState();
		psxRecompileNextInstruction(true, false);
	}

	psxSetBranchImm(branchTo);
}

static void rpsxMFC0()
{
	// Rt = Cop0->Rd
	if (!MIPS_Rt)
	{
		return;
	}

	const int rt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_WRITE);
	xMOV(xRegister32(rt), ptr32[&psxRegs.CP0.r[MIPS_Rd]]);
}

static void rpsxCFC0()
{
	// Rt = Cop0->Rd
	if (!MIPS_Rt)
	{
		return;
	}

	const int rt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_WRITE);
	xMOV(xRegister32(rt), ptr32[&psxRegs.CP0.r[MIPS_Rd]]);
}

static void rpsxMTC0()
{
	// Cop0->Rd = Rt
	if (PSX_IS_CONST1(MIPS_Rt))
	{
		xMOV(ptr32[&psxRegs.CP0.r[MIPS_Rd]], g_psxConstRegs[MIPS_Rt]);
	}
	else
	{
		const int rt = _allocX86reg(X86TYPE_PSX, MIPS_Rt, MODE_READ);
		xMOV(ptr32[&psxRegs.CP0.r[MIPS_Rd]], xRegister32(rt));
	}
}

static void rpsxCTC0()
{
	// Cop0->Rd = Rt
	rpsxMTC0();
}

static void rpsxRFE()
{
	xMOV(eax, ptr32[&psxRegs.CP0.n.Status]);
	xMOV(ecx, eax);
	xAND(eax, -16);
	xAND(ecx, 0x3c);
	xSHR(ecx, 2);
	xOR(eax, ecx);
	xMOV(ptr32[&psxRegs.CP0.n.Status], eax);

	// Test the IOP's INTC status, so that any pending ints get raised.

	_psxFlushCall(0);
	xFastCall(reinterpret_cast<void*>(&iopTestIntc));
}

//// COP2
REC_GTE_FUNC(RTPS);
REC_GTE_FUNC(NCLIP);
REC_GTE_FUNC(OP);
REC_GTE_FUNC(DPCS);
REC_GTE_FUNC(INTPL);
REC_GTE_FUNC(MVMVA);
REC_GTE_FUNC(NCDS);
REC_GTE_FUNC(CDP);
REC_GTE_FUNC(NCDT);
REC_GTE_FUNC(NCCS);
REC_GTE_FUNC(CC);
REC_GTE_FUNC(NCS);
REC_GTE_FUNC(NCT);
REC_GTE_FUNC(SQR);
REC_GTE_FUNC(DCPL);
REC_GTE_FUNC(DPCT);
REC_GTE_FUNC(AVSZ3);
REC_GTE_FUNC(AVSZ4);
REC_GTE_FUNC(RTPT);
REC_GTE_FUNC(GPF);
REC_GTE_FUNC(GPL);
REC_GTE_FUNC(NCCT);

REC_GTE_FUNC(MFC2);
REC_GTE_FUNC(CFC2);
REC_GTE_FUNC(MTC2);
REC_GTE_FUNC(CTC2);

REC_GTE_FUNC(LWC2);
REC_GTE_FUNC(SWC2);


// R3000A tables
extern void (*rpsxBSC[64])();
extern void (*rpsxSPC[64])();
extern void (*rpsxREG[32])();
extern void (*rpsxCP0[32])();
extern void (*rpsxCP2[64])();
extern void (*rpsxCP2BSC[32])();

static void rpsxSPECIAL() { rpsxSPC[MIPS_Funct](); }
static void rpsxREGIMM() { rpsxREG[MIPS_Rt](); }
static void rpsxCOP0() { rpsxCP0[MIPS_Rs](); }
static void rpsxCOP2() { rpsxCP2[MIPS_Funct](); }
static void rpsxBASIC() { rpsxCP2BSC[MIPS_Rs](); }

static void rpsxNULL()
{
	Console.WriteLn("psxUNK: %8.8x", psxRegs.code);
}

// clang-format off
void (*rpsxBSC[64])() = {
	rpsxSPECIAL, rpsxREGIMM, rpsxJ   , rpsxJAL  , rpsxBEQ , rpsxBNE , rpsxBLEZ, rpsxBGTZ,
	rpsxADDI   , rpsxADDIU , rpsxSLTI, rpsxSLTIU, rpsxANDI, rpsxORI , rpsxXORI, rpsxLUI ,
	rpsxCOP0   , rpsxNULL  , rpsxCOP2, rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL   , rpsxNULL  , rpsxNULL, rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxLB     , rpsxLH    , rpsxLWL , rpsxLW   , rpsxLBU , rpsxLHU , rpsxLWR , rpsxNULL,
	rpsxSB     , rpsxSH    , rpsxSWL , rpsxSW   , rpsxNULL, rpsxNULL, rpsxSWR , rpsxNULL,
	rpsxNULL   , rpsxNULL  , rgteLWC2, rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL   , rpsxNULL  , rgteSWC2, rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
};

void (*rpsxSPC[64])() = {
	rpsxSLL , rpsxNULL, rpsxSRL , rpsxSRA , rpsxSLLV   , rpsxNULL , rpsxSRLV, rpsxSRAV,
	rpsxJR  , rpsxJALR, rpsxNULL, rpsxNULL, rpsxSYSCALL, rpsxBREAK, rpsxNULL, rpsxNULL,
	rpsxMFHI, rpsxMTHI, rpsxMFLO, rpsxMTLO, rpsxNULL   , rpsxNULL , rpsxNULL, rpsxNULL,
	rpsxMULT, rpsxMULTU, rpsxDIV, rpsxDIVU, rpsxNULL   , rpsxNULL , rpsxNULL, rpsxNULL,
	rpsxADD , rpsxADDU, rpsxSUB , rpsxSUBU, rpsxAND    , rpsxOR   , rpsxXOR , rpsxNOR ,
	rpsxNULL, rpsxNULL, rpsxSLT , rpsxSLTU, rpsxNULL   , rpsxNULL , rpsxNULL, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL   , rpsxNULL , rpsxNULL, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL   , rpsxNULL , rpsxNULL, rpsxNULL,
};

void (*rpsxREG[32])() = {
	rpsxBLTZ  , rpsxBGEZ  , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL  , rpsxNULL  , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxBLTZAL, rpsxBGEZAL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL  , rpsxNULL  , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
};

void (*rpsxCP0[32])() = {
	rpsxMFC0, rpsxNULL, rpsxCFC0, rpsxNULL, rpsxMTC0, rpsxNULL, rpsxCTC0, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxRFE , rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
};

void (*rpsxCP2[64])() = {
	rpsxBASIC, rgteRTPS , rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL , rgteNCLIP, rpsxNULL, // 00
	rpsxNULL , rpsxNULL , rpsxNULL , rpsxNULL, rgteOP  , rpsxNULL , rpsxNULL , rpsxNULL, // 08
	rgteDPCS , rgteINTPL, rgteMVMVA, rgteNCDS, rgteCDP , rpsxNULL , rgteNCDT , rpsxNULL, // 10
	rpsxNULL , rpsxNULL , rpsxNULL , rgteNCCS, rgteCC  , rpsxNULL , rgteNCS  , rpsxNULL, // 18
	rgteNCT  , rpsxNULL , rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL , rpsxNULL , rpsxNULL, // 20
	rgteSQR  , rgteDCPL , rgteDPCT , rpsxNULL, rpsxNULL, rgteAVSZ3, rgteAVSZ4, rpsxNULL, // 28
	rgteRTPT , rpsxNULL , rpsxNULL , rpsxNULL, rpsxNULL, rpsxNULL , rpsxNULL , rpsxNULL, // 30
	rpsxNULL , rpsxNULL , rpsxNULL , rpsxNULL, rpsxNULL, rgteGPF  , rgteGPL  , rgteNCCT, // 38
};

void (*rpsxCP2BSC[32])() = {
	rgteMFC2, rpsxNULL, rgteCFC2, rpsxNULL, rgteMTC2, rpsxNULL, rgteCTC2, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
	rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL, rpsxNULL,
};
// clang-format on

////////////////////////////////////////////////
// Back-Prob Function Tables - Gathering Info //
////////////////////////////////////////////////
#define rpsxpropSetRead(reg) \
	{ \
		if (!(pinst->regs[reg] & static_cast<u32>(EEINST_USED))) \
			pinst->regs[reg] |= static_cast<u32>(EEINST_LASTUSE); \
		prev->regs[reg] |= static_cast<u32>(EEINST_LIVE) | static_cast<u32>(EEINST_USED); \
		pinst->regs[reg] |= static_cast<u32>(EEINST_USED); \
		_recFillRegister(*pinst, XMMTYPE_GPRREG, reg, 0); \
	}

#define rpsxpropSetWrite(reg) \
	{ \
		prev->regs[reg] &= ~(static_cast<u32>(EEINST_LIVE) | static_cast<u32>(EEINST_USED)); \
		if (!(pinst->regs[reg] & static_cast<u32>(EEINST_USED))) \
			pinst->regs[reg] |= static_cast<u32>(EEINST_LASTUSE); \
		pinst->regs[reg] |= static_cast<u32>(EEINST_USED); \
		_recFillRegister(*pinst, XMMTYPE_GPRREG, reg, 1); \
	}

void rpsxpropBSC(EEINST* prev, EEINST* pinst);
void rpsxpropSPECIAL(EEINST* prev, EEINST* pinst);
void rpsxpropREGIMM(EEINST* prev, EEINST* pinst);
void rpsxpropCP0(EEINST* prev, EEINST* pinst);
void rpsxpropCP2(EEINST* prev, EEINST* pinst);

//SPECIAL, REGIMM, J   , JAL  , BEQ , BNE , BLEZ, BGTZ,
//ADDI   , ADDIU , SLTI, SLTIU, ANDI, ORI , XORI, LUI ,
//COP0   , NULL  , COP2, NULL , NULL, NULL, NULL, NULL,
//NULL   , NULL  , NULL, NULL , NULL, NULL, NULL, NULL,
//LB     , LH    , LWL , LW   , LBU , LHU , LWR , NULL,
//SB     , SH    , SWL , SW   , NULL, NULL, SWR , NULL,
//NULL   , NULL  , NULL, NULL , NULL, NULL, NULL, NULL,
//NULL   , NULL  , NULL, NULL , NULL, NULL, NULL, NULL
void rpsxpropBSC(EEINST* prev, EEINST* pinst)
{
	switch (psxRegs.code >> 26u)
	{
		case 0:
			rpsxpropSPECIAL(prev, pinst);
			break;
		case 1:
			rpsxpropREGIMM(prev, pinst);
			break;
		case 2: // j
			break;
		case 3: // jal
			rpsxpropSetWrite(31);
			break;
		case 4: // beq
		case 5: // bne
			rpsxpropSetRead(MIPS_Rs);
			rpsxpropSetRead(MIPS_Rt);
			break;

		case 6: // blez
		case 7: // bgtz
			rpsxpropSetRead(MIPS_Rs);
			break;

		case 15: // lui
			rpsxpropSetWrite(MIPS_Rt);
			break;

		case 16:
			rpsxpropCP0(prev, pinst);
			break;
		case 18:
			rpsxpropCP2(prev, pinst);
			break;

		// stores
		case 40:
		case 41:
		case 42:
		case 43:
		case 46:
			rpsxpropSetRead(MIPS_Rt);
			rpsxpropSetRead(MIPS_Rs);
			break;

		case 50: // LWC2
		case 58: // SWC2
			// Operation on COP2 registers/memory. GPRs are left untouched
			break;

		default:
			rpsxpropSetWrite(MIPS_Rt);
			rpsxpropSetRead(MIPS_Rs);
			break;
	}
}

//SLL , NULL, SRL , SRA , SLLV   , NULL , SRLV, SRAV,
//JR  , JALR, NULL, NULL, SYSCALL, BREAK, NULL, NULL,
//MFHI, MTHI, MFLO, MTLO, NULL   , NULL , NULL, NULL,
//MULT, MULTU, DIV, DIVU, NULL   , NULL , NULL, NULL,
//ADD , ADDU, SUB , SUBU, AND    , OR   , XOR , NOR ,
//NULL, NULL, SLT , SLTU, NULL   , NULL , NULL, NULL,
//NULL, NULL, NULL, NULL, NULL   , NULL , NULL, NULL,
//NULL, NULL, NULL, NULL, NULL   , NULL , NULL, NULL,
void rpsxpropSPECIAL(EEINST* prev, EEINST* pinst)
{
	switch (MIPS_Funct)
	{
		case 0: // SLL
		case 2: // SRL
		case 3: // SRA
			rpsxpropSetWrite(MIPS_Rd);
			rpsxpropSetRead(MIPS_Rt);
			break;

		case 8: // JR
			rpsxpropSetRead(MIPS_Rs);
			break;
		case 9: // JALR
			rpsxpropSetWrite(MIPS_Rd);
			rpsxpropSetRead(MIPS_Rs);
			break;

		case 12: // syscall
		case 13: // break
			_recClearInst(prev);
			prev->info = 0;
			break;
		case 15: // sync
			break;

		case 16: // mfhi
			rpsxpropSetWrite(MIPS_Rd);
			rpsxpropSetRead(PSX_HI);
			break;
		case 17: // mthi
			rpsxpropSetWrite(PSX_HI);
			rpsxpropSetRead(MIPS_Rs);
			break;
		case 18: // mflo
			rpsxpropSetWrite(MIPS_Rd);
			rpsxpropSetRead(PSX_LO);
			break;
		case 19: // mtlo
			rpsxpropSetWrite(PSX_LO);
			rpsxpropSetRead(MIPS_Rs);
			break;

		case 24: // mult
		case 25: // multu
		case 26: // div
		case 27: // divu
			rpsxpropSetWrite(PSX_LO);
			rpsxpropSetWrite(PSX_HI);
			rpsxpropSetRead(MIPS_Rs);
			rpsxpropSetRead(MIPS_Rt);
			break;

		case 32: // add
		case 33: // addu
		case 34: // sub
		case 35: // subu
			rpsxpropSetWrite(MIPS_Rd);
			if (MIPS_Rs)
			{
				rpsxpropSetRead(MIPS_Rs);
			}
			if (MIPS_Rt)
			{
				rpsxpropSetRead(MIPS_Rt);
			}
			break;

		default:
			rpsxpropSetWrite(MIPS_Rd);
			rpsxpropSetRead(MIPS_Rs);
			rpsxpropSetRead(MIPS_Rt);
			break;
	}
}

//BLTZ  , BGEZ  , NULL, NULL, NULL, NULL, NULL, NULL,
//NULL  , NULL  , NULL, NULL, NULL, NULL, NULL, NULL,
//BLTZAL, BGEZAL, NULL, NULL, NULL, NULL, NULL, NULL,
//NULL  , NULL  , NULL, NULL, NULL, NULL, NULL, NULL
void rpsxpropREGIMM(EEINST* prev, EEINST* pinst)
{
	switch (MIPS_Rt)
	{
		case 0: // bltz
		case 1: // bgez
		case 16: // bltzal
		case 17: // bgezal
			// do not write 31
			rpsxpropSetRead(MIPS_Rs);
			break;

			jNO_DEFAULT
	}
}

//MFC0, NULL, CFC0, NULL, MTC0, NULL, CTC0, NULL,
//NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
//RFE , NULL, NULL, NULL, NULL, NULL, NULL, NULL,
//NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
void rpsxpropCP0(EEINST* prev, EEINST* pinst)
{
	switch (MIPS_Rs)
	{
		case 0: // mfc0
		case 2: // cfc0
			rpsxpropSetWrite(MIPS_Rt);
			break;

		case 4: // mtc0
		case 6: // ctc0
			rpsxpropSetRead(MIPS_Rt);
			break;
		case 16: // rfe
			break;

			jNO_DEFAULT
	}
}


// Basic table:
// gteMFC2, psxNULL, gteCFC2, psxNULL, gteMTC2, psxNULL, gteCTC2, psxNULL,
// psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL,
// psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL,
// psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL, psxNULL,
void rpsxpropCP2_basic(EEINST* prev, EEINST* pinst)
{
	switch (MIPS_Rs)
	{
		case 0: // mfc2
		case 2: // cfc2
			rpsxpropSetWrite(MIPS_Rt);
			break;

		case 4: // mtc2
		case 6: // ctc2
			rpsxpropSetRead(MIPS_Rt);
			break;

		default:
			pxFail("iop invalid opcode in const propagation (rpsxpropCP2/BASIC)");
			break;
	}
}


// Main table:
// psxBASIC, gteRTPS , psxNULL , psxNULL, psxNULL, psxNULL , gteNCLIP, psxNULL, // 00
// psxNULL , psxNULL , psxNULL , psxNULL, gteOP  , psxNULL , psxNULL , psxNULL, // 08
// gteDPCS , gteINTPL, gteMVMVA, gteNCDS, gteCDP , psxNULL , gteNCDT , psxNULL, // 10
// psxNULL , psxNULL , psxNULL , gteNCCS, gteCC  , psxNULL , gteNCS  , psxNULL, // 18
// gteNCT  , psxNULL , psxNULL , psxNULL, psxNULL, psxNULL , psxNULL , psxNULL, // 20
// gteSQR  , gteDCPL , gteDPCT , psxNULL, psxNULL, gteAVSZ3, gteAVSZ4, psxNULL, // 28
// gteRTPT , psxNULL , psxNULL , psxNULL, psxNULL, psxNULL , psxNULL , psxNULL, // 30
// psxNULL , psxNULL , psxNULL , psxNULL, psxNULL, gteGPF  , gteGPL  , gteNCCT, // 38
void rpsxpropCP2(EEINST* prev, EEINST* pinst)
{
	switch (MIPS_Funct)
	{
		case 0: // Basic opcode
			rpsxpropCP2_basic(prev, pinst);
			break;

		default:
			// COP2 operation are likely done with internal COP2 registers
			// No impact on GPR
			break;
	}
}
