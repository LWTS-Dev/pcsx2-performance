// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Important Note to Future Developers:
//   None of the COP0 instructions are really critical performance items,
//   so don't waste time converting any more them into recompiled code
//   unless it can make them nicely compact.  Calling the C versions will
//   suffice.

#include "Common.h"
#include "COP0.h"
#include "R5900OpcodeTables.h"
#include "iR5900.h"

#include <bit>

namespace Interp = R5900::Interpreter::OpcodeImpl::COP0;
using namespace x86Emitter;

namespace R5900
{
	namespace Dynarec
	{
		namespace OpcodeImpl
		{
			namespace COP0
			{

				/*********************************************************
*   COP0 opcodes                                         *
*                                                        *
*********************************************************/

				// emits "setup" code for a COP0 branch test.  The instruction immediately following
				// this should be a conditional Jump -- JZ or JNZ normally.
				static void _setupBranchTest()
				{
					_eeFlushAllDirty();

					// COP0 branch conditionals are based on the following equation:
					//  (((psHu16(DMAC_STAT) | ~psHu16(DMAC_PCR)) & 0x3ff) == 0x3ff)
					// BC0F checks if the statement is false, BC0T checks if the statement is true.

					// note: We only want to compare the 16 bit values of DMAC_STAT and PCR.
					// But using 32-bit loads here is ok (and faster), because we mask off
					// everything except the lower 10 bits away.

					xMOV(eax, ptr[(&psHu32(DMAC_PCR))]);
					xMOV(ecx, 0x3ff); // ECX is our 10-bit mask var
					xNOT(eax);
					xOR(eax, ptr[(&psHu32(DMAC_STAT))]);
					xAND(eax, ecx);
					xCMP(eax, ecx);
				}

				void recBC0F()
				{
					const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;
					const bool swap = TrySwapDelaySlot(0, 0, 0, false);
					_setupBranchTest();
					recDoBranchImm(branchTo, JE32(0), false, swap);
				}

				void recBC0T()
				{
					const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;
					const bool swap = TrySwapDelaySlot(0, 0, 0, false);
					_setupBranchTest();
					recDoBranchImm(branchTo, JNE32(0), false, swap);
				}

				void recBC0FL()
				{
					const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;
					_setupBranchTest();
					recDoBranchImm(branchTo, JE32(0), true, false);
				}

				void recBC0TL()
				{
					const u32 branchTo = ((s32)MIPS_Imm * 4) + pc;
					_setupBranchTest();
					recDoBranchImm(branchTo, JNE32(0), true, false);
				}

				void recTLBR() { recCall(Interp::TLBR); }
				void recTLBP() { recCall(Interp::TLBP); }
				void recTLBWI() { recCall(Interp::TLBWI); }
				void recTLBWR() { recCall(Interp::TLBWR); }

				void recERET()
				{
					recBranchCall(Interp::ERET);
				}

				void recEI()
				{
					// must branch after enabling interrupts, so that anything
					// pending gets triggered properly.
					recBranchCall(Interp::EI);
				}

				void recDI()
				{
					//// No need to branch after disabling interrupts...

					//iFlushCall(0);

					//xMOV(eax, ptr[&cpuRegs.cycle ]);
					//xMOV(ptr[&g_nextBranchCycle], eax);

					//xFastCall((void*)(uptr)Interp::DI );

					// Fixes booting issues in the following games:
					// Jak X, Namco 50th anniversary, Spongebob the Movie, Spongebob Battle for Bikini Bottom,
					// The Incredibles, The Incredibles rize of the underminer, Soukou kihei armodyne, Garfield Saving Arlene, Tales of Fandom Vol. 2.
					if (!g_recompilingDelaySlot)
					{
						recompileNextInstruction(false, false); // DI execution is delayed by one instruction
					}

					xMOV(eax, ptr[&cpuRegs.CP0.n.Status]);
					xTEST(eax, 0x20006); // EXL | ERL | EDI
					xForwardJNZ8 iHaveNoIdea;
					xTEST(eax, 0x18); // KSU
					xForwardJNZ8 inUserMode;
					iHaveNoIdea.SetTarget();
					xAND(eax, static_cast<s32>(~u32{0x10000})); // EIE
					xMOV(ptr[&cpuRegs.CP0.n.Status], eax);
					inUserMode.SetTarget();
				}


#ifndef CP0_RECOMPILE

				REC_SYS(MFC0);
				REC_SYS(MTC0);

#else

