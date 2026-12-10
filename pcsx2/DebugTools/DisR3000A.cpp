// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "R3000A.h"
#include "Debug.h"

namespace R3000A
{
	static char ostr[1024];

// Names of registers
	const char * const disRNameGPR[] = {
		"r0", "at", "v0", "v1", "a0", "a1","a2", "a3",
		"t0", "t1", "t2", "t3", "t4", "t5","t6", "t7",
		"s0", "s1", "s2", "s3", "s4", "s5","s6", "s7",
		"t8", "t9", "k0", "k1", "gp", "sp","fp", "ra",
		"HI", "LO" };

	const char * const disRNameCP0[] = {
		"Index"     , "Random"    , "EntryLo0", "EntryLo1", "Context" , "PageMask"  , "Wired"     , "*Check me*",
		"BadVAddr"  , "Count"     , "EntryHi" , "Compare" , "Status"  , "Cause"     , "ExceptPC"  , "PRevID"    ,
		"Config"    , "LLAddr"    , "WatchLo" , "WatchHi" , "XContext", "*RES*"     , "*RES*"     , "*RES*"     ,
		"*RES*"     , "*RES* "    , "PErr"    , "CacheErr", "TagLo"   , "TagHi"     , "ErrorEPC"  , "*RES*"     };

// Type definition of our functions

typedef char* (*TdisR3000AF)(u32 code, u32 pc);

// These macros are used to assemble the disassembler functions
#define MakeDisFg(fn, b) char* fn(u32 code, u32 pc) { b; return ostr; }
#define MakeDisF(fn, b) \
	static char* fn(u32 code, u32 pc) { \
		std::snprintf(ostr, sizeof(ostr), "%8.8x %8.8x:", pc, code); \
		b; /*ostr[(strlen(ostr) - 1)] = 0;*/ return ostr; \
	}


#undef MIPS_Funct
#undef MIPS_Rd
#undef MIPS_Rt
#undef MIPS_Rs
#undef MIPS_Sa
#undef MIPS_Im
#undef MIPS_InstrucTarget

#define MIPS_Funct  ((code      ) & 0x3Fu) // The funct part of the instruction register
#define MIPS_Rd     ((code >> 11u) & 0x1Fu) // The rd part of the instruction register
#define MIPS_Rt     ((code >> 16u) & 0x1Fu) // The rt part of the instruction register
#define MIPS_Rs     ((code >> 21u) & 0x1Fu) // The rs part of the instruction register
#define MIPS_Sa     ((code >>  6u) & 0x1Fu) // The sa part of the instruction register
#define MIPS_Im     ( code & 0xFFFFu)      // The immediate part of the instruction register

#define MIPS_InstrucTarget  ((pc & 0xf0000000) + ((code & 0x03ffffffu) * 4))
#define _Branch_  (pc + 4 + ((short)MIPS_Im * 4))

#define dName(i)	std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %-7s,", i)
#define dGPR(i)		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x (%s),", psxRegs.GPR.r[i], disRNameGPR[i])
#define dCP0(i)		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x (%s),", psxRegs.CP0.r[i], disRNameCP0[i])
#define dHI()		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x (%s),", psxRegs.GPR.n.hi, "hi")
#define dLO()		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x (%s),", psxRegs.GPR.n.lo, "lo")
#define dImm()		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %4.4x (%d),", MIPS_Im, MIPS_Im)
#define dTarget()	std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x,", MIPS_InstrucTarget)
#define dSa()		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %2.2x (%d),", MIPS_Sa, MIPS_Sa)
#define dOfB()		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %4.4x (%8.8x (%s)),", MIPS_Im, psxRegs.GPR.r[MIPS_Rs], disRNameGPR[MIPS_Rs])
#define dOffset()	std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x,", _Branch_)
#define dCode()		std::snprintf(ostr + std::strlen(ostr), std::size(ostr) - std::strlen(ostr), " %8.8x,", (code >> 6) & 0xffffff)

/*********************************************************
* Arithmetic with immediate operand                      *
* Format:  OP rt, rs, immediate                          *
*********************************************************/
MakeDisF(disADDI,		dName("ADDI");  dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)
MakeDisF(disADDIU,		dName("ADDIU"); dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)
MakeDisF(disANDI,		dName("ANDI");  dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)
MakeDisF(disORI,		dName("ORI");   dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)
MakeDisF(disSLTI,		dName("SLTI");  dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)
MakeDisF(disSLTIU,		dName("SLTIU"); dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)
MakeDisF(disXORI,		dName("XORI");  dGPR(MIPS_Rt); dGPR(MIPS_Rs); dImm();)

/*********************************************************
* Register arithmetic                                    *
* Format:  OP rd, rs, rt                                 *
*********************************************************/
MakeDisF(disADD,		dName("ADD");  dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disADDU,		dName("ADDU"); dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disAND,		dName("AND");  dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disNOR,		dName("NOR");  dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disOR,			dName("OR");   dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disSLT,		dName("SLT");  dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disSLTU,		dName("SLTU"); dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disSUB,		dName("SUB");  dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disSUBU,		dName("SUBU"); dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disXOR,		dName("XOR");  dGPR(MIPS_Rd); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)

/*********************************************************
* Register arithmetic & Register trap logic              *
* Format:  OP rs, rt                                     *
*********************************************************/
MakeDisF(disDIV,		dName("DIV");   dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disDIVU,		dName("DIVU");  dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disMULT,		dName("MULT");  dGPR(MIPS_Rs); dGPR(MIPS_Rt);)
MakeDisF(disMULTU,		dName("MULTU"); dGPR(MIPS_Rs); dGPR(MIPS_Rt);)

/*********************************************************
* Register branch logic                                  *
* Format:  OP rs, offset                                 *
*********************************************************/
MakeDisF(disBGEZ,		dName("BGEZ");   dGPR(MIPS_Rs); dOffset();)
MakeDisF(disBGEZAL,		dName("BGEZAL"); dGPR(MIPS_Rs); dOffset();)
MakeDisF(disBGTZ,		dName("BGTZ");   dGPR(MIPS_Rs); dOffset();)
MakeDisF(disBLEZ,		dName("BLEZ");   dGPR(MIPS_Rs); dOffset();)
MakeDisF(disBLTZ,		dName("BLTZ");   dGPR(MIPS_Rs); dOffset();)
MakeDisF(disBLTZAL,		dName("BLTZAL"); dGPR(MIPS_Rs); dOffset();)

/*********************************************************
* Shift arithmetic with constant shift                   *
* Format:  OP rd, rt, sa                                 *
*********************************************************/
MakeDisF(disSLL,		if (code) { dName("SLL"); dGPR(MIPS_Rd); dGPR(MIPS_Rt); dSa(); } else { dName("NOP"); })
MakeDisF(disSRA,		dName("SRA"); dGPR(MIPS_Rd); dGPR(MIPS_Rt); dSa();)
MakeDisF(disSRL,		dName("SRL"); dGPR(MIPS_Rd); dGPR(MIPS_Rt); dSa();)

/*********************************************************
* Shift arithmetic with variant register shift           *
* Format:  OP rd, rt, rs                                 *
*********************************************************/
MakeDisF(disSLLV,		dName("SLLV");  dGPR(MIPS_Rd); dGPR(MIPS_Rt); dGPR(MIPS_Rs);)
MakeDisF(disSRAV,		dName("SRAV");  dGPR(MIPS_Rd); dGPR(MIPS_Rt); dGPR(MIPS_Rs);)
MakeDisF(disSRLV,		dName("SRLV");  dGPR(MIPS_Rd); dGPR(MIPS_Rt); dGPR(MIPS_Rs);)

/*********************************************************
* Load higher 16 bits of the first word in GPR with imm  *
* Format:  OP rt, immediate                              *
*********************************************************/
MakeDisF(disLUI,		dName("LUI"); dGPR(MIPS_Rt); dImm();)

/*********************************************************
* Move from HI/LO to GPR                                 *
* Format:  OP rd                                         *
*********************************************************/
MakeDisF(disMFHI,		dName("MFHI"); dGPR(MIPS_Rd); dHI();)
MakeDisF(disMFLO,		dName("MFLO"); dGPR(MIPS_Rd); dLO();)

/*********************************************************
* Move from GPR to HI/LO                                 *
* Format:  OP rd                                         *
*********************************************************/
MakeDisF(disMTHI,		dName("MTHI"); dHI(); dGPR(MIPS_Rs);)
MakeDisF(disMTLO,		dName("MTLO"); dLO(); dGPR(MIPS_Rs);)

/*********************************************************
* Special purpose instructions                           *
* Format:  OP                                            *
*********************************************************/
MakeDisF(disBREAK,		dName("BREAK"))
MakeDisF(disRFE,		dName("RFE"))
MakeDisF(disSYSCALL,	dName("SYSCALL"))



MakeDisF(disRTPS,		dName("RTPS"))
MakeDisF(disOP  ,		dName("OP"))
MakeDisF(disNCLIP,		dName("NCLIP"))
MakeDisF(disDPCS,		dName("DPCS"))
MakeDisF(disINTPL,		dName("INTPL"))
MakeDisF(disMVMVA,		dName("MVMVA"))
MakeDisF(disNCDS ,		dName("NCDS"))
MakeDisF(disCDP ,		dName("CDP"))
MakeDisF(disNCDT ,		dName("NCDT"))
MakeDisF(disNCCS ,		dName("NCCS"))
MakeDisF(disCC  ,		dName("CC"))
MakeDisF(disNCS ,		dName("NCS"))
MakeDisF(disNCT  ,		dName("NCT"))
MakeDisF(disSQR  ,		dName("SQR"))
MakeDisF(disDCPL ,		dName("DCPL"))
MakeDisF(disDPCT ,		dName("DPCT"))
MakeDisF(disAVSZ3,		dName("AVSZ3"))
MakeDisF(disAVSZ4,		dName("AVSZ4"))
MakeDisF(disRTPT ,		dName("RTPT"))
MakeDisF(disGPF  ,		dName("GPF"))
MakeDisF(disGPL  ,		dName("GPL"))
MakeDisF(disNCCT ,		dName("NCCT"))

MakeDisF(disMFC2,		dName("MFC2"); dGPR(MIPS_Rt);)
MakeDisF(disCFC2,		dName("CFC2"); dGPR(MIPS_Rt);)
MakeDisF(disMTC2,		dName("MTC2"))
MakeDisF(disCTC2,		dName("CTC2"))

/*********************************************************
* Register branch logic                                  *
* Format:  OP rs, rt, offset                             *
*********************************************************/
MakeDisF(disBEQ,		dName("BEQ"); dGPR(MIPS_Rs); dGPR(MIPS_Rt); dOffset();)
MakeDisF(disBNE,		dName("BNE"); dGPR(MIPS_Rs); dGPR(MIPS_Rt); dOffset();)

/*********************************************************
* Jump to target                                         *
* Format:  OP target                                     *
*********************************************************/
MakeDisF(disJ,			dName("J");   dTarget();)
MakeDisF(disJAL,		dName("JAL"); dTarget(); dGPR(31);)

/*********************************************************
* Register jump                                          *
* Format:  OP rs, rd                                     *
*********************************************************/
MakeDisF(disJR,			dName("JR");   dGPR(MIPS_Rs);)
MakeDisF(disJALR,		dName("JALR"); dGPR(MIPS_Rs); dGPR(MIPS_Rd))

/*********************************************************
* Load and store for GPR                                 *
* Format:  OP rt, offset(base)                           *
*********************************************************/
MakeDisF(disLB,			dName("LB");    dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLBU,		dName("LBU");   dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLH,			dName("LH");    dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLHU,		dName("LHU");   dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLW,			dName("LW");    dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLWL,		dName("LWL");   dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLWR,		dName("LWR");   dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disLWC2,		dName("LWC2");  dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disSB,			dName("SB");    dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disSH,			dName("SH");    dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disSW,			dName("SW");    dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disSWL,		dName("SWL");   dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disSWR,		dName("SWR");   dGPR(MIPS_Rt);  dOfB();)
MakeDisF(disSWC2,		dName("SWC2");  dGPR(MIPS_Rt);  dOfB();)

/*********************************************************
* Moves between GPR and COPx                             *
* Format:  OP rt, fs                                     *
*********************************************************/
MakeDisF(disMFC0,		dName("MFC0"); dGPR(MIPS_Rt); dCP0(MIPS_Rd);)
MakeDisF(disMTC0,		dName("MTC0"); dCP0(MIPS_Rd); dGPR(MIPS_Rt);)
MakeDisF(disCFC0,		dName("CFC0"); dGPR(MIPS_Rt); dCP0(MIPS_Rd);)
MakeDisF(disCTC0,		dName("CTC0"); dCP0(MIPS_Rd); dGPR(MIPS_Rt);)

/*********************************************************
* Unknow instruction (would generate an exception)       *
* Format:  ?                                             *
*********************************************************/
MakeDisF(disNULL,		dName("*** Bad OP ***");)


TdisR3000AF disR3000A_SPECIAL[] = { // Subset of disSPECIAL
	disSLL , disNULL , disSRL , disSRA , disSLLV   , disNULL  , disSRLV  , disSRAV ,
	disJR  , disJALR , disNULL, disNULL, disSYSCALL, disBREAK , disNULL  , disNULL ,
	disMFHI, disMTHI , disMFLO, disMTLO, disNULL   , disNULL  , disNULL  , disNULL ,
	disMULT, disMULTU, disDIV , disDIVU, disNULL   , disNULL  , disNULL  , disNULL ,
	disADD , disADDU , disSUB , disSUBU, disAND    , disOR    , disXOR   , disNOR  ,
	disNULL, disNULL , disSLT , disSLTU, disNULL   , disNULL  , disNULL  , disNULL ,
	disNULL, disNULL , disNULL, disNULL, disNULL   , disNULL  , disNULL   , disNULL ,
	disNULL, disNULL , disNULL, disNULL, disNULL   , disNULL  , disNULL  , disNULL};

MakeDisF(disSPECIAL,	disR3000A_SPECIAL[MIPS_Funct](code, pc))

TdisR3000AF disR3000A_BCOND[] = { // Subset of disBCOND
	disBLTZ  , disBGEZ  , disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disNULL  , disNULL  , disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disBLTZAL, disBGEZAL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disNULL  , disNULL  , disNULL, disNULL, disNULL, disNULL, disNULL, disNULL};

MakeDisF(disBCOND,	disR3000A_BCOND[MIPS_Rt](code, pc))

TdisR3000AF disR3000A_COP0[] = { // Subset of disCOP0
	disMFC0, disNULL, disCFC0, disNULL, disMTC0, disNULL, disCTC0, disNULL,
	disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disRFE , disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL};

MakeDisF(disCOP0,		disR3000A_COP0[MIPS_Rs](code, pc))

TdisR3000AF disR3000A_BASIC[] = { // Subset of disBASIC (based on rs)
	disMFC2, disNULL, disCFC2, disNULL, disMTC2, disNULL, disCTC2, disNULL,
	disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL,
	disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL, disNULL};

MakeDisF(disBASIC,		disR3000A_BASIC[MIPS_Rs](code, pc))

TdisR3000AF disR3000A_COP2[] = { // Subset of disR3000F_COP2 (based on funct)
	disBASIC, disRTPS , disNULL , disNULL , disNULL, disNULL , disNCLIP, disNULL,
	disNULL , disNULL , disNULL , disNULL , disOP  , disNULL , disNULL , disNULL,
	disDPCS , disINTPL, disMVMVA, disNCDS , disCDP , disNULL , disNCDT , disNULL,
	disNULL , disNULL , disNULL , disNCCS , disCC  , disNULL , disNCS  , disNULL,
	disNCT  , disNULL , disNULL , disNULL , disNULL, disNULL , disNULL , disNULL,
	disSQR  , disDCPL , disDPCT , disNULL , disNULL, disAVSZ3, disAVSZ4, disNULL,
	disRTPT , disNULL , disNULL , disNULL , disNULL, disNULL , disNULL , disNULL,
	disNULL , disNULL , disNULL , disNULL , disNULL, disGPF  , disGPL  , disNCCT   };

MakeDisF(disCOP2,		disR3000A_COP2[MIPS_Funct](code, pc))

TdisR3000AF disR3000A[] = {
	disSPECIAL    , disBCOND     , disJ       , disJAL  , disBEQ , disBNE , disBLEZ , disBGTZ ,
	disADDI       , disADDIU     , disSLTI    , disSLTIU, disANDI, disORI , disXORI , disLUI  ,
	disCOP0       , disNULL      , disCOP2    , disNULL , disNULL, disNULL, disNULL , disNULL ,
	disNULL       , disNULL      , disNULL    , disNULL , disNULL, disNULL, disNULL , disNULL ,
	disLB         , disLH        , disLWL     , disLW   , disLBU , disLHU , disLWR  , disNULL ,
	disSB         , disSH        , disSWL     , disSW   , disNULL, disNULL, disSWR  , disNULL ,
	disNULL       , disNULL      , disLWC2    , disNULL , disNULL, disNULL, disNULL , disNULL ,
	disNULL       , disNULL      , disSWC2    , disNULL  , disNULL, disNULL, disNULL , disNULL };

MakeDisFg(disR3000AF,	disR3000A[code >> 26u](code, pc))

}
