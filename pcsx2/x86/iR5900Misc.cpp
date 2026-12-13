// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Common.h"
#include "iR5900.h"
#include "R5900OpcodeTables.h"

using namespace x86Emitter;

namespace R5900
{
	namespace Dynarec
	{

		// R5900 branch helper!
		// Recompiles code for a branch test and/or skip, complete with delay slot
		// handling.  Note, for "likely" branches use iDoBranchImm_Likely instead, which
		// handles delay slots differently.
		// Parameters:
		//   jmpSkip - This parameter is the result of the appropriate J32 instruction
		//   (usually JZ32 or JNZ32).
		void recDoBranchImm(u32 branchTo, u32* jmpSkip, bool isLikely, bool swappedDelaySlot)
		{
			// First up is the Branch Taken Path : Save the recompiler's state, compile the
			// DelaySlot, and issue a BranchTest insertion.  The state is reloaded below for
			// the "did not branch" path (maintains consts, register allocations, and other optimizations).

			if (!swappedDelaySlot)
			{
				SaveBranchState();
				recompileNextInstruction(true, false);
			}

			SetBranchImm(branchTo);

			// Jump target when the branch is *not* taken, skips the branchtest code
			// insertion above.
			x86SetJ32(jmpSkip);

			// if it's a likely branch then we'll need to skip the delay slot here, since
			// MIPS cancels the delay slot instruction when branches aren't taken.
			if (!swappedDelaySlot)
			{
				LoadBranchState();
				if (!isLikely)
				{
					pc -= 4; // instruction rewinder for delay slot, if non-likely.
					recompileNextInstruction(true, false);
				}
			}

			SetBranchImm(pc); // start a new recompiled block.
		}

		namespace OpcodeImpl
		{

			////////////////////////////////////////////////////
			//static void recCACHE() {
			//	xMOV(ptr32[&cpuRegs.code], cpuRegs.code );
			//	xMOV(ptr32[&cpuRegs.pc], pc );
			//	iFlushCall(FLUSH_EVERYTHING);
			//	xFastCall((void*)(uptr)CACHE );
			//	//branch = 2;
			//
			//	xCMP(ptr32[(u32*)((int)&cpuRegs.pc)], pc);
			//	j8Ptr[0] = JE8(0);
			//	xRET();
			//	x86SetJ8(j8Ptr[0]);
			//}


			void recPREF()
			{
			}

			void recSYNC()
			{
			}

			void recMFSA()
			{
				if (!MIPS_Rd)
				{
					return;
				}

				// zero-extended
				if (const int mmreg = _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rd, MODE_WRITE); mmreg >= 0)
				{
					// Replace lane 0, zero lane 1 and preserve the high 64 bits.
					xINSERTPS(xRegisterSSE(mmreg), ptr32[&cpuRegs.sa], 0x02);
				}
				else if (const int gprreg = _allocIfUsedGPRtoX86(MIPS_Rd, MODE_WRITE); gprreg >= 0)
				{
					xMOV(xRegister32(gprreg), ptr32[&cpuRegs.sa]);
				}
				else
				{
					_deleteEEreg(MIPS_Rd, 0);
					xMOV(eax, ptr32[&cpuRegs.sa]);
					xMOV(ptr64[&cpuRegs.GPR.r[MIPS_Rd].UD[0]], rax);
				}
			}

			// SA is a four-bit byte offset. Mask before storing so the next
			// QFSRV can consume a single store without a memory read-modify-write.
			static void EmitShiftAmount(u32 unit_shift, u32 toggle)
			{
				const u32 mask = 15u >> unit_shift;
				toggle &= mask;
				const bool known = !MIPS_Rs || GPR_IS_CONST1(MIPS_Rs);
				if (known)
				{
					const u32 input = MIPS_Rs ? g_cpuConstRegs[MIPS_Rs].UL[0] : 0;
					xMOV(ptr32[&cpuRegs.sa], ((input & mask) ^ toggle) << unit_shift);
					return;
				}
				_eeMoveGPRtoR(eax, MIPS_Rs);
				xAND(eax, mask);
				if (toggle)
				{
					xXOR(eax, toggle);
				}
				if (unit_shift)
				{
					xSHL(eax, 1);
				}
				xMOV(ptr32[&cpuRegs.sa], eax);
			}

			void recMTSA()
			{
				EmitShiftAmount(0, 0);
			}

			void recMTSAB()
			{
				EmitShiftAmount(0, static_cast<u32>(MIPS_Imm));
			}

			void recMTSAH()
			{
				EmitShiftAmount(1, static_cast<u32>(MIPS_Imm));
			}

			void recNULL()
			{
				Console.Error("EE: Unimplemented op %x", cpuRegs.code);
			}

			////////////////////////////////////////////////////
			void recUnknown()
			{
				// TODO : Unknown ops should throw an exception.
				Console.Error("EE: Unrecognized op %x", cpuRegs.code);
			}

			void recMMI_Unknown()
			{
				// TODO : Unknown ops should throw an exception.
				Console.Error("EE: Unrecognized MMI op %x", cpuRegs.code);
			}

			void recCOP0_Unknown()
			{
				// TODO : Unknown ops should throw an exception.
				Console.Error("EE: Unrecognized COP0 op %x", cpuRegs.code);
			}

			void recCOP1_Unknown()
			{
				// TODO : Unknown ops should throw an exception.
				Console.Error("EE: Unrecognized FPU/COP1 op %x", cpuRegs.code);
			}

			/**********************************************************
*    UNHANDLED YET OPCODES
*
**********************************************************/

			// Suikoden 3 uses it a lot
			void recCACHE() //Interpreter only!
			{
				//xMOV(ptr32[&cpuRegs.code], (u32)cpuRegs.code );
				//xMOV(ptr32[&cpuRegs.pc], (u32)pc );
				//iFlushCall(FLUSH_EVERYTHING);
				//xFastCall((void*)(uptr)R5900::Interpreter::OpcodeImpl::CACHE );
				//branch = 2;
			}

			void recTGE()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TGE);
			}

			void recTGEU()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TGEU);
			}

			void recTLT()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TLT);
			}

			void recTLTU()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TLTU);
			}

			void recTEQ()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TEQ);
			}

			void recTNE()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TNE);
			}

			void recTGEI()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TGEI);
			}

			void recTGEIU()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TGEIU);
			}

			void recTLTI()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TLTI);
			}

			void recTLTIU()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TLTIU);
			}

			void recTEQI()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TEQI);
			}

			void recTNEI()
			{
				recBranchCall(R5900::Interpreter::OpcodeImpl::TNEI);
			}

		} // namespace OpcodeImpl
	} // namespace Dynarec
} // namespace R5900