				void recMFC0()
				{
					if (MIPS_Rd == 9)
					{
						// Count advances even when the destination is $zero.
						const int regt = MIPS_Rt ? _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE) : -1;
						xMOV(rcx, ptr64[&cpuRegs.cycle]);
						xADD(rcx, static_cast<s32>(scaleblockcycles_clear()));
						xMOV(ptr64[&cpuRegs.cycle], rcx); // update cycles
						xMOV(rax, rcx);
						xSUB(rax, ptr64[&cpuRegs.lastCOP0Cycle]);
						xMOV(ptr64[&cpuRegs.lastCOP0Cycle], rcx);
						// Match the interpreter's minimum increment for same-cycle reads.
						// Compare the full delta, then wrap Count without touching EntryHi.
						xCMP(rax, 1);
						xADC(eax, ptr32[&cpuRegs.CP0.n.Count]);
						xMOV(ptr32[&cpuRegs.CP0.n.Count], eax);
						if (regt >= 0)
						{
							xMOVSX(xRegister64(regt), eax);
						}
						return;
					}

					if (!MIPS_Rt)
					{
						return;
					}

					if (MIPS_Rd == 25)
					{
						if (0 == (static_cast<u32>(MIPS_Imm) & 1u)) // MFPS, register value ignored
						{
							const int regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE);
							xMOVSX(xRegister64(regt), ptr32[&cpuRegs.PERF.n.pccr]);
						}
						else if (0 == (static_cast<u32>(MIPS_Imm) & 2u)) // MFPC 0, only LSB of register matters
						{
							iFlushCall(FLUSH_INTERPRETER);
							xMOV(rax, ptr64[&cpuRegs.cycle]);
							xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
							xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
							xFastCall((void*)COP0_UpdatePCCR);

							const int regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE);
							xMOVSX(xRegister64(regt), ptr32[&cpuRegs.PERF.n.pcr0]);
						}
						else // MFPC 1
						{
							iFlushCall(FLUSH_INTERPRETER);
							xMOV(rax, ptr64[&cpuRegs.cycle]);
							xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
							xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
							xFastCall((void*)COP0_UpdatePCCR);

							const int regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE);
							xMOVSX(xRegister64(regt), ptr32[&cpuRegs.PERF.n.pcr1]);
						}

						return;
					}
					else if (MIPS_Rd == 24)
					{
						COP0_LOG("MFC0 Breakpoint debug Registers code = %x\n", cpuRegs.code & 0x3FFu);
						return;
					}

