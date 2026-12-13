// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <array>
#include <bit>

#include "Common.h"
#include "GS/MultiISA.h"
#include "R5900OpcodeTables.h"
#include "iR5900.h"
#include "common/BitUtils.h"

using namespace x86Emitter;

namespace Interp = R5900::Interpreter::OpcodeImpl::MMI;

namespace R5900
{
	namespace Dynarec
	{
		namespace OpcodeImpl
		{
			namespace MMI
			{

#ifndef MMI_RECOMPILE

				REC_FUNC_DEL(PLZCW, MIPS_Rd);

				REC_FUNC_DEL(PMFHL, MIPS_Rd);
				REC_FUNC_DEL(PMTHL, MIPS_Rd);

				REC_FUNC_DEL(PSRLW, MIPS_Rd);
				REC_FUNC_DEL(PSRLH, MIPS_Rd);

				REC_FUNC_DEL(PSRAH, MIPS_Rd);
				REC_FUNC_DEL(PSRAW, MIPS_Rd);

				REC_FUNC_DEL(PSLLH, MIPS_Rd);
				REC_FUNC_DEL(PSLLW, MIPS_Rd);

#else

				struct ThreeRegisters
				{
					u32 destination;
					u32 source;
					u32 target;
				};

				static bool CanUse3Arg(const ThreeRegisters& regs)
				{
					if (regs.destination == regs.source)
					{
						return true;
					}
					if (regs.destination != regs.target)
					{
						return true;
					}
					return x86Emitter::use_avx;
				}

				template <typename Op>
				static void ThreeArg(const Op& op, u32 d, u32 s, u32 t)
				{
					if (CanUse3Arg({d, s, t}))
					{
						op(xRegisterSSE(static_cast<int>(d)), xRegisterSSE(static_cast<int>(s)), xRegisterSSE(static_cast<int>(t)));
					}
					else
					{
						int const t0reg = _allocTempXMMreg(XMMT_INT);
						xMOVDQA(xRegisterSSE(t0reg), xRegisterSSE(static_cast<int>(t)));
						xMOVDQA(xRegisterSSE(static_cast<int>(d)), xRegisterSSE(static_cast<int>(s)));
						op(xRegisterSSE(static_cast<int>(d)), xRegisterSSE(t0reg));
						_freeXMMreg(t0reg);
					}
				}

				void recPLZCW()
				{
					int x86regs = -1;
					int xmmregs = -1;

					if (!MIPS_Rd)
					{
						return;
					}

					// TODO(Stenzek): Don't flush to memory at the end here. Careful of Rs == Rd.

					EE::Profiler.EmitOp(eeOpcode::PLZCW);

					if (GPR_IS_CONST1(MIPS_Rs))
					{
						_eeOnWriteReg(MIPS_Rd, 0);
						_deleteEEreg(MIPS_Rd, 0);
						GPR_SET_CONST(MIPS_Rd);

						// Return the leading sign bits, excluding the original bit
						g_cpuConstRegs[MIPS_Rd].UL[0] = Common::CountLeadingSignBits(g_cpuConstRegs[MIPS_Rs].SL[0]) - 1;
						g_cpuConstRegs[MIPS_Rd].UL[1] = Common::CountLeadingSignBits(g_cpuConstRegs[MIPS_Rs].SL[1]) - 1;

						return;
					}

					_eeOnWriteReg(MIPS_Rd, 0);

					xmmregs = _checkXMMreg(XMMTYPE_GPRREG, MIPS_Rs, MODE_READ);
					if (xmmregs >= 0)
					{
						xMOVD(eax, xRegisterSSE(xmmregs));
					}
					else
					{
						x86regs = _checkX86reg(X86TYPE_GPR, MIPS_Rs, MODE_READ);
						if (x86regs >= 0)
						{
							xMOV(eax, xRegister32(x86regs));
						}
						else
						{
							xMOV(eax, ptr[&cpuRegs.GPR.r[MIPS_Rs].UL[0]]);
						}
					}

					_deleteEEreg(MIPS_Rd, DELETE_REG_FREE_NO_WRITEBACK);

					// Count the number of leading bits (MSB) that match the sign bit, excluding the sign
					// bit itself.

					// Strategy: If the sign bit is set, then negate the value.  And that way the same
					// bitcompare can be used for either bit status.  but be warned!  BSR returns undefined
					// results if the EAX is zero, so we need to have special checks for zeros before
					// using it.

					// --- first word ---

					xMOV(ecx, 31);
					xTEST(eax, eax); // TEST sets the sign flag accordingly.
					u8* label_notSigned = JNS8(0);
					xNOT(eax);
					x86SetJ8(label_notSigned);

					xBSR(eax, eax);
					u8* label_Zeroed = JZ8(0); // If BSR sets the ZF, eax is "trash"
					xSUB(ecx, eax);
					xDEC(ecx); // PS2 doesn't count the first bit

					x86SetJ8(label_Zeroed);
					xMOV(ptr[&cpuRegs.GPR.r[MIPS_Rd].UL[0]], ecx);

					// second word

					if (xmmregs >= 0)
					{
						xPEXTR.D(eax, xRegisterSSE(xmmregs), 1);
					}
					else if (x86regs >= 0)
					{
						xMOV(rax, xRegister64(x86regs));
						xSHR(rax, 32);
					}
					else
					{
						xMOV(eax, ptr[&cpuRegs.GPR.r[MIPS_Rs].UL[1]]);
					}

					xMOV(ecx, 31);
					xTEST(eax, eax); // TEST sets the sign flag accordingly.
					label_notSigned = JNS8(0);
					xNOT(eax);
					x86SetJ8(label_notSigned);

					xBSR(eax, eax);
					label_Zeroed = JZ8(0); // If BSR sets the ZF, eax is "trash"
					xSUB(ecx, eax);
					xDEC(ecx); // PS2 doesn't count the first bit

					x86SetJ8(label_Zeroed);
					xMOV(ptr[&cpuRegs.GPR.r[MIPS_Rd].UL[1]], ecx);

					GPR_DEL_CONST(MIPS_Rd);
				}

				void recPMFHL()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMFHL);

					int const info = eeRecompileCodeXMM(XMMINFO_WRITED | XMMINFO_READLO | XMMINFO_READHI);

					int t0reg;

					switch (MIPS_Sa)
					{
						case 0x00: // LW

							t0reg = _allocTempXMMreg(XMMT_INT);
							xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_HI), 0x88);
							xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), 0x88);
							xPUNPCK.LDQ(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));

							_freeXMMreg(t0reg);
							break;

						case 0x01: // UW
							t0reg = _allocTempXMMreg(XMMT_INT);
							xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_HI), 0xdd);
							xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), 0xdd);
							xPUNPCK.LDQ(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
							_freeXMMreg(t0reg);
							break;

						case 0x02: // SLW
							// fall to interp
							_deleteEEreg(MIPS_Rd, 0);
							iFlushCall(FLUSH_INTERPRETER); // since calling CALLFunc
							xFastCall(reinterpret_cast<const void*>(R5900::Interpreter::OpcodeImpl::MMI::PMFHL));
							break;

						case 0x03: // LH
							t0reg = _allocTempXMMreg(XMMT_INT);
							xPSHUF.LW(xRegisterSSE(t0reg), xRegisterSSE(EEREC_HI), 0x88);
							xPSHUF.LW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), 0x88);
							xPSHUF.HW(xRegisterSSE(t0reg), xRegisterSSE(t0reg), 0x88);
							xPSHUF.HW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D), 0x88);
							xPSRL.DQ(xRegisterSSE(t0reg), 4);
							xPSRL.DQ(xRegisterSSE(EEREC_D), 4);
							xPUNPCK.LDQ(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
							_freeXMMreg(t0reg);
							break;

						case 0x04: // SH
							if (EEREC_D == EEREC_HI)
							{
								xPACK.SSDW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO));
								xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D), 0x72);
							}
							else
							{
								xPACK.SSDW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_HI));

								// shuffle so a1a0b1b0->a1b1a0b0
								xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D), 0xd8);
							}
							break;
						default:
							Console.Error("PMFHL??  *pcsx2 head esplode!*");
							pxFail("PMFHL??  *pcsx2 head esplode!*");
					}

					_clearNeededXMMregs();
				}

				void recPMTHL()
				{
					if (MIPS_Sa != 0)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMTHL);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READLO | XMMINFO_READHI | XMMINFO_WRITELO | XMMINFO_WRITEHI);

					xBLEND.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_S), 0x5);
					xSHUF.PS(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_S), 0xdd);
					xSHUF.PS(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI), 0x72);

					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSRLH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSRLH);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					if ((MIPS_Sa & 0xfu) == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						xPSRL.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), MIPS_Sa & 0xfu);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSRLW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSRLW);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Sa == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						xPSRL.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), MIPS_Sa);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSRAH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSRAH);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					if ((MIPS_Sa & 0xfu) == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						xPSRA.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), MIPS_Sa & 0xfu);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSRAW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSRAW);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Sa == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						xPSRA.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), MIPS_Sa);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSLLH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSLLH);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					if ((MIPS_Sa & 0xfu) == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						xPSLL.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), MIPS_Sa & 0xfu);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSLLW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSLLW);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Sa == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						xPSLL.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), MIPS_Sa);
					}
					_clearNeededXMMregs();
				}

				/*
void recMADD()
{
}

void recMADDU()
{
}

void recPLZCW()
{
}
*/

