// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include <bit>

#include "Common.h"
#include "common/BitUtils.h"

namespace R5900
{
	namespace Interpreter
	{
		namespace OpcodeImpl
		{

			/////////////////////////////////////////////////////////////////
			// Non-MMI Instructions!
			//
			// Several instructions in the MMI opcode class are actually just regular
			// instructions which have been added to "extend" the R5900's instruction
			// set.  They're here, because if not here they'd be homeless.
			//  - The Pcsx2 team, doing their part to fight homelessness

			void MADD()
			{
				s64 const temp = (s64)((u64)cpuRegs.LO.UL[0] | ((u64)cpuRegs.HI.UL[0] << 32u)) +
				                 ((s64)cpuRegs.GPR.r[MIPS_Rs].SL[0] * (s64)cpuRegs.GPR.r[MIPS_Rt].SL[0]);

				cpuRegs.LO.SD[0] = std::bit_cast<s32>(static_cast<u32>(temp));
				cpuRegs.HI.SD[0] = (s32)(temp >> 32u);

				if (MIPS_Rd)
				{
					cpuRegs.GPR.r[MIPS_Rd].SD[0] = cpuRegs.LO.SD[0];
				}
			}

			void MADDU()
			{
				u64 const tempu = (u64)((u64)cpuRegs.LO.UL[0] | ((u64)cpuRegs.HI.UL[0] << 32u)) +
				                  ((u64)cpuRegs.GPR.r[MIPS_Rs].UL[0] * (u64)cpuRegs.GPR.r[MIPS_Rt].UL[0]);

				cpuRegs.LO.SD[0] = (s32)(tempu & 0xffffffff);
				cpuRegs.HI.SD[0] = (s32)(tempu >> 32u);

				if (MIPS_Rd)
				{
					cpuRegs.GPR.r[MIPS_Rd].SD[0] = cpuRegs.LO.SD[0];
				}
			}

			void MADD1()
			{
				s64 const temp = (s64)((u64)cpuRegs.LO.UL[2] | ((u64)cpuRegs.HI.UL[2] << 32u)) +
				                 ((s64)cpuRegs.GPR.r[MIPS_Rs].SL[0] * (s64)cpuRegs.GPR.r[MIPS_Rt].SL[0]);

				cpuRegs.LO.SD[1] = std::bit_cast<s32>(static_cast<u32>(temp));
				cpuRegs.HI.SD[1] = (s32)(temp >> 32u);

				if (MIPS_Rd)
				{
					cpuRegs.GPR.r[MIPS_Rd].SD[0] = cpuRegs.LO.SD[1];
				}
			}

			void MADDU1()
			{
				u64 const tempu = (u64)((u64)cpuRegs.LO.UL[2] | ((u64)cpuRegs.HI.UL[2] << 32u)) +
				                  ((u64)cpuRegs.GPR.r[MIPS_Rs].UL[0] * (u64)cpuRegs.GPR.r[MIPS_Rt].UL[0]);

				cpuRegs.LO.SD[1] = (s32)(tempu & 0xffffffff);
				cpuRegs.HI.SD[1] = (s32)(tempu >> 32u);

				if (MIPS_Rd)
				{
					cpuRegs.GPR.r[MIPS_Rd].SD[0] = cpuRegs.LO.SD[1];
				}
			}

			void MFHI1()
			{
				if (!MIPS_Rd)
				{
					return;
				}
				cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.HI.UD[1];
			}

			void MFLO1()
			{
				if (!MIPS_Rd)
				{
					return;
				}
				cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.LO.UD[1];
			}

			void MTHI1()
			{
				cpuRegs.HI.UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[0];
			}

			void MTLO1()
			{
				cpuRegs.LO.UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[0];
			}

			void MULT1()
			{
				s64 const temp = (s64)cpuRegs.GPR.r[MIPS_Rs].SL[0] * cpuRegs.GPR.r[MIPS_Rt].SL[0];

				// Sign-extend into 64 bits:
				cpuRegs.LO.SD[1] = std::bit_cast<s32>(static_cast<u32>(temp));
				cpuRegs.HI.SD[1] = (s32)(temp >> 32u);

				if (MIPS_Rd)
				{
					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.LO.UD[1];
				}
			}

			void MULTU1()
			{
				u64 const tempu = (u64)cpuRegs.GPR.r[MIPS_Rs].UL[0] * cpuRegs.GPR.r[MIPS_Rt].UL[0];

				// According to docs, sign-extend into 64 bits even though it's an unsigned mult.
				cpuRegs.LO.SD[1] = (s32)(tempu & 0xffffffff);
				cpuRegs.HI.SD[1] = (s32)(tempu >> 32u);

				if (MIPS_Rd)
				{
					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.LO.UD[1];
				}
			}

			void DIV1()
			{
				if (cpuRegs.GPR.r[MIPS_Rs].UL[0] == 0x80000000 && cpuRegs.GPR.r[MIPS_Rt].UL[0] == 0xffffffff)
				{
					cpuRegs.LO.SD[1] = (s32)0x80000000;
					cpuRegs.HI.SD[1] = (s32)0x0;
				}
				else if (cpuRegs.GPR.r[MIPS_Rt].SL[0] != 0)
				{
					cpuRegs.LO.SD[1] = cpuRegs.GPR.r[MIPS_Rs].SL[0] / cpuRegs.GPR.r[MIPS_Rt].SL[0];
					cpuRegs.HI.SD[1] = cpuRegs.GPR.r[MIPS_Rs].SL[0] % cpuRegs.GPR.r[MIPS_Rt].SL[0];
				}
				else
				{
					cpuRegs.LO.SD[1] = (cpuRegs.GPR.r[MIPS_Rs].SL[0] < 0) ? 1 : -1;
					cpuRegs.HI.SD[1] = cpuRegs.GPR.r[MIPS_Rs].SL[0];
				}
			}

			void DIVU1()
			{
				if (cpuRegs.GPR.r[MIPS_Rt].UL[0] != 0)
				{
					// note: DIVU has no sign extension when assigning back to 64 bits
					// note 2: reference material strongly disagrees. (air)
					cpuRegs.LO.SD[1] = (s32)(cpuRegs.GPR.r[MIPS_Rs].UL[0] / cpuRegs.GPR.r[MIPS_Rt].UL[0]);
					cpuRegs.HI.SD[1] = (s32)(cpuRegs.GPR.r[MIPS_Rs].UL[0] % cpuRegs.GPR.r[MIPS_Rt].UL[0]);
				}
				else
				{
					cpuRegs.LO.SD[1] = -1;
					cpuRegs.HI.SD[1] = cpuRegs.GPR.r[MIPS_Rs].SL[0];
				}
			}

			namespace MMI
			{

				//*****************MMI OPCODES*********************************

				void PLZCW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					// Return the leading sign bits, excluding the original bit
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Common::CountLeadingSignBits(cpuRegs.GPR.r[MIPS_Rs].SL[0]) - 1;
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Common::CountLeadingSignBits(cpuRegs.GPR.r[MIPS_Rs].SL[1]) - 1;
				}

				PCSX2_FORCE_INLINE void PMFHL_CLAMP(u16& dst, s32 src)
				{
					if (src > 0x7fff)
					{
						dst = 0x7fff;
					}
					else if (src < -0x8000)
					{
						dst = 0x8000;
					}
					else
					{
						dst = (u16)src;
					}
				}

