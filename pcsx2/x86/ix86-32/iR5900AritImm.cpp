// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "R5900OpcodeTables.h"
#include "x86/iR5900.h"

using namespace x86Emitter;

namespace R5900::Dynarec::OpcodeImpl
{
/*********************************************************
* Arithmetic with immediate operand                      *
* Format:  OP rt, rs, immediate                          *
*********************************************************/

#ifndef ARITHMETICIMM_RECOMPILE

namespace Interp = R5900::Interpreter::OpcodeImpl;

REC_FUNC_DEL(ADDI, MIPS_Rt);
REC_FUNC_DEL(ADDIU, MIPS_Rt);
REC_FUNC_DEL(DADDI, MIPS_Rt);
REC_FUNC_DEL(DADDIU, MIPS_Rt);
REC_FUNC_DEL(ANDI, MIPS_Rt);
REC_FUNC_DEL(ORI, MIPS_Rt);
REC_FUNC_DEL(XORI, MIPS_Rt);

REC_FUNC_DEL(SLTI, MIPS_Rt);
REC_FUNC_DEL(SLTIU, MIPS_Rt);

#else

static void recMoveStoT(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister32(EEREC_T), xRegister32(EEREC_S));
	}
	else
	{
		xMOV(xRegister32(EEREC_T), ptr32[&cpuRegs.GPR.r[MIPS_Rs].UL[0]]);
	}
}

static void recMoveStoT64(int info)
{
	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xMOV(xRegister64(EEREC_T), xRegister64(EEREC_S));
	}
	else
	{
		xMOV(xRegister64(EEREC_T), ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]]);
	}
}

//// ADDI
static void recADDI_const(void)
{
	g_cpuConstRegs[MIPS_Rt].SD[0] = s64(s32(g_cpuConstRegs[MIPS_Rs].UL[0] + u32(s32(MIPS_Imm))));
}

static void recADDI_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));
	recMoveStoT(info);
	xADD(xRegister32(EEREC_T), MIPS_Imm);
	xMOVSX(xRegister64(EEREC_T), xRegister32(EEREC_T));
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, ADDI, XMMINFO_WRITET | XMMINFO_READS);

////////////////////////////////////////////////////
void recADDIU()
{
	recADDI();
}

////////////////////////////////////////////////////
static void recDADDI_const()
{
	g_cpuConstRegs[MIPS_Rt].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] + u64(s64(MIPS_Imm));
}

static void recDADDI_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));
	recMoveStoT64(info);
	xADD(xRegister64(EEREC_T), MIPS_Imm);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, DADDI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

//// DADDIU
void recDADDIU()
{
	recDADDI();
}

//// SLTIU
static void recSLTIU_const()
{
	g_cpuConstRegs[MIPS_Rt].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] < (u64)(MIPS_Imm);
}

static void recSLTIU_(int info)
{
	pxAssert(!(info & PROCESS_EE_XMM));

	// TODO(Stenzek): this can be made to suck less by turning Rs into a temp and reallocating Rt.
	const xRegister32 dreg((MIPS_Rt == MIPS_Rs) ? _allocX86reg(X86TYPE_TEMP, 0, 0) : EEREC_T);
	xXOR(dreg, dreg);

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xCMP(xRegister64(EEREC_S), MIPS_Imm);
	}
	else
	{
		xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]], MIPS_Imm);
	}

	xSETB(xRegister8(dreg));

	if (dreg.GetId() != EEREC_T)
	{
		std::swap(x86regs[dreg.GetId()], x86regs[EEREC_T]);
		_freeX86reg(EEREC_T);
	}
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, SLTIU, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP | XMMINFO_NORENAME);

//// SLTI
static void recSLTI_const()
{
	g_cpuConstRegs[MIPS_Rt].UD[0] = g_cpuConstRegs[MIPS_Rs].SD[0] < (s64)(MIPS_Imm);
}

static void recSLTI_(int info)
{
	const xRegister32 dreg((MIPS_Rt == MIPS_Rs) ? _allocX86reg(X86TYPE_TEMP, 0, 0) : EEREC_T);
	xXOR(dreg, dreg);

	if (static_cast<u32>(info) & PROCESS_EE_S)
	{
		xCMP(xRegister64(EEREC_S), MIPS_Imm);
	}
	else
	{
		xCMP(ptr64[&cpuRegs.GPR.r[MIPS_Rs].UD[0]], MIPS_Imm);
	}

	xSETL(xRegister8(dreg));

	if (dreg.GetId() != EEREC_T)
	{
		std::swap(x86regs[dreg.GetId()], x86regs[EEREC_T]);
		_freeX86reg(EEREC_T);
	}
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, SLTI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP | XMMINFO_NORENAME);

//// ANDI
static void recANDI_const()
{
	g_cpuConstRegs[MIPS_Rt].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] & (u64)MIPS_ImmU; // Zero-extended Immediate
}

static void recANDI_(int info)
{
	const xRegister32 dest(EEREC_T);
	if (MIPS_ImmU == 0)
	{
		xXOR(dest, dest);
		return;
	}

	if (MIPS_ImmU == 0xff)
	{
		if (static_cast<u32>(info) & PROCESS_EE_S)
			xMOVZX(dest, xRegister8(xRegister32(EEREC_S)));
		else
			xMOVZX(dest, ptr8[&cpuRegs.GPR.r[MIPS_Rs].UC[0]]);
		return;
	}

	if (MIPS_ImmU == 0xffff)
	{
		if (static_cast<u32>(info) & PROCESS_EE_S)
			xMOVZX(dest, xRegister16(EEREC_S));
		else
			xMOVZX(dest, ptr16[&cpuRegs.GPR.r[MIPS_Rs].US[0]]);
		return;
	}

	// ANDI clears all bits above its zero-extended immediate.
	recMoveStoT(info);
	xAND(dest, MIPS_ImmU);
}

static void recLogicalOpI64(int info, const xImpl_G1Logic& op)
{
	recMoveStoT64(info);
	if (MIPS_ImmU != 0)
		op(xRegister64(EEREC_T), MIPS_ImmU);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, ANDI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

////////////////////////////////////////////////////
static void recORI_const()
{
	g_cpuConstRegs[MIPS_Rt].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] | (u64)MIPS_ImmU; // Zero-extended Immediate
}

static void recORI_(int info)
{
	recLogicalOpI64(info, xOR);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, ORI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

////////////////////////////////////////////////////
static void recXORI_const()
{
	g_cpuConstRegs[MIPS_Rt].UD[0] = g_cpuConstRegs[MIPS_Rs].UD[0] ^ (u64)MIPS_ImmU; // Zero-extended Immediate
}

static void recXORI_(int info)
{
	recLogicalOpI64(info, xXOR);
}

EERECOMPILE_CODEX(eeRecompileCodeRC1, XORI, XMMINFO_WRITET | XMMINFO_READS | XMMINFO_64BITOP);

#endif

} // namespace R5900::Dynarec::OpcodeImpl