#endif

/*********************************************************
*   MMI0 opcodes                                         *
*                                                        *
*********************************************************/
#ifndef MMI0_RECOMPILE

				REC_FUNC_DEL(PADDB, MIPS_Rd);
				REC_FUNC_DEL(PADDH, MIPS_Rd);
				REC_FUNC_DEL(PADDW, MIPS_Rd);
				REC_FUNC_DEL(PADDSB, MIPS_Rd);
				REC_FUNC_DEL(PADDSH, MIPS_Rd);
				REC_FUNC_DEL(PADDSW, MIPS_Rd);
				REC_FUNC_DEL(PSUBB, MIPS_Rd);
				REC_FUNC_DEL(PSUBH, MIPS_Rd);
				REC_FUNC_DEL(PSUBW, MIPS_Rd);
				REC_FUNC_DEL(PSUBSB, MIPS_Rd);
				REC_FUNC_DEL(PSUBSH, MIPS_Rd);
				REC_FUNC_DEL(PSUBSW, MIPS_Rd);

				REC_FUNC_DEL(PMAXW, MIPS_Rd);
				REC_FUNC_DEL(PMAXH, MIPS_Rd);

				REC_FUNC_DEL(PCGTW, MIPS_Rd);
				REC_FUNC_DEL(PCGTH, MIPS_Rd);
				REC_FUNC_DEL(PCGTB, MIPS_Rd);

				REC_FUNC_DEL(PEXTLW, MIPS_Rd);

				REC_FUNC_DEL(PPACW, MIPS_Rd);
				REC_FUNC_DEL(PEXTLH, MIPS_Rd);
				REC_FUNC_DEL(PPACH, MIPS_Rd);
				REC_FUNC_DEL(PEXTLB, MIPS_Rd);
				REC_FUNC_DEL(PPACB, MIPS_Rd);
				REC_FUNC_DEL(PEXT5, MIPS_Rd);
				REC_FUNC_DEL(PPAC5, MIPS_Rd);