					const int regt = _allocX86reg(X86TYPE_GPR, MIPS_Rt, MODE_WRITE);
					xMOVSX(xRegister64(regt), ptr32[&cpuRegs.CP0.r[MIPS_Rd]]);
					if (MIPS_Rd == 12)
					{
						xAND(xRegister64(regt), std::bit_cast<s32>(CP0_STATUS_READ_MASK));
					}
				}

				void recMTC0()
				{
					if (GPR_IS_CONST1(MIPS_Rt))
					{
						switch (MIPS_Rd)
						{
							case 12:
								iFlushCall(FLUSH_INTERPRETER);
								xMOV(rax, ptr64[&cpuRegs.cycle]);
								xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
								xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
								xFastCall((void*)WriteCP0Status, g_cpuConstRegs[MIPS_Rt].UL[0]);
								break;

							case 16:
								iFlushCall(FLUSH_INTERPRETER);
								xFastCall((void*)WriteCP0Config, g_cpuConstRegs[MIPS_Rt].UL[0]);
								break;

							case 9:
								xMOV(rcx, ptr64[&cpuRegs.cycle]);
								xADD(rcx, static_cast<s32>(scaleblockcycles_clear()));
								xMOV(ptr64[&cpuRegs.cycle], rcx); // update cycles
								xMOV(ptr64[&cpuRegs.lastCOP0Cycle], rcx);
								xMOV(ptr32[&cpuRegs.CP0.r[9]], g_cpuConstRegs[MIPS_Rt].UL[0]);
								break;

							case 25:
								if (0 == (static_cast<u32>(MIPS_Imm) & 1u)) // MTPS
								{
									if (0 != (static_cast<u32>(MIPS_Imm) & 0x3Eu))
									{ // only effective when the register is 0
										break;
									}
									// Updates PCRs and sets the PCCR.
									iFlushCall(FLUSH_INTERPRETER);
									xMOV(rax, ptr64[&cpuRegs.cycle]);
									xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
									xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
									xFastCall((void*)COP0_UpdatePCCR);
									xMOV(ptr32[&cpuRegs.PERF.n.pccr], g_cpuConstRegs[MIPS_Rt].UL[0]);
									xFastCall((void*)COP0_DiagnosticPCCR);
								}
								else if (0 == (static_cast<u32>(MIPS_Imm) & 2u)) // MTPC 0, only LSB of register matters
								{
									xMOV(rax, ptr64[&cpuRegs.cycle]);
									xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
									xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
									xMOV(ptr32[&cpuRegs.PERF.n.pcr0], g_cpuConstRegs[MIPS_Rt].UL[0]);
									xMOV(ptr64[&cpuRegs.lastPERFCycle[0]], rax);
								}
								else // MTPC 1
								{
									xMOV(rax, ptr64[&cpuRegs.cycle]);
									xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
									xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
									xMOV(ptr32[&cpuRegs.PERF.n.pcr1], g_cpuConstRegs[MIPS_Rt].UL[0]);
									xMOV(ptr64[&cpuRegs.lastPERFCycle[1]], rax);
								}
								break;

							case 24:
								COP0_LOG("MTC0 Breakpoint debug Registers code = %x\n", cpuRegs.code & 0x3FFu);
								break;

							default:
								xMOV(ptr32[&cpuRegs.CP0.r[MIPS_Rd]], g_cpuConstRegs[MIPS_Rt].UL[0]);
								break;
						}
					}
					else
					{
						switch (MIPS_Rd)
						{
							case 12:
								_eeMoveGPRtoR(arg1reg, MIPS_Rt);
								iFlushCall(FLUSH_INTERPRETER);
								xMOV(rax, ptr64[&cpuRegs.cycle]);
								xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
								xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
								xFastCall((void*)WriteCP0Status);
								break;

							case 16:
								_eeMoveGPRtoR(arg1reg, MIPS_Rt);
								iFlushCall(FLUSH_INTERPRETER);
								xFastCall((void*)WriteCP0Config);
								break;

							case 9:
								xMOV(rcx, ptr64[&cpuRegs.cycle]);
								xADD(rcx, static_cast<s32>(scaleblockcycles_clear()));
								xMOV(ptr64[&cpuRegs.cycle], rcx); // update cycles
								_eeMoveGPRtoM((uptr)&cpuRegs.CP0.r[9], MIPS_Rt);
								xMOV(ptr64[&cpuRegs.lastCOP0Cycle], rcx);
								break;

							case 25:
								if (0 == (static_cast<u32>(MIPS_Imm) & 1u)) // MTPS
								{
									if (0 != (static_cast<u32>(MIPS_Imm) & 0x3Eu))
									{ // only effective when the register is 0
										break;
									}
									iFlushCall(FLUSH_INTERPRETER);
									xMOV(rax, ptr64[&cpuRegs.cycle]);
									xADD(rax, static_cast<s32>(scaleblockcycles_clear()));
									xMOV(ptr64[&cpuRegs.cycle], rax); // update cycles
									xFastCall((void*)COP0_UpdatePCCR);
									_eeMoveGPRtoM((uptr)&cpuRegs.PERF.n.pccr, MIPS_Rt);
									xFastCall((void*)COP0_DiagnosticPCCR);
								}
								else if (0 == (static_cast<u32>(MIPS_Imm) & 2u)) // MTPC 0, only LSB of register matters
								{
									xMOV(rcx, ptr64[&cpuRegs.cycle]);
									xADD(rcx, static_cast<s32>(scaleblockcycles_clear()));
									xMOV(ptr64[&cpuRegs.cycle], rcx); // update cycles
									_eeMoveGPRtoM((uptr)&cpuRegs.PERF.n.pcr0, MIPS_Rt);
									xMOV(ptr64[&cpuRegs.lastPERFCycle[0]], rcx);
								}
								else // MTPC 1
								{
									xMOV(rcx, ptr64[&cpuRegs.cycle]);
									xADD(rcx, static_cast<s32>(scaleblockcycles_clear()));
									xMOV(ptr64[&cpuRegs.cycle], rcx); // update cycles
									_eeMoveGPRtoM((uptr)&cpuRegs.PERF.n.pcr1, MIPS_Rt);
									xMOV(ptr64[&cpuRegs.lastPERFCycle[1]], rcx);
								}
								break;

							case 24:
								COP0_LOG("MTC0 Breakpoint debug Registers code = %x\n", cpuRegs.code & 0x3FFu);
								break;

							default:
								_eeMoveGPRtoM((uptr)&cpuRegs.CP0.r[MIPS_Rd], MIPS_Rt);
								break;
						}
					}
				}
#endif


				/*void rec(COP0) {
}

void rec(BC0F) {
}

void rec(BC0T) {
}

void rec(BC0FL) {
}

void rec(BC0TL) {
}

void rec(TLBR) {
}

void rec(TLBWI) {
}

void rec(TLBWR) {
}

void rec(TLBP) {
}*/

			} // namespace COP0
		} // namespace OpcodeImpl
	} // namespace Dynarec
} // namespace R5900