				void PMFHL()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					switch (MIPS_Sa)
					{
						case 0x00: // LW
							cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[0];
							cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[0];
							cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[2];
							cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[2];
							break;

						case 0x01: // UW
							cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[1];
							cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[1];
							cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[3];
							cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[3];
							break;

						case 0x02: // SLW
						{
							s64 TempS64 = std::bit_cast<s64>((static_cast<u64>(cpuRegs.HI.UL[0]) << 32u) | static_cast<u64>(cpuRegs.LO.UL[0]));

							if (TempS64 >= 0x000000007fffffffLL)
							{
								cpuRegs.GPR.r[MIPS_Rd].UD[0] = 0x000000007fffffffLL;
							}
							else if (TempS64 <= -0x80000000LL)
							{
								cpuRegs.GPR.r[MIPS_Rd].UD[0] = 0xffffffff80000000LL;
							}
							else
							{
								cpuRegs.GPR.r[MIPS_Rd].UD[0] = (s64)cpuRegs.LO.SL[0];
							}

							TempS64 = std::bit_cast<s64>((static_cast<u64>(cpuRegs.HI.UL[2]) << 32u) | static_cast<u64>(cpuRegs.LO.UL[2]));

							if (TempS64 >= 0x000000007fffffffLL)
							{
								cpuRegs.GPR.r[MIPS_Rd].UD[1] = 0x000000007fffffffLL;
							}
							else if (TempS64 <= -0x80000000LL)
							{
								cpuRegs.GPR.r[MIPS_Rd].UD[1] = 0xffffffff80000000LL;
							}
							else
							{
								cpuRegs.GPR.r[MIPS_Rd].UD[1] = (s64)cpuRegs.LO.SL[2];
							}
						}
						break;

						case 0x03: // LH
							cpuRegs.GPR.r[MIPS_Rd].US[0] = cpuRegs.LO.US[0];
							cpuRegs.GPR.r[MIPS_Rd].US[1] = cpuRegs.LO.US[2];
							cpuRegs.GPR.r[MIPS_Rd].US[2] = cpuRegs.HI.US[0];
							cpuRegs.GPR.r[MIPS_Rd].US[3] = cpuRegs.HI.US[2];
							cpuRegs.GPR.r[MIPS_Rd].US[4] = cpuRegs.LO.US[4];
							cpuRegs.GPR.r[MIPS_Rd].US[5] = cpuRegs.LO.US[6];
							cpuRegs.GPR.r[MIPS_Rd].US[6] = cpuRegs.HI.US[4];
							cpuRegs.GPR.r[MIPS_Rd].US[7] = cpuRegs.HI.US[6];
							break;

						case 0x04: // SH
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[0], std::bit_cast<s32>(cpuRegs.LO.UL[0]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[1], std::bit_cast<s32>(cpuRegs.LO.UL[1]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[2], std::bit_cast<s32>(cpuRegs.HI.UL[0]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[3], std::bit_cast<s32>(cpuRegs.HI.UL[1]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[4], std::bit_cast<s32>(cpuRegs.LO.UL[2]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[5], std::bit_cast<s32>(cpuRegs.LO.UL[3]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[6], std::bit_cast<s32>(cpuRegs.HI.UL[2]));
							PMFHL_CLAMP(cpuRegs.GPR.r[MIPS_Rd].US[7], std::bit_cast<s32>(cpuRegs.HI.UL[3]));
							break;
						default:
							break;
					}
				}

				void PMTHL()
				{
					if (MIPS_Sa != 0)
					{
						return;
					}

					cpuRegs.LO.UL[0] = cpuRegs.GPR.r[MIPS_Rs].UL[0];
					cpuRegs.HI.UL[0] = cpuRegs.GPR.r[MIPS_Rs].UL[1];
					cpuRegs.LO.UL[2] = cpuRegs.GPR.r[MIPS_Rs].UL[2];
					cpuRegs.HI.UL[2] = cpuRegs.GPR.r[MIPS_Rs].UL[3];
				}

				static PCSX2_FORCE_INLINE void PSLLHImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rt].US[n] << (MIPS_Sa & 0xfu);
				}

				void PSLLH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSLLHImpl(0);
					PSLLHImpl(1);
					PSLLHImpl(2);
					PSLLHImpl(3);
					PSLLHImpl(4);
					PSLLHImpl(5);
					PSLLHImpl(6);
					PSLLHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PSRLHImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rt].US[n] >> (MIPS_Sa & 0xfu);
				}

				void PSRLH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSRLHImpl(0);
					PSRLHImpl(1);
					PSRLHImpl(2);
					PSRLHImpl(3);
					PSRLHImpl(4);
					PSRLHImpl(5);
					PSRLHImpl(6);
					PSRLHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PSRAHImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rt].SS[n] >> (MIPS_Sa & 0xfu);
				}