#else

				////////////////////////////////////////////////////
				void recPMAXW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMAXW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					if (EEREC_S == EEREC_T)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
					}
					else
					{
						xPMAX.SD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				// Gather even elements from Rt into the low half and Rs into
				// the high half. A zero source needs no register or second shuffle.
				template <u32 Bytes>
				static void PackEvenElements()
				{
					alignas(16) static constexpr std::array<u8, 32> masks = [] {
						std::array<u8, 32> result{};
						result.fill(0x80);
						for (u32 i = 0; i < 8; ++i)
						{
							const u8 index = static_cast<u8>(i + (i / Bytes) * Bytes);
							result[i] = index;
							result[24 + i] = index;
						}
						return result;
					}();
					const int info = eeRecompileCodeXMM((MIPS_Rs ? XMMINFO_READS : XMMINFO_NONE) |
														(MIPS_Rt ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);
					const xRegisterSSE dst(EEREC_D);
					if (!MIPS_Rs && !MIPS_Rt)
					{
						xPXOR(dst, dst);
					}
					else if (!MIPS_Rs)
					{
						xPSHUF.B(dst, xRegisterSSE(EEREC_T), ptr[masks.data()]);
					}
					else if (!MIPS_Rt)
					{
						xPSHUF.B(dst, xRegisterSSE(EEREC_S), ptr[masks.data() + 16]);
					}
					else if constexpr (Bytes == 4)
					{
						if (CanUse3Arg({static_cast<u32>(EEREC_D), static_cast<u32>(EEREC_T), static_cast<u32>(EEREC_S)}))
						{
							xSHUF.PS(dst, xRegisterSSE(EEREC_T), xRegisterSSE(EEREC_S), 0x88);
						}
						else
						{
							// Two-operand SSE with Rd == Rs. Swap the packed halves.
							xSHUF.PS(dst, xRegisterSSE(EEREC_T), 0x88);
							xPSHUF.D(dst, dst, 0x4e);
						}
					}
					else if (MIPS_Rs == MIPS_Rt)
					{
						xPSHUF.B(dst, xRegisterSSE(EEREC_T), ptr[masks.data()]);
						xPUNPCK.LQDQ(dst, dst);
					}
					else
					{
						const int temp = _allocTempXMMreg(XMMT_INT);
						xPSHUF.B(xRegisterSSE(temp), xRegisterSSE(EEREC_S), ptr[masks.data()]);
						xPSHUF.B(dst, xRegisterSSE(EEREC_T), ptr[masks.data()]);
						xPUNPCK.LQDQ(dst, xRegisterSSE(temp));
						_freeXMMreg(temp);
					}
					_clearNeededXMMregs();
				}

				void recPPACW()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::PPACW);
					PackEvenElements<4>();
				}

				void recPPACH()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::PPACH);
					PackEvenElements<2>();
				}

				void recPPACB()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::PPACB);
					PackEvenElements<1>();
				}

				void recPEXT5()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXT5);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);

					xPSLL.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T), 22); // for bit 5..9
					xPSRL.W(xRegisterSSE(t1reg), xRegisterSSE(EEREC_T), 15); // for bit 15
					xPSRL.D(xRegisterSSE(t0reg), 27);
					xPSLL.D(xRegisterSSE(t1reg), 20);
					xPOR(xRegisterSSE(t0reg), xRegisterSSE(t1reg));

					xPSLL.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_T), 17); // for bit 10..14
					xPSLL.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), 27); // for bit 0..4
					xPSRL.D(xRegisterSSE(EEREC_D), 27);
					xPSRL.W(xRegisterSSE(t1reg), 11);
					xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t1reg));

					xPSLL.W(xRegisterSSE(EEREC_D), 3);
					xPSLL.W(xRegisterSSE(t0reg), 11);
					xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPPAC5()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PPAC5);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);

					xPSLL.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T), 8); // for bit 10..14
					xPSRL.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_T), 31); // for bit 15
					xPSRL.D(xRegisterSSE(t0reg), 17);
					xPSLL.D(xRegisterSSE(t1reg), 15);
					xPOR(xRegisterSSE(t0reg), xRegisterSSE(t1reg));

					xPSRL.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_T), 11); // for bit 5..9
					xPSLL.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), 24); // for bit 0..4
					xPSRL.D(xRegisterSSE(EEREC_D), 27);
					xPSLL.D(xRegisterSSE(t1reg), 5);
					xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t1reg));

					xPCMP.EQD(xRegisterSSE(t1reg), xRegisterSSE(t1reg));
					xPSRL.D(xRegisterSSE(t1reg), 22);
					xPAND(xRegisterSSE(EEREC_D), xRegisterSSE(t1reg));
					xPANDN(xRegisterSSE(t1reg), xRegisterSSE(t0reg));
					xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t1reg));

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMAXH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMAXH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPMAX.SW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCGTB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCGTB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPCMP.GTB, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCGTH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCGTH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPCMP.GTW, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCGTW()
				{
					//TODO:optimize RS | RT== 0
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCGTW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPCMP.GTD, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDSB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDSB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPADD.SB(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDSH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDSH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPADD.SW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				//NOTE: check kh2 movies if changing this
				void recPADDSW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDSW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);
					int const t2reg = _allocTempXMMreg(XMMT_INT);

					// The idea is:
					//  s = x + y; (wrap-arounded)
					//  if Sign(x) == Sign(y) && Sign(s) != Sign(x) && Sign(x) == 0 then positive overflow (clamp with 0x7fffffff)
					//  if Sign(x) == Sign(y) && Sign(s) != Sign(x) && Sign(x) == 1 then negative overflow (clamp with 0x80000000)

					if (EEREC_S == EEREC_T)
					{
						if (EEREC_D == EEREC_S)
						{
							xMOVDQA(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S));
						}

						// normal addition
						xPADD.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(EEREC_D == EEREC_S ? t0reg : EEREC_S), xRegisterSSE(EEREC_D));
					}
					else
					{
						// get sign bit
						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T)); // Sign(Rs) != Sign(Rt)

						// normal addition
						xPADD.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						xPXOR(xRegisterSSE(t1reg), xRegisterSSE(EEREC_D == EEREC_S ? EEREC_T : EEREC_S), xRegisterSSE(EEREC_D)); // Sign(Rs) != Sign(Rd)
						xPANDN(xRegisterSSE(t0reg), xRegisterSSE(t1reg)); // (Sign(Rs) == Sign(Rt)) & (Sign(Rs) != Sign(Rd))
					}

					xPSRA.D(xRegisterSSE(t0reg), 31);

					xPCMP.EQD(xRegisterSSE(t1reg), xRegisterSSE(t1reg));
					xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t1reg)); // could've been avoided if Intel wasn't too prudish for a PORN instruction
					xPSLL.D(xRegisterSSE(t1reg), 31); // 0x80000000

					xPSRA.D(xRegisterSSE(t2reg), xRegisterSSE(EEREC_D), 31);
					xPXOR(xRegisterSSE(t1reg), xRegisterSSE(t2reg)); // t2reg = (Rd < 0) ? 0x7fffffff : 0x80000000

					xPAND(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
					xPANDN(xRegisterSSE(t0reg), xRegisterSSE(t1reg));
					xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);
					_freeXMMreg(t2reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBSB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBSB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPSUB.SB, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBSH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBSH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPSUB.SW, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				//NOTE: check kh2 movies if changing this
				void recPSUBSW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBSW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);
					int const t2reg = _allocTempXMMreg(XMMT_INT);

					// The idea is:
					//  s = x - y; (wrap-arounded)
					//  if Sign(x) != Sign(y) && Sign(s) != Sign(x) && Sign(x) == 0 then positive overflow (clamp with 0x7fffffff)
					//  if Sign(x) != Sign(y) && Sign(s) != Sign(x) && Sign(x) == 1 then negative overflow (clamp with 0x80000000)

					// get sign bit
					xPSRL.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), 31);
					xPSRL.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_T), 31);

					// normal subtraction
					if (EEREC_D != EEREC_T || x86Emitter::use_avx)
					{
						xPSUB.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					else
					{
						xMOVDQA(xRegisterSSE(t2reg), xRegisterSSE(EEREC_T));
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						xPSUB.D(xRegisterSSE(EEREC_D), xRegisterSSE(t2reg));
					}

					// overflow check
					// t2reg = 0xffffffff if NOT overflow, else 0
					xPSRL.D(xRegisterSSE(t2reg), xRegisterSSE(EEREC_D), 31);
					xPCMP.EQD(xRegisterSSE(t1reg), xRegisterSSE(t0reg)); // Sign(Rs) == Sign(Rt)
					xPCMP.EQD(xRegisterSSE(t2reg), xRegisterSSE(t0reg)); // Sign(Rs) == Sign(Rd)
					xPOR(xRegisterSSE(t2reg), xRegisterSSE(t1reg)); // (Sign(Rs) == Sign(Rt)) | (Sign(Rs) == Sign(Rd))
					xPCMP.EQD(xRegisterSSE(t1reg), xRegisterSSE(t1reg));
					xPSRL.D(xRegisterSSE(t1reg), 1); // 0x7fffffff
					xPADD.D(xRegisterSSE(t1reg), xRegisterSSE(t0reg)); // t1reg = (Rs < 0) ? 0x80000000 : 0x7fffffff

					// saturation
					xPAND(xRegisterSSE(EEREC_D), xRegisterSSE(t2reg));
					xPANDN(xRegisterSSE(t2reg), xRegisterSSE(t1reg));
					xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t2reg));

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);
					_freeXMMreg(t2reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPADD.B(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDH);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | (MIPS_Rt != 0 ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						if (MIPS_Rt == 0)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						}
					}
					else if (MIPS_Rt == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
					}
					else
					{
						xPADD.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDW);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | (MIPS_Rt != 0 ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						if (MIPS_Rt == 0)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						}
					}
					else if (MIPS_Rt == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
					}
					else
					{
						xPADD.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPSUB.B, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					if (EEREC_D != EEREC_T || x86Emitter::use_avx)
					{
						xPSUB.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					else
					{
						int const t0reg = _allocTempXMMreg(XMMT_INT);
						xMOVDQA(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T));
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						xPSUB.W(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
						_freeXMMreg(t0reg);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPSUB.D, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPEXTLW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXTLW);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						xPUNPCK.LDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPSRL.Q(xRegisterSSE(EEREC_D), 32);
					}
					else
					{
						ThreeArg(xPUNPCK.LDQ, EEREC_D, EEREC_T, EEREC_S);
					}
					_clearNeededXMMregs();
				}

				void recPEXTLB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXTLB);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						xPUNPCK.LBW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPSRL.W(xRegisterSSE(EEREC_D), 8);
					}
					else
					{
						ThreeArg(xPUNPCK.LBW, EEREC_D, EEREC_T, EEREC_S);
					}
					_clearNeededXMMregs();
				}

				void recPEXTLH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXTLH);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						xPUNPCK.LWD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPSRL.D(xRegisterSSE(EEREC_D), 16);
					}
					else
					{
						ThreeArg(xPUNPCK.LWD, EEREC_D, EEREC_T, EEREC_S);
					}
					_clearNeededXMMregs();
				}

#endif

/*********************************************************
*   MMI1 opcodes                                         *
*                                                        *
*********************************************************/
#ifndef MMI1_RECOMPILE

				REC_FUNC_DEL(PABSW, MIPS_Rd);
				REC_FUNC_DEL(PABSH, MIPS_Rd);

				REC_FUNC_DEL(PMINW, MIPS_Rd);
				REC_FUNC_DEL(PADSBH, MIPS_Rd);
				REC_FUNC_DEL(PMINH, MIPS_Rd);
				REC_FUNC_DEL(PCEQB, MIPS_Rd);
				REC_FUNC_DEL(PCEQH, MIPS_Rd);
				REC_FUNC_DEL(PCEQW, MIPS_Rd);

				REC_FUNC_DEL(PADDUB, MIPS_Rd);
				REC_FUNC_DEL(PADDUH, MIPS_Rd);
				REC_FUNC_DEL(PADDUW, MIPS_Rd);

				REC_FUNC_DEL(PSUBUB, MIPS_Rd);
				REC_FUNC_DEL(PSUBUH, MIPS_Rd);
				REC_FUNC_DEL(PSUBUW, MIPS_Rd);

				REC_FUNC_DEL(PEXTUW, MIPS_Rd);
				REC_FUNC_DEL(PEXTUH, MIPS_Rd);
				REC_FUNC_DEL(PEXTUB, MIPS_Rd);
				REC_FUNC_DEL(QFSRV, MIPS_Rd);

