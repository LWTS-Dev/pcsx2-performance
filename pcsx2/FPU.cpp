// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"

#include <cmath>

// Helper Macros
//****************************************************************

// IEEE 754 Values
#define PosInfinity 0x7f800000u
#define NegInfinity 0xff800000
#define posFmax 0x7F7FFFFFu
#define negFmax 0xFF7FFFFF


/*	Used in compare function to compensate for differences between IEEE 754 and the FPU.
	Setting it to ~0x00000000 = Compares Exact Value. (comment out this macro for faster Exact Compare method)
	Setting it to ~0x00000001 = Discards the least significant bit when comparing.
	Setting it to ~0x00000003 = Discards the least 2 significant bits when comparing... etc..  */
//#define comparePrecision ~0x00000001

// Operands
#define _Ft_ ((cpuRegs.code >> 16u) & 0x1Fu)
#define _Fs_ ((cpuRegs.code >> 11u) & 0x1Fu)
#define _Fd_ ((cpuRegs.code >> 6u) & 0x1Fu)

// Floats
#define FtValf fpuRegs.fpr[_Ft_].f
#define FsValf fpuRegs.fpr[_Fs_].f
#define FdValf fpuRegs.fpr[_Fd_].f
#define FAValf fpuRegs.ACC.f

// U32's
#define FtValUl fpuRegs.fpr[_Ft_].UL
#define FsValUl fpuRegs.fpr[_Fs_].UL
#define FdValUl fpuRegs.fpr[_Fd_].UL
#define FAValUl fpuRegs.ACC.UL

// S32's - useful for ensuring sign extension when needed.
#define FtValSl fpuRegs.fpr[_Ft_].SL
#define FsValSl fpuRegs.fpr[_Fs_].SL
#define FdValSl fpuRegs.fpr[_Fd_].SL
#define FAValSl fpuRegs.ACC.SL

// FPU Control Reg (FCR31)
#define _ContVal_ fpuRegs.fprc[31]

// FCR31 Flags
#define FPUflagC 0X00800000u
#define FPUflagI 0X00020000u
#define FPUflagD 0X00010000u
#define FPUflagO 0X00008000u
#define FPUflagU 0X00004000u
#define FPUflagSI 0X00000040u
#define FPUflagSD 0X00000020u
#define FPUflagSO 0X00000010u
#define FPUflagSU 0X00000008u

//****************************************************************

// If we have an infinity value, then Overflow has occured.
bool checkOverflow(u32& xReg, u32 cFlagsToSet)
{
	if ((xReg & ~0x80000000) == PosInfinity)
	{
		/*Console.Warning( "FPU OVERFLOW!: Changing to +/-Fmax!!!!!!!!!!!!\n" );*/
		xReg = (xReg & 0x80000000) | posFmax;
		_ContVal_ |= (cFlagsToSet);
		return true;
	}
	else if (cFlagsToSet & FPUflagO)
	{
		_ContVal_ &= ~FPUflagO;
	}

	return false;
}

// If we have a denormal value, then Underflow has occured.
bool checkUnderflow(u32& xReg, u32 cFlagsToSet)
{
	if (((xReg & 0x7F800000u) == 0) && ((xReg & 0x007FFFFFu) != 0))
	{
		/*Console.Warning( "FPU UNDERFLOW!: Changing to +/-0!!!!!!!!!!!!\n" );*/
		xReg &= 0x80000000;
		_ContVal_ |= (cFlagsToSet);
		return true;
	}
	else if (cFlagsToSet & FPUflagU)
	{
		_ContVal_ &= ~FPUflagU;
	}

	return false;
}

PCSX2_FORCE_INLINE u32 fp_max(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0) ? std::min(static_cast<s32>(a), static_cast<s32>(b)) : std::max(static_cast<s32>(a), static_cast<s32>(b));
}

PCSX2_FORCE_INLINE u32 fp_min(u32 a, u32 b)
{
	return (static_cast<s32>(a) < 0 && static_cast<s32>(b) < 0) ? std::max(static_cast<s32>(a), static_cast<s32>(b)) : std::min(static_cast<s32>(a), static_cast<s32>(b));
}