				void PSRAH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSRAHImpl(0);
					PSRAHImpl(1);
					PSRAHImpl(2);
					PSRAHImpl(3);
					PSRAHImpl(4);
					PSRAHImpl(5);
					PSRAHImpl(6);
					PSRAHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PSLLWImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rt].UL[n] << MIPS_Sa;
				}

				void PSLLW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSLLWImpl(0);
					PSLLWImpl(1);
					PSLLWImpl(2);
					PSLLWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PSRLWImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rt].UL[n] >> MIPS_Sa;
				}

				void PSRLW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSRLWImpl(0);
					PSRLWImpl(1);
					PSRLWImpl(2);
					PSRLWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PSRAWImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rt].SL[n] >> MIPS_Sa;
				}

				void PSRAW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSRAWImpl(0);
					PSRAWImpl(1);
					PSRAWImpl(2);
					PSRAWImpl(3);
				}

				//*****************END OF MMI OPCODES**************************
				//*************************MMI0 OPCODES************************

				static PCSX2_FORCE_INLINE void PADDWImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rs].UL[n] + cpuRegs.GPR.r[MIPS_Rt].UL[n];
				}

				void PADDW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PADDWImpl(0);
					PADDWImpl(1);
					PADDWImpl(2);
					PADDWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PSUBWImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rs].UL[n] - cpuRegs.GPR.r[MIPS_Rt].UL[n];
				}

				void PSUBW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBWImpl(0);
					PSUBWImpl(1);
					PSUBWImpl(2);
					PSUBWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PCGTWImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SL[n] > cpuRegs.GPR.r[MIPS_Rt].SL[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0xFFFFFFFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x00000000;
					}
				}

				void PCGTW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PCGTWImpl(0);
					PCGTWImpl(1);
					PCGTWImpl(2);
					PCGTWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PMAXWImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SL[n] > cpuRegs.GPR.r[MIPS_Rt].SL[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rs].UL[n];
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rt].UL[n];
					}
				}

				void PMAXW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PMAXWImpl(0);
					PMAXWImpl(1);
					PMAXWImpl(2);
					PMAXWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PADDHImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rs].US[n] + cpuRegs.GPR.r[MIPS_Rt].US[n];
				}

				void PADDH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PADDHImpl(0);
					PADDHImpl(1);
					PADDHImpl(2);
					PADDHImpl(3);
					PADDHImpl(4);
					PADDHImpl(5);
					PADDHImpl(6);
					PADDHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PSUBHImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rs].US[n] - cpuRegs.GPR.r[MIPS_Rt].US[n];
				}

				void PSUBH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBHImpl(0);
					PSUBHImpl(1);
					PSUBHImpl(2);
					PSUBHImpl(3);
					PSUBHImpl(4);
					PSUBHImpl(5);
					PSUBHImpl(6);
					PSUBHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PCGTHImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SS[n] > cpuRegs.GPR.r[MIPS_Rt].SS[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0xFFFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x0000;
					}
				}

				void PCGTH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PCGTHImpl(0);
					PCGTHImpl(1);
					PCGTHImpl(2);
					PCGTHImpl(3);
					PCGTHImpl(4);
					PCGTHImpl(5);
					PCGTHImpl(6);
					PCGTHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PMAXHImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SS[n] > cpuRegs.GPR.r[MIPS_Rt].SS[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rs].US[n];
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rt].US[n];
					}
				}

				void PMAXH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PMAXHImpl(0);
					PMAXHImpl(1);
					PMAXHImpl(2);
					PMAXHImpl(3);
					PMAXHImpl(4);
					PMAXHImpl(5);
					PMAXHImpl(6);
					PMAXHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PADDBImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].SC[n] = std::bit_cast<s8>(static_cast<u8>(cpuRegs.GPR.r[MIPS_Rs].SC[n] + cpuRegs.GPR.r[MIPS_Rt].SC[n]));
				}

				void PADDB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PADDBImpl(i);
					}
				}

				static PCSX2_FORCE_INLINE void PSUBBImpl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].SC[n] = std::bit_cast<s8>(static_cast<u8>(cpuRegs.GPR.r[MIPS_Rs].SC[n] - cpuRegs.GPR.r[MIPS_Rt].SC[n]));
				}

				void PSUBB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PSUBBImpl(i);
					}
				}

				static PCSX2_FORCE_INLINE void PCGTBImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SC[n] > cpuRegs.GPR.r[MIPS_Rt].SC[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0xFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x00;
					}
				}

				void PCGTB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PCGTBImpl(i);
					}
				}

				static PCSX2_FORCE_INLINE void PADDSWImpl(int n)
				{
					s64 sTemp64;

					sTemp64 = (s64)cpuRegs.GPR.r[MIPS_Rs].SL[n] + (s64)cpuRegs.GPR.r[MIPS_Rt].SL[n];
					if (sTemp64 > 0x7FFFFFFF)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x7FFFFFFF;
					}
					else if ((sTemp64 < (s32)0x80000000))
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x80000000LL;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = (s32)sTemp64;
					}
				}

				void PADDSW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PADDSWImpl(0);
					PADDSWImpl(1);
					PADDSWImpl(2);
					PADDSWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PSUBSWImpl(int n)
				{
					s64 sTemp64;

					sTemp64 = (s64)cpuRegs.GPR.r[MIPS_Rs].SL[n] - (s64)cpuRegs.GPR.r[MIPS_Rt].SL[n];

					if (sTemp64 >= 0x7FFFFFFF)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x7FFFFFFF;
					}
					else if ((sTemp64 < (s32)0x80000000))
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x80000000;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = (s32)sTemp64;
					}
				}

				void PSUBSW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBSWImpl(0);
					PSUBSWImpl(1);
					PSUBSWImpl(2);
					PSUBSWImpl(3);
				}

				void PEXTLW()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Rt.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Rs.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[2] = Rt.UL[1];
					cpuRegs.GPR.r[MIPS_Rd].UL[3] = Rs.UL[1];
				}

				void PPACW()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Rt.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Rt.UL[2];
					cpuRegs.GPR.r[MIPS_Rd].UL[2] = Rs.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[3] = Rs.UL[2];
				}

				PCSX2_FORCE_INLINE void PADDSHImpl(int n)
				{
					s32 sTemp32;
					sTemp32 = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n] + (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n];

					if (sTemp32 > 0x7FFF)
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x7FFF;
					}
					else if ((sTemp32 < (s32)0xffff8000))
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x8000;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = (s16)sTemp32;
					}
				}

				void PADDSH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PADDSHImpl(0);
					PADDSHImpl(1);
					PADDSHImpl(2);
					PADDSHImpl(3);
					PADDSHImpl(4);
					PADDSHImpl(5);
					PADDSHImpl(6);
					PADDSHImpl(7);
				}

				PCSX2_FORCE_INLINE void PSUBSHImpl(int n)
				{
					s32 sTemp32;
					sTemp32 = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n] - (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n];

					if (sTemp32 >= 0x7FFF)
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x7FFF;
					}
					else if ((sTemp32 < (s32)0xffff8000))
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x8000;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = (s16)sTemp32;
					}
				}

				void PSUBSH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBSHImpl(0);
					PSUBSHImpl(1);
					PSUBSHImpl(2);
					PSUBSHImpl(3);
					PSUBSHImpl(4);
					PSUBSHImpl(5);
					PSUBSHImpl(6);
					PSUBSHImpl(7);
				}

				void PEXTLH()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rs.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[1];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rs.US[1];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rs.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[3];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rs.US[3];
				}

				void PPACH()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rt.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rs.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rs.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rs.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rs.US[6];
				}

				PCSX2_FORCE_INLINE void PADDSBImpl(int n)
				{
					s16 sTemp16;
					sTemp16 = static_cast<s16>(cpuRegs.GPR.r[MIPS_Rs].SC[n] + cpuRegs.GPR.r[MIPS_Rt].SC[n]);

					if (sTemp16 > 0x7F)
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x7F;
					}
					else if (sTemp16 < /*(s16)0xff80*/ (s16)-128)
					{ // be sure
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x80;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = (s8)sTemp16;
					}
				}

				void PADDSB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PADDSBImpl(i);
					}
				}

				static PCSX2_FORCE_INLINE void PSUBSBImpl(u8 n)
				{
					s16 sTemp16;
					sTemp16 = static_cast<s16>(cpuRegs.GPR.r[MIPS_Rs].SC[n] - cpuRegs.GPR.r[MIPS_Rt].SC[n]);

					if (sTemp16 >= 0x7F)
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x7F;
					}
					else if (sTemp16 < /*(s16)0xff80*/ (s16)-128)
					{ // be sure
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x80;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = (s8)sTemp16;
					}
				}

				void PSUBSB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PSUBSBImpl(i);
					}
				}

				void PEXTLB()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UC[0] = Rt.UC[0];
					cpuRegs.GPR.r[MIPS_Rd].UC[1] = Rs.UC[0];
					cpuRegs.GPR.r[MIPS_Rd].UC[2] = Rt.UC[1];
					cpuRegs.GPR.r[MIPS_Rd].UC[3] = Rs.UC[1];

					cpuRegs.GPR.r[MIPS_Rd].UC[4] = Rt.UC[2];
					cpuRegs.GPR.r[MIPS_Rd].UC[5] = Rs.UC[2];
					cpuRegs.GPR.r[MIPS_Rd].UC[6] = Rt.UC[3];
					cpuRegs.GPR.r[MIPS_Rd].UC[7] = Rs.UC[3];

					cpuRegs.GPR.r[MIPS_Rd].UC[8] = Rt.UC[4];
					cpuRegs.GPR.r[MIPS_Rd].UC[9] = Rs.UC[4];
					cpuRegs.GPR.r[MIPS_Rd].UC[10] = Rt.UC[5];
					cpuRegs.GPR.r[MIPS_Rd].UC[11] = Rs.UC[5];

					cpuRegs.GPR.r[MIPS_Rd].UC[12] = Rt.UC[6];
					cpuRegs.GPR.r[MIPS_Rd].UC[13] = Rs.UC[6];
					cpuRegs.GPR.r[MIPS_Rd].UC[14] = Rt.UC[7];
					cpuRegs.GPR.r[MIPS_Rd].UC[15] = Rs.UC[7];
				}

				void PPACB()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UC[0] = Rt.UC[0];
					cpuRegs.GPR.r[MIPS_Rd].UC[1] = Rt.UC[2];
					cpuRegs.GPR.r[MIPS_Rd].UC[2] = Rt.UC[4];
					cpuRegs.GPR.r[MIPS_Rd].UC[3] = Rt.UC[6];

					cpuRegs.GPR.r[MIPS_Rd].UC[4] = Rt.UC[8];
					cpuRegs.GPR.r[MIPS_Rd].UC[5] = Rt.UC[10];
					cpuRegs.GPR.r[MIPS_Rd].UC[6] = Rt.UC[12];
					cpuRegs.GPR.r[MIPS_Rd].UC[7] = Rt.UC[14];

					cpuRegs.GPR.r[MIPS_Rd].UC[8] = Rs.UC[0];
					cpuRegs.GPR.r[MIPS_Rd].UC[9] = Rs.UC[2];
					cpuRegs.GPR.r[MIPS_Rd].UC[10] = Rs.UC[4];
					cpuRegs.GPR.r[MIPS_Rd].UC[11] = Rs.UC[6];

					cpuRegs.GPR.r[MIPS_Rd].UC[12] = Rs.UC[8];
					cpuRegs.GPR.r[MIPS_Rd].UC[13] = Rs.UC[10];
					cpuRegs.GPR.r[MIPS_Rd].UC[14] = Rs.UC[12];
					cpuRegs.GPR.r[MIPS_Rd].UC[15] = Rs.UC[14];
				}

				PCSX2_FORCE_INLINE void PEXT5Impl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] =
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] & 0x0000001Fu) << 3u) |
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] & 0x000003E0u) << 6u) |
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] & 0x00007C00u) << 9u) |
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] & 0x00008000u) << 16u);
				}

				void PEXT5()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PEXT5Impl(0);
					PEXT5Impl(1);
					PEXT5Impl(2);
					PEXT5Impl(3);
				}

				PCSX2_FORCE_INLINE void PPAC5Impl(int n)
				{
					cpuRegs.GPR.r[MIPS_Rd].UL[n] =
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] >> 3u) & 0x0000001Fu) |
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] >> 6u) & 0x000003E0u) |
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] >> 9u) & 0x00007C00u) |
						((cpuRegs.GPR.r[MIPS_Rt].UL[n] >> 16u) & 0x00008000u);
				}

				void PPAC5()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PPAC5Impl(0);
					PPAC5Impl(1);
					PPAC5Impl(2);
					PPAC5Impl(3);
				}

				//***END OF MMI0 OPCODES******************************************
				//**********MMI1 OPCODES**************************************

				static PCSX2_FORCE_INLINE void PABSWImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rt].UL[n] == 0x80000000)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x7fffffff; //clamp
					}
					else if (cpuRegs.GPR.r[MIPS_Rt].SL[n] < 0)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = -cpuRegs.GPR.r[MIPS_Rt].SL[n];
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = cpuRegs.GPR.r[MIPS_Rt].SL[n];
					}
				}

				void PABSW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PABSWImpl(0);
					PABSWImpl(1);
					PABSWImpl(2);
					PABSWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PCEQWImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].UL[n] == cpuRegs.GPR.r[MIPS_Rt].UL[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0xFFFFFFFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x00000000;
					}
				}

				void PCEQW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PCEQWImpl(0);
					PCEQWImpl(1);
					PCEQWImpl(2);
					PCEQWImpl(3);
				}

				static PCSX2_FORCE_INLINE void PMINWImpl(u8 n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SL[n] < cpuRegs.GPR.r[MIPS_Rt].SL[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].SL[n] = cpuRegs.GPR.r[MIPS_Rs].SL[n];
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].SL[n] = cpuRegs.GPR.r[MIPS_Rt].SL[n];
					}
				}

				void PMINW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PMINWImpl(0);
					PMINWImpl(1);
					PMINWImpl(2);
					PMINWImpl(3);
				}

				void PADSBH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBHImpl(0);
					PSUBHImpl(1);
					PSUBHImpl(2);
					PSUBHImpl(3);
					PADDHImpl(4);
					PADDHImpl(5);
					PADDHImpl(6);
					PADDHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PABSHImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rt].US[n] == 0x8000)
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x7fff; //clamp
					}
					else if (cpuRegs.GPR.r[MIPS_Rt].SS[n] < 0)
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = -cpuRegs.GPR.r[MIPS_Rt].SS[n];
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rt].SS[n];
					}
				}

				void PABSH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PABSHImpl(0);
					PABSHImpl(1);
					PABSHImpl(2);
					PABSHImpl(3);
					PABSHImpl(4);
					PABSHImpl(5);
					PABSHImpl(6);
					PABSHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PCEQHImpl(u8 n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].US[n] == cpuRegs.GPR.r[MIPS_Rt].US[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0xFFFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x0000;
					}
				}

				void PCEQH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PCEQHImpl(0);
					PCEQHImpl(1);
					PCEQHImpl(2);
					PCEQHImpl(3);
					PCEQHImpl(4);
					PCEQHImpl(5);
					PCEQHImpl(6);
					PCEQHImpl(7);
				}

				static PCSX2_FORCE_INLINE void PMINHImpl(u8 n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].SS[n] < cpuRegs.GPR.r[MIPS_Rt].SS[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rs].US[n];
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = cpuRegs.GPR.r[MIPS_Rt].US[n];
					}
				}

				void PMINH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PMINHImpl(0);
					PMINHImpl(1);
					PMINHImpl(2);
					PMINHImpl(3);
					PMINHImpl(4);
					PMINHImpl(5);
					PMINHImpl(6);
					PMINHImpl(7);
				}

				PCSX2_FORCE_INLINE void PCEQBImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].UC[n] == cpuRegs.GPR.r[MIPS_Rt].UC[n])
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0xFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x00;
					}
				}

				void PCEQB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PCEQBImpl(i);
					}
				}

				PCSX2_FORCE_INLINE void PADDUWImpl(int n)
				{
					s64 tmp;
					tmp = (s64)cpuRegs.GPR.r[MIPS_Rs].UL[n] + (s64)cpuRegs.GPR.r[MIPS_Rt].UL[n];

					if (tmp > 0xffffffff)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0xffffffff;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = (u32)tmp;
					}
				}

				void PADDUW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PADDUWImpl(0);
					PADDUWImpl(1);
					PADDUWImpl(2);
					PADDUWImpl(3);
				}

				PCSX2_FORCE_INLINE void PSUBUWImpl(int n)
				{
					s64 sTemp64;
					sTemp64 = (s64)cpuRegs.GPR.r[MIPS_Rs].UL[n] - (s64)cpuRegs.GPR.r[MIPS_Rt].UL[n];

					if (sTemp64 <= 0x0)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = 0x0;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[n] = (u32)sTemp64;
					}
				}

				void PSUBUW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBUWImpl(0);
					PSUBUWImpl(1);
					PSUBUWImpl(2);
					PSUBUWImpl(3);
				}

				void PEXTUW()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Rt.UL[2];
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Rs.UL[2];
					cpuRegs.GPR.r[MIPS_Rd].UL[2] = Rt.UL[3];
					cpuRegs.GPR.r[MIPS_Rd].UL[3] = Rs.UL[3];
				}

				PCSX2_FORCE_INLINE void PADDUHImpl(int n)
				{
					s32 sTemp32;
					sTemp32 = (s32)cpuRegs.GPR.r[MIPS_Rs].US[n] + (s32)cpuRegs.GPR.r[MIPS_Rt].US[n];

					if (sTemp32 > 0xFFFF)
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0xFFFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = (u16)sTemp32;
					}
				}

				void PADDUH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PADDUHImpl(0);
					PADDUHImpl(1);
					PADDUHImpl(2);
					PADDUHImpl(3);
					PADDUHImpl(4);
					PADDUHImpl(5);
					PADDUHImpl(6);
					PADDUHImpl(7);
				}

				PCSX2_FORCE_INLINE void PSUBUHImpl(int n)
				{
					s32 sTemp32;
					sTemp32 = (s32)cpuRegs.GPR.r[MIPS_Rs].US[n] - (s32)cpuRegs.GPR.r[MIPS_Rt].US[n];

					if (sTemp32 <= 0x0)
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = 0x0;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].US[n] = (u16)sTemp32;
					}
				}

				void PSUBUH()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					PSUBUHImpl(0);
					PSUBUHImpl(1);
					PSUBUHImpl(2);
					PSUBUHImpl(3);
					PSUBUHImpl(4);
					PSUBUHImpl(5);
					PSUBUHImpl(6);
					PSUBUHImpl(7);
				}

				void PEXTUH()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rs.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[5];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rs.US[5];

					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rs.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[7];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rs.US[7];
				}

				PCSX2_FORCE_INLINE void PADDUBImpl(int n)
				{
					u16 Temp16;
					Temp16 = (u16)cpuRegs.GPR.r[MIPS_Rs].UC[n] + (u16)cpuRegs.GPR.r[MIPS_Rt].UC[n];

					if (Temp16 > 0xFF)
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0xFF;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = (u8)Temp16;
					}
				}

				void PADDUB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PADDUBImpl(i);
					}
				}

				PCSX2_FORCE_INLINE void PSUBUBImpl(int n)
				{
					s16 sTemp16;
					sTemp16 = static_cast<s16>(cpuRegs.GPR.r[MIPS_Rs].UC[n] - cpuRegs.GPR.r[MIPS_Rt].UC[n]);

					if (sTemp16 <= 0x0)
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = 0x0;
					}
					else
					{
						cpuRegs.GPR.r[MIPS_Rd].UC[n] = (u8)sTemp16;
					}
				}

				void PSUBUB()
				{
					int i;
					if (!MIPS_Rd)
					{
						return;
					}

					for (i = 0; i < 16; i++)
					{
						PSUBUBImpl(i);
					}
				}

				void PEXTUB()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UC[0] = Rt.UC[8];
					cpuRegs.GPR.r[MIPS_Rd].UC[1] = Rs.UC[8];
					cpuRegs.GPR.r[MIPS_Rd].UC[2] = Rt.UC[9];
					cpuRegs.GPR.r[MIPS_Rd].UC[3] = Rs.UC[9];
					cpuRegs.GPR.r[MIPS_Rd].UC[4] = Rt.UC[10];
					cpuRegs.GPR.r[MIPS_Rd].UC[5] = Rs.UC[10];
					cpuRegs.GPR.r[MIPS_Rd].UC[6] = Rt.UC[11];
					cpuRegs.GPR.r[MIPS_Rd].UC[7] = Rs.UC[11];
					cpuRegs.GPR.r[MIPS_Rd].UC[8] = Rt.UC[12];
					cpuRegs.GPR.r[MIPS_Rd].UC[9] = Rs.UC[12];
					cpuRegs.GPR.r[MIPS_Rd].UC[10] = Rt.UC[13];
					cpuRegs.GPR.r[MIPS_Rd].UC[11] = Rs.UC[13];
					cpuRegs.GPR.r[MIPS_Rd].UC[12] = Rt.UC[14];
					cpuRegs.GPR.r[MIPS_Rd].UC[13] = Rs.UC[14];
					cpuRegs.GPR.r[MIPS_Rd].UC[14] = Rt.UC[15];
					cpuRegs.GPR.r[MIPS_Rd].UC[15] = Rs.UC[15];
				}

				//int saZero = 0;
				void QFSRV()
				{ // JayteeMaster: changed a bit to avoid screw up
					GPR_reg Rd;
					if (!MIPS_Rd)
					{
						return;
					}

					u32 const sa_amt = cpuRegs.sa << 3u;
					if (sa_amt == 0)
					{
						cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.GPR.r[MIPS_Rt].UD[0];
						cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.GPR.r[MIPS_Rt].UD[1];
						//saZero++;
						//if( saZero >= 388800 )
						//Console.WriteLn( "SA Is Zero, Bitch: %d zeros and counting.", saZero );
					}
					else
					{
						//Console.WriteLn( "SA Properly Valued at: %d (after %d zeros)", sa_amt, saZero );
						//saZero = 0;
						if (sa_amt < 64)
						{
							/*
			cpuRegs.GPR.r[_Rd_].UD[0] = cpuRegs.GPR.r[_Rt_].UD[0] >> sa_amt;
			cpuRegs.GPR.r[_Rd_].UD[1] = cpuRegs.GPR.r[_Rt_].UD[1] >> sa_amt;
			cpuRegs.GPR.r[_Rd_].UD[0]|= cpuRegs.GPR.r[_Rt_].UD[1] << (64 - sa_amt);
			cpuRegs.GPR.r[_Rd_].UD[1]|= cpuRegs.GPR.r[_Rs_].UD[0] << (64 - sa_amt);
			*/
							Rd.UD[0] = cpuRegs.GPR.r[MIPS_Rt].UD[0] >> sa_amt;
							Rd.UD[1] = cpuRegs.GPR.r[MIPS_Rt].UD[1] >> sa_amt;
							Rd.UD[0] |= cpuRegs.GPR.r[MIPS_Rt].UD[1] << (64 - sa_amt);
							Rd.UD[1] |= cpuRegs.GPR.r[MIPS_Rs].UD[0] << (64 - sa_amt);
							cpuRegs.GPR.r[MIPS_Rd] = Rd;
						}
						else
						{
							/*
			cpuRegs.GPR.r[_Rd_].UD[0] = cpuRegs.GPR.r[_Rt_].UD[1] >> (sa_amt - 64);
			cpuRegs.GPR.r[_Rd_].UD[1] = cpuRegs.GPR.r[_Rs_].UD[0] >> (sa_amt - 64);
			cpuRegs.GPR.r[_Rd_].UD[0]|= cpuRegs.GPR.r[_Rs_].UD[0] << (128 - sa_amt);
			cpuRegs.GPR.r[_Rd_].UD[1]|= cpuRegs.GPR.r[_Rs_].UD[1] << (128 - sa_amt);
			*/
							Rd.UD[0] = cpuRegs.GPR.r[MIPS_Rt].UD[1] >> (sa_amt - 64);
							Rd.UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[0] >> (sa_amt - 64);
							if (sa_amt != 64)
							{
								// A 64 bit shift is equivalent to a 0 bit shift because value is masked
								// on 6 bits
								Rd.UD[0] |= cpuRegs.GPR.r[MIPS_Rs].UD[0] << (128u - sa_amt);
								Rd.UD[1] |= cpuRegs.GPR.r[MIPS_Rs].UD[1] << (128u - sa_amt);
							}
							cpuRegs.GPR.r[MIPS_Rd] = Rd;
						}
					}
				}

				//********END OF MMI1 OPCODES***********************************

				//*********MMI2 OPCODES***************************************

				static PCSX2_FORCE_INLINE void PMADDWImpl(int dd, int ss)
				{
					s64 const temp = ((s64)cpuRegs.GPR.r[MIPS_Rs].SL[ss] * (s64)cpuRegs.GPR.r[MIPS_Rt].SL[ss]);
					s64 temp2 = temp + ((s64)cpuRegs.HI.SL[ss] << 32u);

					//PlayStation 2 division voodoo, for some reason only the lower half is affected
					if (ss == 0)
					{
						if (((cpuRegs.GPR.r[MIPS_Rt].SL[ss] & 0x7FFFFFFF) == 0 || (cpuRegs.GPR.r[MIPS_Rt].SL[ss] & 0x7FFFFFFF) == 0x7FFFFFFF) &&
							cpuRegs.GPR.r[MIPS_Rs].SL[ss] != cpuRegs.GPR.r[MIPS_Rt].SL[ss])
						{
							temp2 += 0x70000000;
						}
					}
					//Multiplication error on the PS2 causes this not to be exactly >> 32 (off by 1)
					temp2 = (s32)(temp2 / 4294967295);

					cpuRegs.LO.SD[dd] = std::bit_cast<s32>(static_cast<u32>(temp)) + cpuRegs.LO.SL[ss];
					cpuRegs.HI.SD[dd] = (s32)temp2;

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[static_cast<sptr>(dd) * 2] = cpuRegs.LO.UL[static_cast<sptr>(dd) * 2];
						cpuRegs.GPR.r[MIPS_Rd].UL[(static_cast<sptr>(dd) * 2) + 1] = cpuRegs.HI.UL[static_cast<sptr>(dd) * 2];
					}
				}

				void PMADDW()
				{
					PMADDWImpl(0, 0);
					PMADDWImpl(1, 2);
				}

				void PSLLVW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].SD[0] = (s64)(s32)(cpuRegs.GPR.r[MIPS_Rt].UL[0] << (cpuRegs.GPR.r[MIPS_Rs].UL[0] & 0x1Fu));
					cpuRegs.GPR.r[MIPS_Rd].SD[1] = (s64)(s32)(cpuRegs.GPR.r[MIPS_Rt].UL[2] << (cpuRegs.GPR.r[MIPS_Rs].UL[2] & 0x1Fu));
				}

				void PSRLVW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].SD[0] = (s64)(s32)(cpuRegs.GPR.r[MIPS_Rt].UL[0] >>
															  (cpuRegs.GPR.r[MIPS_Rs].UL[0] & 0x1Fu));
					cpuRegs.GPR.r[MIPS_Rd].SD[1] = (s64)(s32)(cpuRegs.GPR.r[MIPS_Rt].UL[2] >>
															  (cpuRegs.GPR.r[MIPS_Rs].UL[2] & 0x1Fu));
				}

				PCSX2_FORCE_INLINE void PMSUBWImpl(int dd, int ss)
				{
					s64 const temp = ((s64)cpuRegs.GPR.r[MIPS_Rs].SL[ss] * (s64)cpuRegs.GPR.r[MIPS_Rt].SL[ss]);
					s64 temp2 = ((s64)cpuRegs.HI.SL[ss] << 32u) - temp;

					//Multiplication error on the PS2 causes this not to be exactly >> 32 (off by 1)
					temp2 = (s32)(temp2 / 4294967295);

					cpuRegs.LO.SD[dd] = cpuRegs.LO.SL[ss] - std::bit_cast<s32>(static_cast<u32>(temp));
					cpuRegs.HI.SD[dd] = (s32)temp2;

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[static_cast<sptr>(dd) * 2] = cpuRegs.LO.UL[static_cast<sptr>(dd) * 2];
						cpuRegs.GPR.r[MIPS_Rd].UL[(static_cast<sptr>(dd) * 2) + 1] = cpuRegs.HI.UL[static_cast<sptr>(dd) * 2];
					}
				}

				void PMSUBW()
				{
					PMSUBWImpl(0, 0);
					PMSUBWImpl(1, 2);
				}

				void PMFHI()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.HI.UD[0];
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.HI.UD[1];
				}

				void PMFLO()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.LO.UD[0];
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.LO.UD[1];
				}

				void PINTH()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rs.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[1];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rs.US[5];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rs.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[3];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rs.US[7];
				}

				PCSX2_FORCE_INLINE void PMULTWImpl(int dd, int ss)
				{
					s64 const temp = (s64)cpuRegs.GPR.r[MIPS_Rs].SL[ss] * (s64)cpuRegs.GPR.r[MIPS_Rt].SL[ss];

					cpuRegs.LO.UD[dd] = std::bit_cast<s32>(static_cast<u32>(temp));
					cpuRegs.HI.UD[dd] = (s32)(temp >> 32u);

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].SD[dd] = temp;
					}
				}

				void PMULTW()
				{
					PMULTWImpl(0, 0);
					PMULTWImpl(1, 2);
				}

				PCSX2_FORCE_INLINE void PDIVWImpl(int dd, int ss)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].UL[ss] == 0x80000000 && cpuRegs.GPR.r[MIPS_Rt].UL[ss] == 0xffffffff)
					{
						cpuRegs.LO.SD[dd] = (s32)0x80000000;
						cpuRegs.HI.SD[dd] = (s32)0;
					}
					else if (cpuRegs.GPR.r[MIPS_Rt].SL[ss] != 0)
					{
						cpuRegs.LO.SD[dd] = cpuRegs.GPR.r[MIPS_Rs].SL[ss] / cpuRegs.GPR.r[MIPS_Rt].SL[ss];
						cpuRegs.HI.SD[dd] = cpuRegs.GPR.r[MIPS_Rs].SL[ss] % cpuRegs.GPR.r[MIPS_Rt].SL[ss];
					}
					else
					{
						cpuRegs.LO.SD[dd] = (cpuRegs.GPR.r[MIPS_Rs].SL[ss] < 0) ? 1 : -1;
						cpuRegs.HI.SD[dd] = cpuRegs.GPR.r[MIPS_Rs].SL[ss];
					}
				}

				void PDIVW()
				{
					PDIVWImpl(0, 0);
					PDIVWImpl(1, 2);
				}

				void PCPYLD()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					// note: first _Rs_, since the other way when _Rd_ equals
					// _Rs_ or _Rt_ this would screw up
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[0];
					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.GPR.r[MIPS_Rt].UD[0];
				}

				void PMADDH()
				{ // JayteeMaster: changed a bit to avoid screw up
					u32 temp;

					temp = cpuRegs.LO.UL[0] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[0] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[0];
					cpuRegs.LO.UL[0] = temp;
					/* if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[0] = temp; */

					temp = cpuRegs.LO.UL[1] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[1];
					cpuRegs.LO.UL[1] = temp;

					temp = cpuRegs.HI.UL[0] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[2] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[2];
					cpuRegs.HI.UL[0] = temp;
					/* if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[1] = temp; */

					temp = cpuRegs.HI.UL[1] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[3] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[3];
					cpuRegs.HI.UL[1] = temp;

					temp = cpuRegs.LO.UL[2] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[4] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[4];
					cpuRegs.LO.UL[2] = temp;
					/* if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[2] = temp; */

					temp = cpuRegs.LO.UL[3] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[5] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[5];
					cpuRegs.LO.UL[3] = temp;

					temp = cpuRegs.HI.UL[2] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[6] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[6];
					cpuRegs.HI.UL[2] = temp;
					/* if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[3] = temp; */

					temp = cpuRegs.HI.UL[3] + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[7] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[7];
					cpuRegs.HI.UL[3] = temp;

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[2];
						cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[2];
					}
				}

				// JayteeMaster: changed a bit to avoid screw up
				PCSX2_FORCE_INLINE void PHMADH_LOImpl(int dd, int n)
				{
					s32 const firsttemp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n + 1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n + 1];
					s32 const temp = firsttemp + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n];

					cpuRegs.LO.UL[dd] = temp;
					cpuRegs.LO.UL[dd + 1] = firsttemp;
				}

				PCSX2_FORCE_INLINE void PHMADH_HIImpl(int dd, int n)
				{
					s32 const firsttemp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n + 1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n + 1];
					s32 const temp = firsttemp + (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n];

					cpuRegs.HI.UL[dd] = temp;
					cpuRegs.HI.UL[dd + 1] = firsttemp;
				}

				void PHMADH()
				{ // JayteeMaster: changed a bit to avoid screw up. Also used 0,2,4,6 instead of 0,1,2,3
					PHMADH_LOImpl(0, 0);
					PHMADH_HIImpl(0, 2);
					PHMADH_LOImpl(2, 4);
					PHMADH_HIImpl(2, 6);
					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[2];
						cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[2];
					}
				}

				void PAND()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.GPR.r[MIPS_Rs].UD[0] & cpuRegs.GPR.r[MIPS_Rt].UD[0];
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[1] & cpuRegs.GPR.r[MIPS_Rt].UD[1];
				}

				void PXOR()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.GPR.r[MIPS_Rs].UD[0] ^ cpuRegs.GPR.r[MIPS_Rt].UD[0];
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[1] ^ cpuRegs.GPR.r[MIPS_Rt].UD[1];
				}

				void PMSUBH()
				{ // JayteeMaster: changed a bit to avoid screw up
					u32 temp;

					temp = cpuRegs.LO.UL[0] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[0] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[0];
					cpuRegs.LO.UL[0] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[0] = temp;*/

					temp = cpuRegs.LO.UL[1] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[1];
					cpuRegs.LO.UL[1] = temp;

					temp = cpuRegs.HI.UL[0] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[2] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[2];
					cpuRegs.HI.UL[0] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[1] = temp;*/

					temp = cpuRegs.HI.UL[1] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[3] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[3];
					cpuRegs.HI.UL[1] = temp;

					temp = cpuRegs.LO.UL[2] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[4] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[4];
					cpuRegs.LO.UL[2] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[2] = temp;*/

					temp = cpuRegs.LO.UL[3] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[5] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[5];
					cpuRegs.LO.UL[3] = temp;

					temp = cpuRegs.HI.UL[2] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[6] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[6];
					cpuRegs.HI.UL[2] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[3] = temp;*/

					temp = cpuRegs.HI.UL[3] - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[7] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[7];
					cpuRegs.HI.UL[3] = temp;

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[2];
						cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[2];
					}
				}

				// JayteeMaster: changed a bit to avoid screw up
				static PCSX2_FORCE_INLINE void PHMSBH_LOImpl(int dd, int n)
				{
					s32 const firsttemp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n + 1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n + 1];
					s32 const temp = firsttemp - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n];

					cpuRegs.LO.UL[dd] = temp;
					cpuRegs.LO.UL[dd + 1] = ~static_cast<u32>(firsttemp); // undocumented behaviour
				}
				static PCSX2_FORCE_INLINE void PHMSBH_HIImpl(int dd, int n)
				{
					s32 const firsttemp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n + 1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n + 1];
					s32 const temp = firsttemp - (s32)cpuRegs.GPR.r[MIPS_Rs].SS[n] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[n];

					cpuRegs.HI.UL[dd] = temp;
					cpuRegs.HI.UL[dd + 1] = ~static_cast<u32>(firsttemp); // undocumented behaviour
				}

				void PHMSBH()
				{ // JayteeMaster: changed a bit to avoid screw up
					PHMSBH_LOImpl(0, 0);
					PHMSBH_HIImpl(0, 2);
					PHMSBH_LOImpl(2, 4);
					PHMSBH_HIImpl(2, 6);
					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[2];
						cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[2];
					}
				}

				void PEXEH()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rt.US[1];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rt.US[3];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rt.US[5];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rt.US[7];
				}

				void PREVH()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[3];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[1];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[7];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rt.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[5];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rt.US[4];
				}

				void PMULTH()
				{ // JayteeMaster: changed a bit to avoid screw up
					s32 temp;

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[0] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[0];
					cpuRegs.LO.UL[0] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[0] = temp;*/

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[1] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[1];
					cpuRegs.LO.UL[1] = temp;

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[2] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[2];
					cpuRegs.HI.UL[0] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[1] = temp;*/

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[3] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[3];
					cpuRegs.HI.UL[1] = temp;

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[4] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[4];
					cpuRegs.LO.UL[2] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[2] = temp;*/

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[5] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[5];
					cpuRegs.LO.UL[3] = temp;

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[6] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[6];
					cpuRegs.HI.UL[2] = temp;
					/*if (_Rd_) cpuRegs.GPR.r[_Rd_].UL[3] = temp;*/

					temp = (s32)cpuRegs.GPR.r[MIPS_Rs].SS[7] * (s32)cpuRegs.GPR.r[MIPS_Rt].SS[7];
					cpuRegs.HI.UL[3] = temp;

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UL[0] = cpuRegs.LO.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[1] = cpuRegs.HI.UL[0];
						cpuRegs.GPR.r[MIPS_Rd].UL[2] = cpuRegs.LO.UL[2];
						cpuRegs.GPR.r[MIPS_Rd].UL[3] = cpuRegs.HI.UL[2];
					}
				}

				PCSX2_FORCE_INLINE void PDIVBWImpl(int n)
				{
					if (cpuRegs.GPR.r[MIPS_Rs].UL[n] == 0x80000000 && cpuRegs.GPR.r[MIPS_Rt].US[0] == 0xffff)
					{
						cpuRegs.LO.SL[n] = (s32)0x80000000;
						cpuRegs.HI.SL[n] = (s32)0x0;
					}
					else if (cpuRegs.GPR.r[MIPS_Rt].US[0] != 0)
					{
						cpuRegs.LO.SL[n] = cpuRegs.GPR.r[MIPS_Rs].SL[n] / cpuRegs.GPR.r[MIPS_Rt].SS[0];
						cpuRegs.HI.SL[n] = cpuRegs.GPR.r[MIPS_Rs].SL[n] % cpuRegs.GPR.r[MIPS_Rt].SS[0];
					}
					else
					{
						cpuRegs.LO.SL[n] = (cpuRegs.GPR.r[MIPS_Rs].SL[n] < 0) ? 1 : -1;
						cpuRegs.HI.SL[n] = cpuRegs.GPR.r[MIPS_Rs].SL[n];
					}
				}

				void PDIVBW()
				{
					PDIVBWImpl(0);
					PDIVBWImpl(1);
					PDIVBWImpl(2);
					PDIVBWImpl(3);
				}

				void PEXEW()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Rt.UL[2];
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Rt.UL[1];
					cpuRegs.GPR.r[MIPS_Rd].UL[2] = Rt.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[3] = Rt.UL[3];
				}

				void PROT3W()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Rt.UL[1];
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Rt.UL[2];
					cpuRegs.GPR.r[MIPS_Rd].UL[2] = Rt.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[3] = Rt.UL[3];
				}

				//*****END OF MMI2 OPCODES***********************************

				//*************************MMI3 OPCODES************************

				static PCSX2_FORCE_INLINE void PMADDUWImpl(int dd, int ss)
				{
					u64 const tempu = (u64)((u64)cpuRegs.LO.UL[ss] | ((u64)cpuRegs.HI.UL[ss] << 32u)) +
					                  ((u64)cpuRegs.GPR.r[MIPS_Rs].UL[ss] * (u64)cpuRegs.GPR.r[MIPS_Rt].UL[ss]);

					cpuRegs.LO.SD[dd] = (s32)(tempu & 0xffffffff);
					cpuRegs.HI.SD[dd] = (s32)(tempu >> 32u);

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UD[dd] = tempu;
					}
				}

				void PMADDUW()
				{
					PMADDUWImpl(0, 0);
					PMADDUWImpl(1, 2);
				}

				void PSRAVW()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].SD[0] = (s64)(cpuRegs.GPR.r[MIPS_Rt].SL[0] >>
														 (cpuRegs.GPR.r[MIPS_Rs].UL[0] & 0x1Fu));
					cpuRegs.GPR.r[MIPS_Rd].SD[1] = (s64)(cpuRegs.GPR.r[MIPS_Rt].SL[2] >>
														 (cpuRegs.GPR.r[MIPS_Rs].UL[2] & 0x1Fu));
				}

				void PMTHI()
				{
					cpuRegs.HI.UD[0] = cpuRegs.GPR.r[MIPS_Rs].UD[0];
					cpuRegs.HI.UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[1];
				}

				void PMTLO()
				{
					cpuRegs.LO.UD[0] = cpuRegs.GPR.r[MIPS_Rs].UD[0];
					cpuRegs.LO.UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[1];
				}

				void PINTEH()
				{
					GPR_reg Rs, Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rs = cpuRegs.GPR.r[MIPS_Rs];
					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rs.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rs.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rs.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rs.US[6];
				}

				PCSX2_FORCE_INLINE void PMULTUWImpl(int dd, int ss)
				{
					u64 const tempu = (u64)cpuRegs.GPR.r[MIPS_Rs].UL[ss] * (u64)cpuRegs.GPR.r[MIPS_Rt].UL[ss];

					cpuRegs.LO.UD[dd] = (s32)(tempu & 0xffffffff);
					cpuRegs.HI.UD[dd] = (s32)(tempu >> 32u);

					if (MIPS_Rd)
					{
						cpuRegs.GPR.r[MIPS_Rd].UD[dd] = tempu;
					}
				}


				void PMULTUW()
				{
					PMULTUWImpl(0, 0);
					PMULTUWImpl(1, 2);
				}

				PCSX2_FORCE_INLINE void PDIVUWImpl(int dd, int ss)
				{
					if (cpuRegs.GPR.r[MIPS_Rt].UL[ss] != 0)
					{
						cpuRegs.LO.SD[dd] = (s32)(cpuRegs.GPR.r[MIPS_Rs].UL[ss] / cpuRegs.GPR.r[MIPS_Rt].UL[ss]);
						cpuRegs.HI.SD[dd] = (s32)(cpuRegs.GPR.r[MIPS_Rs].UL[ss] % cpuRegs.GPR.r[MIPS_Rt].UL[ss]);
					}
					else
					{
						cpuRegs.LO.SD[dd] = -1;
						cpuRegs.HI.SD[dd] = cpuRegs.GPR.r[MIPS_Rs].SL[ss];
					}
				}

				void PDIVUW()
				{
					PDIVUWImpl(0, 0);
					PDIVUWImpl(1, 2);
				}

				void PCPYUD()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					// note: first _Rs_, since the other way when _Rd_ equals
					// _Rs_ or _Rt_ this would screw up
					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.GPR.r[MIPS_Rs].UD[1];
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.GPR.r[MIPS_Rt].UD[1];
				}

				void POR()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].UD[0] = cpuRegs.GPR.r[MIPS_Rs].UD[0] | cpuRegs.GPR.r[MIPS_Rt].UD[0];
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = cpuRegs.GPR.r[MIPS_Rs].UD[1] | cpuRegs.GPR.r[MIPS_Rt].UD[1];
				}

				void PNOR()
				{
					if (!MIPS_Rd)
					{
						return;
					}

					cpuRegs.GPR.r[MIPS_Rd].UD[0] = ~(cpuRegs.GPR.r[MIPS_Rs].UD[0] | cpuRegs.GPR.r[MIPS_Rt].UD[0]);
					cpuRegs.GPR.r[MIPS_Rd].UD[1] = ~(cpuRegs.GPR.r[MIPS_Rs].UD[1] | cpuRegs.GPR.r[MIPS_Rt].UD[1]);
				}

				void PEXCH()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rt.US[2];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[1];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rt.US[3];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rt.US[6];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[5];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rt.US[7];
				}

				void PCPYH()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].US[0] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[1] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[2] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[3] = Rt.US[0];
					cpuRegs.GPR.r[MIPS_Rd].US[4] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[5] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[6] = Rt.US[4];
					cpuRegs.GPR.r[MIPS_Rd].US[7] = Rt.US[4];
				}

				void PEXCW()
				{
					GPR_reg Rt;

					if (!MIPS_Rd)
					{
						return;
					}

					Rt = cpuRegs.GPR.r[MIPS_Rt];
					cpuRegs.GPR.r[MIPS_Rd].UL[0] = Rt.UL[0];
					cpuRegs.GPR.r[MIPS_Rd].UL[1] = Rt.UL[2];
					cpuRegs.GPR.r[MIPS_Rd].UL[2] = Rt.UL[1];
					cpuRegs.GPR.r[MIPS_Rd].UL[3] = Rt.UL[3];
				}

				//**********************END OF MMI3 OPCODES********************

				// obs:
				// QFSRV not verified

			} // namespace MMI
		} // namespace OpcodeImpl
	} // namespace Interpreter
} // namespace R5900