#else

				////////////////////////////////////////////////////

				void recPABSW() //needs clamping
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PABSW);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					xPCMP.EQD(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
					xPSLL.D(xRegisterSSE(t0reg), 31);
					xPCMP.EQD(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T)); //0xffffffff if equal to 0x80000000
					xPABS.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T)); //0x80000000 -> 0x80000000
					xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg)); //0x80000000 -> 0x7fffffff
					_freeXMMreg(t0reg);
					_clearNeededXMMregs();
				}


				////////////////////////////////////////////////////
				void recPABSH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PABSH);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					xPCMP.EQW(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
					xPSLL.W(xRegisterSSE(t0reg), 15);
					xPCMP.EQW(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T)); //0xffff if equal to 0x8000
					xPABS.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T)); //0x8000 -> 0x8000
					xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg)); //0x8000 -> 0x7fff
					_freeXMMreg(t0reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMINW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMINW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPMIN.SD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADSBH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADSBH);

					const int info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);

					if (EEREC_S == EEREC_T)
					{
						xPADD.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						// reset lower bits to 0s
						xPSRL.DQ(xRegisterSSE(EEREC_D), 8);
						xPSLL.DQ(xRegisterSSE(EEREC_D), 8);
					}
					else
					{
						const int t0reg = _allocTempXMMreg(XMMT_INT);

						xPSUB.W(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						xPADD.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						// t0reg - subs, EEREC_D - adds
						xPBLEND.W(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg), 0x0f);
						_freeXMMreg(t0reg);
					}

					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDUW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDUW);

					int const info = eeRecompileCodeXMM((MIPS_Rs ? XMMINFO_READS : XMMINFO_NONE) | (MIPS_Rt ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);

					if (MIPS_Rt == 0)
					{
						if (MIPS_Rs == 0)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						}
					}
					else if (MIPS_Rs == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						int const t0reg = _allocTempXMMreg(XMMT_INT);
						int const t1reg = _allocTempXMMreg(XMMT_INT);

						xPCMP.EQB(xRegisterSSE(t1reg), xRegisterSSE(t1reg));
						xPSLL.D(xRegisterSSE(t1reg), 31); // 0x80000000
						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t1reg), xRegisterSSE(EEREC_S)); // invert MSB of Rs (for unsigned comparison)

						// normal 32-bit addition
						xPADD.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						// unsigned 32-bit comparison
						xPXOR(xRegisterSSE(t1reg), xRegisterSSE(EEREC_D)); // invert MSB of Rd (for unsigned comparison)
						xPCMP.GTD(xRegisterSSE(t0reg), xRegisterSSE(t1reg));

						// saturate
						xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg)); // clear word with 0xFFFFFFFF if (Rd < Rs)

						_freeXMMreg(t0reg);
						_freeXMMreg(t1reg);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBUB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBUB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPSUB.USB, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBUH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBUH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					ThreeArg(xPSUB.USW, EEREC_D, EEREC_S, EEREC_T);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSUBUW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PSUBUW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);

					xPCMP.EQB(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
					xPSLL.D(xRegisterSSE(t0reg), 31); // 0x80000000

					// normal 32-bit subtraction
					// and invert MSB of Rs and Rt (for unsigned comparison)
					if (CanUse3Arg({static_cast<u32>(EEREC_D), static_cast<u32>(EEREC_S), static_cast<u32>(EEREC_T)}))
					{
						xPXOR(xRegisterSSE(t1reg), xRegisterSSE(t0reg), xRegisterSSE(EEREC_T));
						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t0reg), xRegisterSSE(EEREC_S));
						xPSUB.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					else
					{
						xMOVDQA(xRegisterSSE(t1reg), xRegisterSSE(EEREC_T));
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						xPSUB.D(xRegisterSSE(EEREC_D), xRegisterSSE(t1reg));
						xPXOR(xRegisterSSE(t1reg), xRegisterSSE(t0reg));
						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S));
					}

					// unsigned 32-bit comparison
					xPCMP.GTD(xRegisterSSE(t0reg), xRegisterSSE(t1reg));

					// saturate
					xPAND(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg)); // clear word with zero if (Rs <= Rt)

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPEXTUH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXTUH);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						xPUNPCK.HWD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPSRL.D(xRegisterSSE(EEREC_D), 16);
					}
					else
					{
						ThreeArg(xPUNPCK.HWD, EEREC_D, EEREC_T, EEREC_S);
					}
					_clearNeededXMMregs();
				}

				// QFSRV selects a 16-byte window in Rt || Rs. PSHUFB zeros a
				// lane when its selector has bit 7 set.
				alignas(32) static constexpr std::array<u8, 16 * 32> s_qfsrv_masks = [] {
					std::array<u8, 16 * 32> masks{};
					for (u32 shift = 0; shift < 16; ++shift)
					{
						for (u32 lane = 0; lane < 16; ++lane)
						{
							const u32 index = shift + lane;
							masks[shift * 32 + lane] = static_cast<u8>(index < 16 ? index : 0x80);
							masks[shift * 32 + 16 + lane] = static_cast<u8>(index < 16 ? 0x80 : index - 16);
						}
					}
					return masks;
				}();

				void recQFSRV()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::QFSRV);
					const int info = eeRecompileCodeXMM((MIPS_Rs ? XMMINFO_READS : XMMINFO_NONE) |
														(MIPS_Rt ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);
					const xRegisterSSE dst(EEREC_D);
					if ((MIPS_Rs | MIPS_Rt) == 0)
					{
						xPXOR(dst, dst);
						_clearNeededXMMregs();
						return;
					}

					const int temp = (MIPS_Rs && MIPS_Rt) ? _allocTempXMMreg(XMMT_INT) : -1;
					// A restored SA may contain high bits. Only the byte offset
					// participates, even when the two inputs are adjacent GPRs.
					xMOV(eax, ptr32[&cpuRegs.sa]);
					xAND(eax, 15);
					xSHL(eax, 5);
					xMOV64(rcx, reinterpret_cast<sptr>(s_qfsrv_masks.data()));
					if (!MIPS_Rs)
					{
						xPSHUF.B(dst, xRegisterSSE(EEREC_T), ptr[rcx + rax]);
					}
					else if (!MIPS_Rt)
					{
						xPSHUF.B(dst, xRegisterSSE(EEREC_S), ptr[rcx + rax + 16]);
					}
					else
					{
						// Read Rs first so Rd can alias either input.
						xPSHUF.B(xRegisterSSE(temp), xRegisterSSE(EEREC_S), ptr[rcx + rax + 16]);
						xPSHUF.B(dst, xRegisterSSE(EEREC_T), ptr[rcx + rax]);
						xPOR(dst, xRegisterSSE(temp));
						_freeXMMreg(temp);
					}
					_clearNeededXMMregs();
				}

				void recPEXTUB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXTUB);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | XMMINFO_READT | XMMINFO_WRITED);

					if (MIPS_Rs == 0)
					{
						xPUNPCK.HBW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPSRL.W(xRegisterSSE(EEREC_D), 8);
					}
					else
					{
						ThreeArg(xPUNPCK.HBW, EEREC_D, EEREC_T, EEREC_S);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPEXTUW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXTUW);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | XMMINFO_READT | XMMINFO_WRITED);
					if (MIPS_Rs == 0)
					{
						xPUNPCK.HDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPSRL.Q(xRegisterSSE(EEREC_D), 32);
					}
					else
					{
						ThreeArg(xPUNPCK.HDQ, EEREC_D, EEREC_T, EEREC_S);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMINH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMINH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPMIN.SW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCEQB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCEQB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPCMP.EQB(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCEQH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCEQH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPCMP.EQW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCEQW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCEQW);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPCMP.EQD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDUB()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDUB);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | (MIPS_Rt ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);
					if (MIPS_Rt)
					{
						xPADD.USB(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					else
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPADDUH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PADDUH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					xPADD.USW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

#endif
				/*********************************************************
*   MMI2 opcodes                                         *
*                                                        *
*********************************************************/
				// Apply the same four-halfword permutation to both 64-bit halves.
				template <u32 Selector>
				static void ShuffleHalfwords()
				{
					alignas(16) static constexpr std::array<u8, 16> mask = [] {
						std::array<u8, 16> bytes{};
						for (u32 i = 0; i < 16; ++i)
						{
							const u32 lane = (Selector >> (i & 6u)) & 3u;
							bytes[i] = static_cast<u8>((i & 9u) | (lane << 1));
						}
						return bytes;
					}();
					const int info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					xPSHUF.B(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), ptr[mask.data()]);
					_clearNeededXMMregs();
				}

				// VEX.128.66.0F38.W0 per-lane dword shifts.
				enum class WordShift : u8
				{
					PSRLVW = 0x45,
					PSRAVW = 0x46,
					PSLLVW = 0x47
				};

				template <typename Shift>
				static void ShiftEvenWords(WordShift op, const Shift& scalar)
				{
					const int info = eeRecompileCodeXMM((MIPS_Rt && MIPS_Rs ? XMMINFO_READS : XMMINFO_NONE) |
														(MIPS_Rt ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);
					const xRegisterSSE dst(EEREC_D);
					const xRegisterSSE value(EEREC_T);
					if (!MIPS_Rt)
					{
						xPXOR(dst, dst);
						_clearNeededXMMregs();
						return;
					}
					if (!MIPS_Rs)
					{
						xPSHUF.D(dst, value, 0x88);
					}
					else
					{
						// The EE uses the low five bits of words 0 and 2. Clearing
						// their neighbors also supplies the two SSE scalar counts.
						alignas(16) static constexpr u32 mask[4] = {31, 0, 31, 0};
						const int temp = _allocTempXMMreg(XMMT_INT);
						const xRegisterSSE counts(temp);
						xPAND(counts, xRegisterSSE(EEREC_S), ptr[mask]);
						if (x86Emitter::use_avx && g_cpu.vectorISA >= ProcessorFeatures::VectorISA::AVX2)
						{
							const xImplSimd_3Arg shift{SIMDInstructionInfo(static_cast<u8>(op)).i().p66().m0f38()};
							shift(dst, value, counts);
							xPSHUF.D(dst, dst, 0x88);
						}
						else
						{
							const int high = _allocTempXMMreg(XMMT_INT);
							const xRegisterSSE upper(high);
							xMOVHL.PS(upper, value);
							scalar(dst, value, counts);
							xMOVHL.PS(counts, counts);
							scalar(upper, counts);
							xPUNPCK.LDQ(dst, upper);
							_freeXMMreg(high);
						}
						_freeXMMreg(temp);
					}
					xPMOVSX.DQ(dst, dst);
					_clearNeededXMMregs();
				}

				// EAX holds the dividend and ECX the divisor. Leave ECX intact
				// for all four lanes of PDIVBW.
				static void DivideWordLane(bool is_signed)
				{
					xTEST(ecx, ecx);
					xForwardJNZ8 nonzero;
					xMOV(edx, eax);
					if (is_signed)
					{
						xSAR(eax, 31);
						xSHL(eax, 1);
						xNOT(eax);
					}
					else
					{
						xMOV(eax, -1);
					}
					xForwardJump8 done;
					nonzero.SetTarget();
					if (is_signed)
					{
						// NEG wraps INT_MIN exactly as the EE does. IDIV would fault.
						xCMP(ecx, -1);
						xForwardJNZ8 regular;
						xNEG(eax);
						xXOR(edx, edx);
						xForwardJump8 negated;
						regular.SetTarget();
						xCDQ();
						xDIV(ecx);
						negated.SetTarget();
					}
					else
					{
						xXOR(edx, edx);
						xUDIV(ecx);
					}
					done.SetTarget();
				}

				static void DividePackedWords(bool is_signed, bool broadcast)
				{
					const int info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					const xRegisterSSE dividend(EEREC_S);
					const xRegisterSSE divisor(EEREC_T);
					const xRegisterSSE lo(EEREC_LO);
					const xRegisterSSE hi(EEREC_HI);
					xMOVD(ecx, divisor);
					if (broadcast)
					{
						xMOVSX(ecx, xRegister16(ecx));
					}
					xMOVD(eax, dividend);
					DivideWordLane(is_signed);
					xMOVDZX(lo, eax);
					xMOVDZX(hi, edx);
					const u8 lanes = broadcast ? 4 : 2;
					for (u8 i = 1; i < lanes; ++i)
					{
						xPEXTR.D(eax, dividend, broadcast ? i : 2);
						if (!broadcast)
						{
							xPEXTR.D(ecx, divisor, 2);
						}
						DivideWordLane(is_signed);
						xPINSR.D(lo, eax, i);
						xPINSR.D(hi, edx, i);
					}
					if (!broadcast)
					{
						// PDIVUW also sign extends its two 32-bit results.
						xPMOVSX.DQ(lo, lo);
						xPMOVSX.DQ(hi, hi);
					}
					_clearNeededXMMregs();
				}

#ifndef MMI2_RECOMPILE

				REC_FUNC_DEL(PMFHI, MIPS_Rd);
				REC_FUNC_DEL(PMFLO, MIPS_Rd);
				REC_FUNC_DEL(PCPYLD, MIPS_Rd);
				REC_FUNC_DEL(PAND, MIPS_Rd);
				REC_FUNC_DEL(PXOR, MIPS_Rd);

				REC_FUNC_DEL(PMADDW, MIPS_Rd);
				REC_FUNC_DEL(PSLLVW, MIPS_Rd);
				REC_FUNC_DEL(PSRLVW, MIPS_Rd);
				REC_FUNC_DEL(PMSUBW, MIPS_Rd);
				REC_FUNC_DEL(PINTH, MIPS_Rd);
				REC_FUNC_DEL(PMULTW, MIPS_Rd);
				REC_FUNC_DEL(PDIVW, MIPS_Rd);
				REC_FUNC_DEL(PMADDH, MIPS_Rd);
				REC_FUNC_DEL(PHMADH, MIPS_Rd);
				REC_FUNC_DEL(PMSUBH, MIPS_Rd);
				REC_FUNC_DEL(PHMSBH, MIPS_Rd);
				REC_FUNC_DEL(PEXEH, MIPS_Rd);
				REC_FUNC_DEL(PREVH, MIPS_Rd);
				REC_FUNC_DEL(PMULTH, MIPS_Rd);
				REC_FUNC_DEL(PDIVBW, MIPS_Rd);
				REC_FUNC_DEL(PEXEW, MIPS_Rd);
				REC_FUNC_DEL(PROT3W, MIPS_Rd);

#else

				////////////////////////////////////////////////////
				void recPMADDW()
				{
					EE::Profiler.EmitOp(eeOpcode::PMADDW);

					int const info = eeRecompileCodeXMM((((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READS : XMMINFO_NONE) | (((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READT : XMMINFO_NONE) | (MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_WRITELO | XMMINFO_WRITEHI | XMMINFO_READLO | XMMINFO_READHI);
					xSHUF.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_HI), 0x88);
					xPSHUF.D(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO), 0xd8); // LO = {LO[0], HI[0], LO[2], HI[2]}
					int const dst = MIPS_Rd ? EEREC_D : EEREC_HI;

					if (!MIPS_Rs || !MIPS_Rt)
					{
						xPXOR(xRegisterSSE(dst), xRegisterSSE(dst));
					}
					else
					{
						xPMUL.DQ(xRegisterSSE(dst), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}

					// add from LO/HI
					xPADD.Q(xRegisterSSE(dst), xRegisterSSE(EEREC_LO));

					// interleave & sign extend
					xPSHUF.D(xRegisterSSE(EEREC_LO), xRegisterSSE(dst), 0x88);
					xPSHUF.D(xRegisterSSE(EEREC_HI), xRegisterSSE(dst), 0xdd);
					xPMOVSX.DQ(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
					xPMOVSX.DQ(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPSLLVW()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::PSLLVW);
					ShiftEvenWords(WordShift::PSLLVW, xPSLL.D);
				}

				void recPSRLVW()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::PSRLVW);
					ShiftEvenWords(WordShift::PSRLVW, xPSRL.D);
				}

				void recPMSUBW()
				{
					EE::Profiler.EmitOp(eeOpcode::PMSUBW);

					int const info = eeRecompileCodeXMM((((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READS : XMMINFO_NONE) | (((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READT : XMMINFO_NONE) | (MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_WRITELO | XMMINFO_WRITEHI | XMMINFO_READLO | XMMINFO_READHI);
					xSHUF.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_HI), 0x88);
					xPSHUF.D(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO), 0xd8); // LO = {LO[0], HI[0], LO[2], HI[2]}
					int const dst = MIPS_Rd ? EEREC_D : EEREC_HI;

					if (!MIPS_Rs || !MIPS_Rt)
					{
						xPXOR(xRegisterSSE(dst), xRegisterSSE(dst));
					}
					else
					{
						xPMUL.DQ(xRegisterSSE(dst), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}

					// sub from LO/HI
					if (x86Emitter::use_avx)
					{
						xPSUB.Q(xRegisterSSE(dst), xRegisterSSE(EEREC_LO), xRegisterSSE(dst));
					}
					else
					{
						xPSUB.Q(xRegisterSSE(EEREC_LO), xRegisterSSE(dst));
						xMOVDQA(xRegisterSSE(dst), xRegisterSSE(EEREC_LO));
					}

					xPSHUF.D(xRegisterSSE(EEREC_LO), xRegisterSSE(dst), 0x88);
					xPSHUF.D(xRegisterSSE(EEREC_HI), xRegisterSSE(dst), 0xdd);
					xPMOVSX.DQ(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
					xPMOVSX.DQ(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMULTW()
				{
					EE::Profiler.EmitOp(eeOpcode::PMULTW);

					int const info = eeRecompileCodeXMM((((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READS : XMMINFO_NONE) | (((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READT : XMMINFO_NONE) | (MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					if (!MIPS_Rs || !MIPS_Rt)
					{
						if (MIPS_Rd)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						xPXOR(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
						xPXOR(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					}
					else
					{
						int const dst = MIPS_Rd ? EEREC_D : EEREC_HI;
						xPMUL.DQ(xRegisterSSE(dst), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						// interleave & sign extend
						xPSHUF.D(xRegisterSSE(EEREC_LO), xRegisterSSE(dst), 0x88);
						xPSHUF.D(xRegisterSSE(EEREC_HI), xRegisterSSE(dst), 0xdd);
						xPMOVSX.DQ(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
						xPMOVSX.DQ(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					}
					_clearNeededXMMregs();
				}
				////////////////////////////////////////////////////
				void recPDIVW()
				{
					EE::Profiler.EmitOp(eeOpcode::PDIVW);
					DividePackedWords(true, false);
				}

				////////////////////////////////////////////////////
				static bool TryBroadcastShift()
				{
					const bool known = !MIPS_Rt || GPR_IS_CONST1(MIPS_Rt);
					if (!known)
					{
						return false;
					}
					const s32 divisor = MIPS_Rt ? g_cpuConstRegs[MIPS_Rt].SS[0] : 0;
					const u32 magnitude = static_cast<u32>(divisor < 0 ? -divisor : divisor);
					if (std::popcount(magnitude) > 1)
					{
						return false;
					}
					const int info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					const xRegisterSSE src(EEREC_S);
					const xRegisterSSE lo(EEREC_LO);
					const xRegisterSSE hi(EEREC_HI);
					if (!magnitude)
					{
						xPCMP.EQD(lo, lo);
						xPSRA.D(hi, src, 31);
						xPADD.D(hi, hi);
						xPSUB.D(lo, hi);
						xMOVDQA(hi, src);
					}
					else if (magnitude == 1)
					{
						xMOVDQA(lo, src);
						xPXOR(hi, hi);
					}
					else
					{
						// Bias negative dividends so the quotient truncates toward
						// zero. Form the remainder before negating the quotient.
						const u8 shift = static_cast<u8>(std::countr_zero(magnitude));
						xPSRA.D(lo, src, 31);
						xPSRL.D(lo, 32 - shift);
						xPADD.D(lo, src);
						xPSRA.D(lo, shift);
						xPSLL.D(hi, lo, shift);
						ThreeArg(xPSUB.D, EEREC_HI, EEREC_S, EEREC_HI);
					}
					if (divisor < 0)
					{
						const int tmp = _allocTempXMMreg(XMMT_INT);
						xPXOR(xRegisterSSE(tmp), xRegisterSSE(tmp));
						xPSUB.D(xRegisterSSE(tmp), lo);
						xMOVDQA(lo, xRegisterSSE(tmp));
						_freeXMMreg(tmp);
					}
					_clearNeededXMMregs();
					return true;
				}

				void recPDIVBW()
				{
					EE::Profiler.EmitOp(eeOpcode::PDIVBW);
					if (!TryBroadcastShift())
					{
						DividePackedWords(true, true);
					}
				}

				////////////////////////////////////////////////////

				//upper word of each doubleword in LO and HI is undocumented/undefined
				//contains the upper multiplication result (before the addition with the lower multiplication result)
				void recPHMADH()
				{
					EE::Profiler.EmitOp(eeOpcode::PHMADH);

					int const info = eeRecompileCodeXMM((MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					int const t0reg = _allocTempXMMreg(XMMT_INT);

					xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
					xPBLEND.W(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), 0xaa);
					xPMADD.WD(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T));

					int const dst = MIPS_Rd ? EEREC_D : EEREC_LO;
					xPMADD.WD(xRegisterSSE(dst), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

					xMOVSHDUP(xRegisterSSE(EEREC_HI), xRegisterSSE(dst));
					xBLEND.PS(xRegisterSSE(EEREC_HI), xRegisterSSE(t0reg), 0xa);
					if (MIPS_Rd)
					{
						xMOVSLDUP(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));
						xBLEND.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(dst), 0x5);
					}
					else
					{
						xMOVSLDUP(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
						xBLEND.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg), 0xa);
					}

					_freeXMMreg(t0reg);
					_clearNeededXMMregs();
				}

				void recPMSUBH()
				{
					EE::Profiler.EmitOp(eeOpcode::PMSUBH);

					int const info = eeRecompileCodeXMM((MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_READS | XMMINFO_READT | XMMINFO_READLO | XMMINFO_READHI | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);

					if (!MIPS_Rd)
					{
						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
						xPSHUF.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_S), 0xd8); //S0, S1, S4, S5, S2, S3, S6, S7
						xPUNPCK.LWD(xRegisterSSE(t1reg), xRegisterSSE(t0reg)); //S0, 0, S1, 0, S4, 0, S5, 0
						xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T), 0xd8); //T0, T1, T4, T5, T2, T3, T6, T7
						xPUNPCK.LWD(xRegisterSSE(t0reg), xRegisterSSE(t0reg)); //T0, T0, T1, T1, T4, T4, T5, T5
						xPMADD.WD(xRegisterSSE(t0reg), xRegisterSSE(t1reg)); //S0*T0+0*T0, S1*T1+0*T1, S4*T4+0*T4, S5*T5+0*T5

						xPSUB.D(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));

						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
						xPSHUF.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_S), 0xd8); //S0, S1, S4, S5, S2, S3, S6, S7
						xPUNPCK.HWD(xRegisterSSE(t1reg), xRegisterSSE(t0reg)); //S2, 0, S3, 0, S6, 0, S7, 0
						xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T), 0xd8); //T0, T1, T4, T5, T2, T3, T6, T7
						xPUNPCK.HWD(xRegisterSSE(t0reg), xRegisterSSE(t0reg)); //T2, T2, T3, T3, T6, T6, T7, T7
						xPMADD.WD(xRegisterSSE(t0reg), xRegisterSSE(t1reg)); //S2*T2+0*T2, S3*T3+0*T3, S6*T6+0*T6, S7*T7+0*T7

						xPSUB.D(xRegisterSSE(EEREC_HI), xRegisterSSE(t0reg));
					}
					else
					{
						xPMUL.LW(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						xPMUL.HW(xRegisterSSE(t1reg), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						// 4-7
						xPUNPCK.HWD(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg), xRegisterSSE(t1reg));
						// 0-3
						xPUNPCK.LWD(xRegisterSSE(t0reg), xRegisterSSE(t0reg), xRegisterSSE(t1reg));

						// 2,3,6,7, L->H
						xPUNPCK.HQDQ(xRegisterSSE(t1reg), xRegisterSSE(t0reg), xRegisterSSE(EEREC_D));
						// 0,1,4,5, L->H
						xPUNPCK.LQDQ(xRegisterSSE(t0reg), xRegisterSSE(t0reg), xRegisterSSE(EEREC_D));

						xPSUB.D(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));
						xPSUB.D(xRegisterSSE(EEREC_HI), xRegisterSSE(t1reg));

						// 0,2,4,6, L->H
						xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), 0x88);
						xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_HI), 0x88);
						xPUNPCK.LDQ(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
					}

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);

					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				//upper word of each doubleword in LO and HI is undocumented/undefined
				//it contains the NOT of the upper multiplication result (before the substraction of the lower multiplication result)
				void recPHMSBH()
				{
					EE::Profiler.EmitOp(eeOpcode::PHMSBH);

					int const info = eeRecompileCodeXMM((MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					int const t0reg = _allocTempXMMreg(XMMT_INT);

					xPCMP.EQD(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
					xPSRL.D(xRegisterSSE(EEREC_LO), 16);
					xPAND(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_LO));
					xPMADD.WD(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_T));
					xPSLL.D(xRegisterSSE(EEREC_LO), 16);
					xPAND(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_S));
					xPMADD.WD(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_T));
					xMOVDQA(xRegisterSSE(t0reg), xRegisterSSE(EEREC_LO));
					xPSUB.D(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_HI));
					if (MIPS_Rd)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO));
					}

					xPCMP.EQD(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					xPXOR(xRegisterSSE(t0reg), xRegisterSSE(EEREC_HI));

					xMOVDQA(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_LO));

					xSHUF.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg), 0x88);
					xSHUF.PS(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO), 0xd8);

					xSHUF.PS(xRegisterSSE(EEREC_HI), xRegisterSSE(t0reg), 0xdd);
					xSHUF.PS(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI), 0xd8);

					_freeXMMreg(t0reg);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPEXEH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXEH);

					ShuffleHalfwords<0xc6>();
				}

				////////////////////////////////////////////////////
				void recPREVH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PREVH);

					ShuffleHalfwords<0x1B>();
				}

				////////////////////////////////////////////////////
				void recPINTH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PINTH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | XMMINFO_WRITED);
					if (EEREC_D == EEREC_S)
					{
						int const t0reg = _allocTempXMMreg(XMMT_INT);
						xMOVHL.PS(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S));
						if (EEREC_D != EEREC_T)
						{
							xMOVQZX(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						}
						xPUNPCK.LWD(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
						_freeXMMreg(t0reg);
					}
					else
					{
						xMOVLH.PS(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						xPUNPCK.HWD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
					}
					_clearNeededXMMregs();
				}

				void recPEXEW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PEXEW);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), 0xc6);
					_clearNeededXMMregs();
				}

				void recPROT3W()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PROT3W);

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), 0xc9);
					_clearNeededXMMregs();
				}

				void recPMULTH()
				{
					EE::Profiler.EmitOp(eeOpcode::PMULTH);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_READT | (MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					int const t0reg = _allocTempXMMreg(XMMT_INT);

					xPMUL.LW(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					xPMUL.HW(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

					// 4-7
					xPUNPCK.HWD(xRegisterSSE(t0reg), xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_HI));
					// 0-3
					xPUNPCK.LWD(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_HI));

					if (MIPS_Rd)
					{
						// 0,2,4,6, L->H
						xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), 0x88);
						xPSHUF.D(xRegisterSSE(EEREC_HI), xRegisterSSE(t0reg), 0x88);
						xPUNPCK.LQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_HI));
					}

					// 2,3,6,7, L->H
					xPUNPCK.HQDQ(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));
					// 0,1,4,5, L->H
					xPUNPCK.LQDQ(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));

					_freeXMMreg(t0reg);
					_clearNeededXMMregs();
				}

				void recPMFHI()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMFHI);

					int const info = eeRecompileCodeXMM(XMMINFO_WRITED | XMMINFO_READHI);
					xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_HI));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMFLO()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PMFLO);

					int const info = eeRecompileCodeXMM(XMMINFO_WRITED | XMMINFO_READLO);
					xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPAND()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PAND);

					int const info = eeRecompileCodeXMM(XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);
					xPAND(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPXOR()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PXOR);

					int const info = eeRecompileCodeXMM(XMMINFO_WRITED | XMMINFO_READS | XMMINFO_READT);
					xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCPYLD()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCPYLD);

					int const info = eeRecompileCodeXMM(XMMINFO_WRITED | ((MIPS_Rs == 0) ? XMMINFO_NONE : XMMINFO_READS) | XMMINFO_READT);
					if (MIPS_Rs == 0)
					{
						xMOVQZX(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
					}
					else
					{
						if (EEREC_D == EEREC_T || x86Emitter::use_avx)
						{
							xPUNPCK.LQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), xRegisterSSE(EEREC_S));
						}
						else if (EEREC_S == EEREC_T)
						{
							xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), 0x44);
						}
						else if (EEREC_D == EEREC_S)
						{
							xPUNPCK.LQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
							xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D), 0x4e);
						}
						else
						{
							xMOVQZX(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
							xPUNPCK.LQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						}
					}
					_clearNeededXMMregs();
				}

				void recPMADDH()
				{
					EE::Profiler.EmitOp(eeOpcode::PMADDH);

					int const info = eeRecompileCodeXMM((MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_READS | XMMINFO_READT | XMMINFO_READLO | XMMINFO_READHI | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					int const t0reg = _allocTempXMMreg(XMMT_INT);
					int const t1reg = _allocTempXMMreg(XMMT_INT);

					if (!MIPS_Rd)
					{
						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
						xPSHUF.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_S), 0xd8); //S0, S1, S4, S5, S2, S3, S6, S7
						xPUNPCK.LWD(xRegisterSSE(t1reg), xRegisterSSE(t0reg)); //S0, 0, S1, 0, S4, 0, S5, 0
						xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T), 0xd8); //T0, T1, T4, T5, T2, T3, T6, T7
						xPUNPCK.LWD(xRegisterSSE(t0reg), xRegisterSSE(t0reg)); //T0, T0, T1, T1, T4, T4, T5, T5
						xPMADD.WD(xRegisterSSE(t0reg), xRegisterSSE(t1reg)); //S0*T0+0*T0, S1*T1+0*T1, S4*T4+0*T4, S5*T5+0*T5

						xPADD.D(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));

						xPXOR(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
						xPSHUF.D(xRegisterSSE(t1reg), xRegisterSSE(EEREC_S), 0xd8); //S0, S1, S4, S5, S2, S3, S6, S7
						xPUNPCK.HWD(xRegisterSSE(t1reg), xRegisterSSE(t0reg)); //S2, 0, S3, 0, S6, 0, S7, 0
						xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_T), 0xd8); //T0, T1, T4, T5, T2, T3, T6, T7
						xPUNPCK.HWD(xRegisterSSE(t0reg), xRegisterSSE(t0reg)); //T2, T2, T3, T3, T6, T6, T7, T7
						xPMADD.WD(xRegisterSSE(t0reg), xRegisterSSE(t1reg)); //S2*T2+0*T2, S3*T3+0*T3, S6*T6+0*T6, S7*T7+0*T7

						xPADD.D(xRegisterSSE(EEREC_HI), xRegisterSSE(t0reg));
					}
					else
					{
						xPMUL.LW(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						xPMUL.HW(xRegisterSSE(t1reg), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						// 4-7
						xPUNPCK.HWD(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg), xRegisterSSE(t1reg));
						// 0-3
						xPUNPCK.LWD(xRegisterSSE(t0reg), xRegisterSSE(t0reg), xRegisterSSE(t1reg));

						// 2,3,6,7, L->H
						xPUNPCK.HQDQ(xRegisterSSE(t1reg), xRegisterSSE(t0reg), xRegisterSSE(EEREC_D));
						// 0,1,4,5, L->H
						xPUNPCK.LQDQ(xRegisterSSE(t0reg), xRegisterSSE(t0reg), xRegisterSSE(EEREC_D));

						xPADD.D(xRegisterSSE(EEREC_LO), xRegisterSSE(t0reg));
						xPADD.D(xRegisterSSE(EEREC_HI), xRegisterSSE(t1reg));

						// 0,2,4,6, L->H
						xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_LO), 0x88);
						xPSHUF.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_HI), 0x88);
						xPUNPCK.LDQ(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
					}

					_freeXMMreg(t0reg);
					_freeXMMreg(t1reg);

					_clearNeededXMMregs();
				}