/*	Checks if Divide by Zero will occur. (z/y = x)
	cFlagsToSet1 = Flags to set if (z != 0)
	cFlagsToSet2 = Flags to set if (z == 0)
	( Denormals are counted as "0" )
*/
bool checkDivideByZero(u32& xReg, u32 yDivisorReg, u32 zDividendReg, u32 cFlagsToSet1, u32 cFlagsToSet2)
{

	if ((yDivisorReg & 0x7F800000u) == 0)
	{
		_ContVal_ |= ((zDividendReg & 0x7F800000u) == 0) ? cFlagsToSet2 : cFlagsToSet1;
		xReg = ((yDivisorReg ^ zDividendReg) & 0x80000000) | posFmax;
		return true;
	}

	return false;
}

/*	Clears the "Cause Flags" of the Control/Status Reg
	The "EE Core Users Manual" implies that all the Cause flags are cleared every instruction...
	But, the "EE Core Instruction Set Manual" says that only certain Cause Flags are cleared
	for specific instructions... I'm just setting them to clear when the Instruction Set Manual
	says to... (cottonvibes)
*/
#define clearFPUFlags(cFlags) \
	{ \
		_ContVal_ &= ~(cFlags); \
	}

#ifdef comparePrecision
// This compare discards the least-significant bit(s) in order to solve some rounding issues.
#define C_cond_S(cond) \
	{ \
		FPRreg tempA, tempB; \
		tempA.UL = FsValUl & comparePrecision; \
		tempB.UL = FtValUl & comparePrecision; \
		_ContVal_ = ((tempA.f)cond(tempB.f)) ? \
		                (_ContVal_ | FPUflagC) : \
		                (_ContVal_ & ~FPUflagC); \
	}
#else
// Used for Comparing; This compares if the floats are exactly the same.
#define C_cond_S(cond) \
	{ \
		_ContVal_ = (fpuDouble(FsValUl) cond fpuDouble(FtValUl)) ? \
		                (_ContVal_ | FPUflagC) : \
		                (_ContVal_ & ~FPUflagC); \
	}
#endif

// Conditional Branch
#define BC1(cond) \
	if (cond) \
	{ \
		intDoBranch(MIPS_BranchTarget); \
	}

// Conditional Branch
#define BC1L(cond) \
	if (cond) \
	{ \
		intDoBranch(MIPS_BranchTarget); \
	} \
	else \
		cpuRegs.pc += 4;

namespace R5900
{
	namespace Interpreter
	{
		namespace OpcodeImpl
		{
			namespace COP1
			{

				//****************************************************************
				// FPU Opcodes
				//****************************************************************

				float fpuDouble(u32 f)
				{
					switch (f & 0x7f800000u)
					{
						case 0x0:
							f &= 0x80000000;
							return *(float*)&f;
							break;
						case 0x7f800000u:
							f = (f & 0x80000000) | 0x7f7fffffu;
							return *(float*)&f;
							break;
						default:
							return *(float*)&f;
							break;
					}
				}

				void ABS_S()
				{
					FdValUl = FsValUl & 0x7fffffffu;
					clearFPUFlags(FPUflagO | FPUflagU);
				}