#endif
/*********************************************************
*   MMI3 opcodes                                         *
*                                                        *
*********************************************************/
#ifndef MMI3_RECOMPILE

				REC_FUNC_DEL(PMADDUW, MIPS_Rd);
				REC_FUNC_DEL(PSRAVW, MIPS_Rd);
				REC_FUNC_DEL(PMTHI, MIPS_Rd);
				REC_FUNC_DEL(PMTLO, MIPS_Rd);
				REC_FUNC_DEL(PINTEH, MIPS_Rd);
				REC_FUNC_DEL(PMULTUW, MIPS_Rd);
				REC_FUNC_DEL(PDIVUW, MIPS_Rd);
				REC_FUNC_DEL(PCPYUD, MIPS_Rd);
				REC_FUNC_DEL(POR, MIPS_Rd);
				REC_FUNC_DEL(PNOR, MIPS_Rd);
				REC_FUNC_DEL(PCPYH, MIPS_Rd);
				REC_FUNC_DEL(PEXCW, MIPS_Rd);
				REC_FUNC_DEL(PEXCH, MIPS_Rd);

#else

				////////////////////////////////////////////////////
				//REC_FUNC( PSRAVW, _Rd_ );

				void recPSRAVW()
				{
					if (!MIPS_Rd)
					{
						return;
					}
					EE::Profiler.EmitOp(eeOpcode::PSRAVW);
					ShiftEvenWords(WordShift::PSRAVW, xPSRA.D);
				}

				alignas(16) static const u32 s_tempPINTEH[4] = {0x0000ffff, 0x0000ffff, 0x0000ffff, 0x0000ffff};

				void recPINTEH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PINTEH);

					int const info = eeRecompileCodeXMM((MIPS_Rs ? XMMINFO_READS : XMMINFO_NONE) | (MIPS_Rt ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);

					int t0reg = -1;

					if (MIPS_Rs == 0)
					{
						if (MIPS_Rt == 0)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							xPAND(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), ptr[s_tempPINTEH]);
						}
					}
					else if (MIPS_Rt == 0)
					{
						xPSLL.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), 16);
					}
					else
					{
						if (EEREC_S == EEREC_T)
						{
							xPSHUF.LW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), 0xa0);
							xPSHUF.HW(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D), 0xa0);
						}
						else if (EEREC_D == EEREC_T)
						{
							pxAssert(EEREC_D != EEREC_S);
							t0reg = _allocTempXMMreg(XMMT_INT);
							xPSLL.D(xRegisterSSE(t0reg), xRegisterSSE(EEREC_S), 16);
							xPBLEND.W(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg), 0xaa);
						}
						else
						{
							xPSLL.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), 16);
							xPBLEND.W(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), 0x55);
						}
					}

					if (t0reg >= 0)
					{
						_freeXMMreg(t0reg);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMULTUW()
				{
					EE::Profiler.EmitOp(eeOpcode::PMULTUW);

					int const info = eeRecompileCodeXMM((((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READS : XMMINFO_NONE) | (((MIPS_Rs) && (MIPS_Rt)) ? XMMINFO_READT : XMMINFO_NONE) | (MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) | XMMINFO_WRITELO | XMMINFO_WRITEHI);
					if (!MIPS_Rs || !MIPS_Rt)
					{
						if (MIPS_Rd)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						xPXOR(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
						xPXOR(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					}
					else
					{
						int const dst = MIPS_Rd ? EEREC_D : EEREC_HI;
						xPMUL.UDQ(xRegisterSSE(dst), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));

						// interleave & sign extend
						xPSHUF.D(xRegisterSSE(EEREC_LO), xRegisterSSE(dst), 0x88);
						xPSHUF.D(xRegisterSSE(EEREC_HI), xRegisterSSE(dst), 0xdd);
						xPMOVSX.DQ(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_LO));
						xPMOVSX.DQ(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_HI));
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMADDUW()
				{
					EE::Profiler.EmitOp(eeOpcode::PMADDUW);

					const bool multiply = MIPS_Rs && MIPS_Rt;
					const int inputs = multiply ? XMMINFO_READS | XMMINFO_READT : XMMINFO_NONE;
					const int info = eeRecompileCodeXMM(inputs | (MIPS_Rd ? XMMINFO_WRITED : XMMINFO_NONE) |
														XMMINFO_WRITELO | XMMINFO_WRITEHI | XMMINFO_READLO | XMMINFO_READHI);
					const xRegisterSSE lo(EEREC_LO);
					const xRegisterSSE hi(EEREC_HI);
					const xRegisterSSE dst(MIPS_Rd ? EEREC_D : EEREC_HI);

					// Zero products do not allocate either input. Reading the
					// absent mappings here would multiply unrelated XMM data.
					xSHUF.PS(lo, hi, 0x88);
					if (multiply)
					{
						xPSHUF.D(lo, lo, 0xd8);
						xPMUL.UDQ(dst, xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						xPADD.Q(dst, lo);
						xPSHUF.D(lo, dst, 0x88);
						xPSHUF.D(hi, dst, 0xdd);
					}
					else
					{
						// LO already contains both low words followed by both high
						// words. Only Rd needs them interleaved as 64-bit sums.
						if (MIPS_Rd)
						{
							xPSHUF.D(dst, lo, 0xd8);
						}
						xPSHUF.D(hi, lo, 0xee);
					}
					xPMOVSX.DQ(lo, lo);
					xPMOVSX.DQ(hi, hi);
					_clearNeededXMMregs();
				}

				void recPDIVUW()
				{
					EE::Profiler.EmitOp(eeOpcode::PDIVUW);
					DividePackedWords(false, false);
				}

				////////////////////////////////////////////////////
				void recPEXCW()
				{
					EE::Profiler.EmitOp(eeOpcode::PEXCW);

					if (!MIPS_Rd)
					{
						return;
					}

					int const info = eeRecompileCodeXMM(XMMINFO_READT | XMMINFO_WRITED);
					xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T), 0xd8);
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPEXCH()
				{
					EE::Profiler.EmitOp(eeOpcode::PEXCH);

					if (!MIPS_Rd)
					{
						return;
					}

					ShuffleHalfwords<0xd8>();
				}

				////////////////////////////////////////////////////
				void recPNOR()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PNOR);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | (MIPS_Rt != 0 ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);

					if (MIPS_Rs == 0)
					{
						if (MIPS_Rt == 0)
						{
							xPCMP.EQD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							if (EEREC_D == EEREC_T)
							{
								int const t0reg = _allocTempXMMreg(XMMT_INT);
								xPCMP.EQD(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
								xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
								_freeXMMreg(t0reg);
							}
							else
							{
								xPCMP.EQD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
								if (MIPS_Rt != 0)
								{
									xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
								}
							}
						}
					}
					else if (MIPS_Rt == 0)
					{
						if (EEREC_D == EEREC_S)
						{
							int const t0reg = _allocTempXMMreg(XMMT_INT);
							xPCMP.EQD(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
							_freeXMMreg(t0reg);
						}
						else
						{
							xPCMP.EQD(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						}
					}
					else
					{
						int const t0reg = _allocTempXMMreg(XMMT_INT);
						xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						xPCMP.EQD(xRegisterSSE(t0reg), xRegisterSSE(t0reg));
						xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(t0reg));
						_freeXMMreg(t0reg);
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMTHI()
				{
					EE::Profiler.EmitOp(eeOpcode::PMTHI);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_WRITEHI);
					xMOVDQA(xRegisterSSE(EEREC_HI), xRegisterSSE(EEREC_S));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPMTLO()
				{
					EE::Profiler.EmitOp(eeOpcode::PMTLO);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | XMMINFO_WRITELO);
					xMOVDQA(xRegisterSSE(EEREC_LO), xRegisterSSE(EEREC_S));
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCPYUD()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCPYUD);

					int const info = eeRecompileCodeXMM(XMMINFO_READS | ((MIPS_Rt == 0) ? XMMINFO_NONE : XMMINFO_READT) | XMMINFO_WRITED);

					if (MIPS_Rt == 0)
					{
						if (EEREC_D == EEREC_S)
						{
							xPUNPCK.HQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
							xMOVQZX(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
							xMOVHL.PS(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
						}
					}
					else
					{
						if (EEREC_D == EEREC_S || x86Emitter::use_avx)
						{
							xPUNPCK.HQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
						}
						else if (EEREC_D == EEREC_T)
						{
							//TODO
							xPUNPCK.HQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
							xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D), 0x4e);
						}
						else
						{
							if (EEREC_S == EEREC_T)
							{
								xPSHUF.D(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), 0xee);
							}
							else
							{
								xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
								xPUNPCK.HQDQ(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
							}
						}
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPOR()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::POR);

					int const info = eeRecompileCodeXMM((MIPS_Rs != 0 ? XMMINFO_READS : XMMINFO_NONE) | (MIPS_Rt != 0 ? XMMINFO_READT : XMMINFO_NONE) | XMMINFO_WRITED);

					if (MIPS_Rs == 0)
					{
						if (MIPS_Rt == 0)
						{
							xPXOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_D));
						}
						else
						{
							xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_T));
						}
					}
					else if (MIPS_Rt == 0)
					{
						xMOVDQA(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S));
					}
					else
					{
						xPOR(xRegisterSSE(EEREC_D), xRegisterSSE(EEREC_S), xRegisterSSE(EEREC_T));
					}
					_clearNeededXMMregs();
				}

				////////////////////////////////////////////////////
				void recPCPYH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					EE::Profiler.EmitOp(eeOpcode::PCPYH);

					ShuffleHalfwords<0>();
				}

#endif // else MMI3_RECOMPILE

			} // namespace MMI
		} // namespace OpcodeImpl
	} // namespace Dynarec
} // namespace R5900