				void ADD_S()
				{
					FdValf = fpuDouble(FsValUl) + fpuDouble(FtValUl);
					if (checkOverflow(FdValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FdValUl, FPUflagU | FPUflagSU);
				}

				void ADDA_S()
				{
					FAValf = fpuDouble(FsValUl) + fpuDouble(FtValUl);
					if (checkOverflow(FAValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FAValUl, FPUflagU | FPUflagSU);
				}

				void BC1F()
				{
					BC1((_ContVal_ & FPUflagC) == 0);
				}

				void BC1FL()
				{
					BC1L((_ContVal_ & FPUflagC) == 0); // Equal to 0
				}

				void BC1T()
				{
					BC1((_ContVal_ & FPUflagC) != 0);
				}

				void BC1TL()
				{
					BC1L((_ContVal_ & FPUflagC) != 0); // different from 0
				}

				void C_EQ()
				{
					C_cond_S(==);
				}

				void C_F()
				{
					clearFPUFlags(FPUflagC); //clears C regardless
				}

				void C_LE()
				{
					C_cond_S(<=);
				}

				void C_LT()
				{
					C_cond_S(<);
				}

				void CFC1()
				{
					if (!MIPS_Rt)
					{
						return;
					}

					if (_Fs_ == 31)
					{
						cpuRegs.GPR.r[MIPS_Rt].SD[0] = (s32)fpuRegs.fprc[31]; // force sign extension to 64 bit
					}
					else if (_Fs_ == 0)
					{
						cpuRegs.GPR.r[MIPS_Rt].SD[0] = 0x2E00;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rt].SD[0] = 0;
					}
				}

				void CTC1()
				{
					if (_Fs_ != 31)
					{
						return;
					}
					fpuRegs.fprc[_Fs_] = cpuRegs.GPR.r[MIPS_Rt].UL[0];
				}

				void CVT_S()
				{
					FdValf = (float)FsValSl;
				}

				void CVT_W()
				{
					if ((FsValUl & 0x7F800000u) <= 0x4E800000)
					{
						FdValSl = (s32)FsValf;
					}
					else if ((FsValUl & 0x80000000) == 0)
					{
						FdValUl = 0x7fffffffu;
					}
					else
					{
						FdValUl = 0x80000000;
					}
				}

				void DIV_S()
				{
					if (checkDivideByZero(FdValUl, FtValUl, FsValUl, FPUflagD | FPUflagSD, FPUflagI | FPUflagSI))
					{
						return;
					}
					FdValf = fpuDouble(FsValUl) / fpuDouble(FtValUl);
					if (checkOverflow(FdValUl, 0))
					{
						return;
					}
					checkUnderflow(FdValUl, 0);
				}

				/*	The Instruction Set manual has an overly complicated way of
	determining the flags that are set. Hopefully this shorter
	method provides a similar outcome and is faster. (cottonvibes)
*/
				void MADD_S()
				{
					FPRreg temp;
					temp.f = fpuDouble(FsValUl) * fpuDouble(FtValUl);
					FdValf = fpuDouble(FAValUl) + fpuDouble(temp.UL);
					if (checkOverflow(FdValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FdValUl, FPUflagU | FPUflagSU);
				}

				void MADDA_S()
				{
					FAValf += fpuDouble(FsValUl) * fpuDouble(FtValUl);
					if (checkOverflow(FAValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FAValUl, FPUflagU | FPUflagSU);
				}

				void MAX_S()
				{
					FdValUl = fp_max(FsValUl, FtValUl);
					clearFPUFlags(FPUflagO | FPUflagU);
				}

				void MFC1()
				{
					if (!MIPS_Rt)
					{
						return;
					}
					cpuRegs.GPR.r[MIPS_Rt].SD[0] = FsValSl; // sign extension into 64bit
				}

				void MIN_S()
				{
					FdValUl = fp_min(FsValUl, FtValUl);
					clearFPUFlags(FPUflagO | FPUflagU);
				}

				void MOV_S()
				{
					FdValUl = FsValUl;
				}

				void MSUB_S()
				{
					FPRreg temp;
					temp.f = fpuDouble(FsValUl) * fpuDouble(FtValUl);
					FdValf = fpuDouble(FAValUl) - fpuDouble(temp.UL);
					if (checkOverflow(FdValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FdValUl, FPUflagU | FPUflagSU);
				}

				void MSUBA_S()
				{
					FAValf -= fpuDouble(FsValUl) * fpuDouble(FtValUl);
					if (checkOverflow(FAValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FAValUl, FPUflagU | FPUflagSU);
				}

				void MTC1()
				{
					FsValUl = cpuRegs.GPR.r[MIPS_Rt].UL[0];
				}

				void MUL_S()
				{
					FdValf = fpuDouble(FsValUl) * fpuDouble(FtValUl);
					if (checkOverflow(FdValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FdValUl, FPUflagU | FPUflagSU);
				}

				void MULA_S()
				{
					FAValf = fpuDouble(FsValUl) * fpuDouble(FtValUl);
					if (checkOverflow(FAValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FAValUl, FPUflagU | FPUflagSU);
				}

				void NEG_S()
				{
					FdValUl = (FsValUl ^ 0x80000000);
					clearFPUFlags(FPUflagO | FPUflagU);
				}

				void RSQRT_S()
				{
					FPRreg temp;
					clearFPUFlags(FPUflagD | FPUflagI);

					if ((FtValUl & 0x7F800000u) == 0)
					{ // Ft is zero (Denormals are Zero)
						_ContVal_ |= FPUflagD | FPUflagSD;
						FdValUl = (FtValUl & 0x80000000) | posFmax;
						return;
					}
					else if (FtValUl & 0x80000000)
					{ // Ft is negative
						_ContVal_ |= FPUflagI | FPUflagSI;
						temp.f = sqrt(fabs(fpuDouble(FtValUl)));
						FdValf = fpuDouble(FsValUl) / fpuDouble(temp.UL);
					}
					else
					{
						FdValf = fpuDouble(FsValUl) / sqrt(fpuDouble(FtValUl));
					} // Ft is positive and not zero

					if (checkOverflow(FdValUl, 0))
					{
						return;
					}
					checkUnderflow(FdValUl, 0);
				}

				void SQRT_S()
				{
					clearFPUFlags(FPUflagI | FPUflagD);

					if ((FtValUl & 0x7F800000u) == 0) // If Ft = +/-0
					{
						FdValUl = FtValUl & 0x80000000; // result is 0
					}
					else if (FtValUl & 0x80000000)
					{ // If Ft is Negative
						_ContVal_ |= FPUflagI | FPUflagSI;
						FdValf = sqrt(fabs(fpuDouble(FtValUl)));
					}
					else
					{
						FdValf = sqrt(fpuDouble(FtValUl)); // If Ft is Positive
					}
				}

				void SUB_S()
				{
					FdValf = fpuDouble(FsValUl) - fpuDouble(FtValUl);
					if (checkOverflow(FdValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FdValUl, FPUflagU | FPUflagSU);
				}

				void SUBA_S()
				{
					FAValf = fpuDouble(FsValUl) - fpuDouble(FtValUl);
					if (checkOverflow(FAValUl, FPUflagO | FPUflagSO))
					{
						return;
					}
					checkUnderflow(FAValUl, FPUflagU | FPUflagSU);
				}

			} // End Namespace COP1

			/////////////////////////////////////////////////////////////////////
			// COP1 (FPU)  Load/Store Instructions

			// These are actually EE opcodes but since they're related to FPU registers and such they
			// seem more appropriately located here.

			void LWC1()
			{
				u32 addr;
				addr = cpuRegs.GPR.r[MIPS_Rs].UL[0] + (s16)(cpuRegs.code & 0xffffu); // force sign extension to 32bit
				if (addr & 0x00000003u)
				{
					Console.Error("FPU (LWC1 Opcode): Invalid Unaligned Memory Address");
					return;
				} // Should signal an exception?
				fpuRegs.fpr[MIPS_Rt].UL = memRead32(addr);
			}

			void SWC1()
			{
				u32 addr;
				addr = cpuRegs.GPR.r[MIPS_Rs].UL[0] + (s16)(cpuRegs.code & 0xffffu); // force sign extension to 32bit
				if (addr & 0x00000003u)
				{
					Console.Error("FPU (SWC1 Opcode): Invalid Unaligned Memory Address");
					return;
				} // Should signal an exception?
				memWrite32(addr, fpuRegs.fpr[MIPS_Rt].UL);
			}

		} // namespace OpcodeImpl
	} // namespace Interpreter
} // namespace R5900
