// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

// clang-format off

//if defined, will send much info in reply to the API title info queri from PCSX2
//default should be undefined
//#define GSTITLEINFO_API_FORCE_VERBOSE

#include "GSVector.h"

constexpr u32 VM_SIZE = 4194304u;
constexpr u32 HALF_VM_SIZE = (VM_SIZE / 2u);
constexpr u32 GS_PAGE_SIZE = 8192u;
constexpr u32 GS_BLOCK_SIZE = 256u;
constexpr u32 GS_COLUMN_SIZE = 64u;
constexpr u32 GS_BLOCKS_PER_PAGE = (GS_PAGE_SIZE / GS_BLOCK_SIZE);

constexpr u32 GS_MAX_PAGES =  (VM_SIZE / GS_PAGE_SIZE);
constexpr u32 GS_MAX_BLOCKS = (VM_SIZE / GS_BLOCK_SIZE);
constexpr u32 GS_MAX_COLUMNS = (VM_SIZE / GS_COLUMN_SIZE);

#pragma pack(push, 1)

enum GS_PRIM : u8
{
	GS_POINTLIST     = 0,
	GS_LINELIST      = 1,
	GS_LINESTRIP     = 2,
	GS_TRIANGLELIST  = 3,
	GS_TRIANGLESTRIP = 4,
	GS_TRIANGLEFAN   = 5,
	GS_SPRITE        = 6,
	GS_INVALID       = 7,
};

enum GS_PRIM_CLASS : u8
{
	GS_POINT_CLASS    = 0,
	GS_LINE_CLASS     = 1,
	GS_TRIANGLE_CLASS = 2,
	GS_SPRITE_CLASS   = 3,
	GS_INVALID_CLASS  = 7,
};

enum GIF_REG : u8
{
	GIF_REG_PRIM    = 0x00,
	GIF_REG_RGBA    = 0x01,
	GIF_REG_STQ     = 0x02,
	GIF_REG_UV      = 0x03,
	GIF_REG_XYZF2   = 0x04,
	GIF_REG_XYZ2    = 0x05,
	GIF_REG_TEX0_1  = 0x06,
	GIF_REG_TEX0_2  = 0x07,
	GIF_REG_CLAMP_1 = 0x08,
	GIF_REG_CLAMP_2 = 0x09,
	GIF_REG_FOG     = 0x0a,
	GIF_REG_INVALID = 0x0b,
	GIF_REG_XYZF3   = 0x0c,
	GIF_REG_XYZ3    = 0x0d,
	GIF_REG_A_D     = 0x0e,
	GIF_REG_NOP     = 0x0f,
};

enum GIF_REG_COMPLEX : u8
{
	GIF_REG_STQRGBAXYZF2 = 0x00,
	GIF_REG_STQRGBAXYZ2 = 0x01,
};

enum GIF_A_D_REG : u8
{
	GIF_A_D_REG_PRIM       = 0x00,
	GIF_A_D_REG_RGBAQ      = 0x01,
	GIF_A_D_REG_ST         = 0x02,
	GIF_A_D_REG_UV         = 0x03,
	GIF_A_D_REG_XYZF2      = 0x04,
	GIF_A_D_REG_XYZ2       = 0x05,
	GIF_A_D_REG_TEX0_1     = 0x06,
	GIF_A_D_REG_TEX0_2     = 0x07,
	GIF_A_D_REG_CLAMP_1    = 0x08,
	GIF_A_D_REG_CLAMP_2    = 0x09,
	GIF_A_D_REG_FOG        = 0x0a,
	GIF_A_D_REG_XYZF3      = 0x0c,
	GIF_A_D_REG_XYZ3       = 0x0d,
	GIF_A_D_REG_NOP        = 0x0f,
	GIF_A_D_REG_TEX1_1     = 0x14,
	GIF_A_D_REG_TEX1_2     = 0x15,
	GIF_A_D_REG_TEX2_1     = 0x16,
	GIF_A_D_REG_TEX2_2     = 0x17,
	GIF_A_D_REG_XYOFFSET_1 = 0x18,
	GIF_A_D_REG_XYOFFSET_2 = 0x19,
	GIF_A_D_REG_PRMODECONT = 0x1a,
	GIF_A_D_REG_PRMODE     = 0x1b,
	GIF_A_D_REG_TEXCLUT    = 0x1c,
	GIF_A_D_REG_SCANMSK    = 0x22,
	GIF_A_D_REG_MIPTBP1_1  = 0x34,
	GIF_A_D_REG_MIPTBP1_2  = 0x35,
	GIF_A_D_REG_MIPTBP2_1  = 0x36,
	GIF_A_D_REG_MIPTBP2_2  = 0x37,
	GIF_A_D_REG_TEXA       = 0x3b,
	GIF_A_D_REG_FOGCOL     = 0x3d,
	GIF_A_D_REG_TEXFLUSH   = 0x3f,
	GIF_A_D_REG_SCISSOR_1  = 0x40,
	GIF_A_D_REG_SCISSOR_2  = 0x41,
	GIF_A_D_REG_ALPHA_1    = 0x42,
	GIF_A_D_REG_ALPHA_2    = 0x43,
	GIF_A_D_REG_DIMX       = 0x44,
	GIF_A_D_REG_DTHE       = 0x45,
	GIF_A_D_REG_COLCLAMP   = 0x46,
	GIF_A_D_REG_TEST_1     = 0x47,
	GIF_A_D_REG_TEST_2     = 0x48,
	GIF_A_D_REG_PABE       = 0x49,
	GIF_A_D_REG_FBA_1      = 0x4a,
	GIF_A_D_REG_FBA_2      = 0x4b,
	GIF_A_D_REG_FRAME_1    = 0x4c,
	GIF_A_D_REG_FRAME_2    = 0x4d,
	GIF_A_D_REG_ZBUF_1     = 0x4e,
	GIF_A_D_REG_ZBUF_2     = 0x4f,
	GIF_A_D_REG_BITBLTBUF  = 0x50,
	GIF_A_D_REG_TRXPOS     = 0x51,
	GIF_A_D_REG_TRXREG     = 0x52,
	GIF_A_D_REG_TRXDIR     = 0x53,
	GIF_A_D_REG_HWREG      = 0x54,
	GIF_A_D_REG_SIGNAL     = 0x60,
	GIF_A_D_REG_FINISH     = 0x61,
	GIF_A_D_REG_LABEL      = 0x62,
	GIF_A_D_REG_PRIVATE_TEX_CONTROL = 0x70,
	GIF_A_D_REG_PRIVATE_TEX_DATA    = 0x71,
	GIF_A_D_REG_BANK_TRANSFER       = 0x72,
};

enum GIF_FLG : u8
{
	GIF_FLG_PACKED  = 0,
	GIF_FLG_REGLIST = 1,
	GIF_FLG_IMAGE   = 2,
	GIF_FLG_IMAGE2  = 3,
};

enum GS_PSM : u8
{
	PSMCT32  =  0, // 0000-0000
	PSMCT24  =  1, // 0000-0001
	PSMCT16  =  2, // 0000-0010
	PSMCT16S = 10, // 0000-1010
	PSGPU24  = 18, // 0001-0010
	PSMT8    = 19, // 0001-0011
	PSMT4    = 20, // 0001-0100
	PSMT8H   = 27, // 0001-1011
	PSMT4HL  = 36, // 0010-0100
	PSMT4HH  = 44, // 0010-1100
	PSMZ32   = 48, // 0011-0000
	PSMZ24   = 49, // 0011-0001
	PSMZ16   = 50, // 0011-0010
	PSMZ16S  = 58, // 0011-1010
};

enum GS_TFX : u8
{
	TFX_MODULATE   = 0,
	TFX_DECAL      = 1,
	TFX_HIGHLIGHT  = 2,
	TFX_HIGHLIGHT2 = 3,
	TFX_NONE       = 4,
};

enum GS_CLAMP : u8
{
	CLAMP_REPEAT        = 0,
	CLAMP_CLAMP         = 1,
	CLAMP_REGION_CLAMP  = 2,
	CLAMP_REGION_REPEAT = 3,
};

enum GS_ZTST : u8
{
	ZTST_NEVER   = 0,
	ZTST_ALWAYS  = 1,
	ZTST_GEQUAL  = 2,
	ZTST_GREATER = 3,
};

enum GS_ATST : u8
{
	ATST_NEVER    = 0,
	ATST_ALWAYS   = 1,
	ATST_LESS     = 2,
	ATST_LEQUAL   = 3,
	ATST_EQUAL    = 4,
	ATST_GEQUAL   = 5,
	ATST_GREATER  = 6,
	ATST_NOTEQUAL = 7,
};

enum GS_AFAIL : u8
{
	AFAIL_KEEP     = 0,
	AFAIL_FB_ONLY  = 1,
	AFAIL_ZB_ONLY  = 2,
	AFAIL_RGB_ONLY = 3,
};

enum GS_ALPHA_BITS : u8
{
	ALPHA_ABD_CS = 0,
	ALPHA_ABD_CD = 1,
	ALPHA_C_AS   = 0,
	ALPHA_C_AD   = 1,
	ALPHA_C_FIX  = 2,
};

enum class GS_MIN_FILTER : uint8_t
{
	Nearest                = 0,
	Linear                 = 1,
	Nearest_Mipmap_Nearest = 2,
	Nearest_Mipmap_Linear  = 3,
	Linear_Mipmap_Nearest  = 4,
	Linear_Mipmap_Linear   = 5,
};

#define GS_DEFINE_REG64(prefix, name) \
	union prefix##name \
	{                  \
		u64 U64;    \
		u32 U32[2]; \
		void operator = (const GSVector4i& v) {GSVector4i::storel(this, v);} \
		bool operator == (const union prefix##name& r) const {return static_cast<GSVector4i>(r).eq(*this);} \
		bool operator != (const union prefix##name& r) const {return !static_cast<GSVector4i>(r).eq(*this);} \
		operator GSVector4i() const {return GSVector4i::loadl(this);} \
		struct {

#define GS_DEFINE_REG128(prefix, name) \
	union prefix##name \
	{                  \
		u64 U64[2]; \
		u32 U32[4]; \
		struct {

#define GS_REG_END }; };
#define GS_REG_END2 };

#define GS_REG_SET_END };

GS_DEFINE_REG64(GSReg, BGCOLOR)
	u8 R;
	u8 G;
	u8 B;
	u8 PAD_1[5];
GS_REG_END

GS_DEFINE_REG64(GSReg, BUSDIR)
	u32 DIR   :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GSReg, CSR)
	u32 rSIGNAL : 1;
	u32 rFINISH : 1;
	u32 rHSINT  : 1;
	u32 rVSINT  : 1;
	u32 rEDWINT : 1;
	u32 rZERO1  : 1;
	u32 rZERO2  : 1;
	u32 r_PAD1  : 1;
	u32 rFLUSH  : 1;
	u32 rRESET  : 1;
	u32 r_PAD2  : 2;
	u32 rNFIELD : 1;
	u32 rFIELD  : 1;
	u32 rFIFO   : 2;
	u32 rREV    : 8;
	u32 rID     : 8;
	u32 wSIGNAL : 1;
	u32 wFINISH : 1;
	u32 wHSINT  : 1;
	u32 wVSINT  : 1;
	u32 wEDWINT : 1;
	u32 wZERO1  : 1;
	u32 wZERO2  : 1;
	u32 w_PAD1  : 1;
	u32 wFLUSH  : 1;
	u32 wRESET  : 1;
	u32 w_PAD2  : 2;
	u32 wNFIELD : 1;
	u32 wFIELD  : 1;
	u32 wFIFO   : 2;
	u32 wREV    : 8;
	u32 wID     : 8;
GS_REG_END

GS_DEFINE_REG64(GSReg, DISPFB) // (-1/2)
	u32 FBP   :  9;
	u32 FBW   :  6;
	u32 PSM   :  5;
	u32 PAD0  : 12;
	u32 DBX   : 11;
	u32 DBY   : 11;
	u32 PAD_2 : 10;
GS_REG_END2
	u32 Block() const { return static_cast<u32>(FBP) << 5U; }
GS_REG_END2

GS_DEFINE_REG64(GSReg, DISPLAY) // (-1/2)
	u32 DX    : 12;
	u32 DY    : 11;
	u32 MAGH  :  4;
	u32 MAGV  :  2;
	u32 PAD0  :  3;
	u32 DW    : 12;
	u32 DH    : 11;
	u32 PAD_2 :  9;
GS_REG_END

GS_DEFINE_REG64(GSReg, EXTBUF)
	u32 EXBP  : 14;
	u32 EXBW  :  6;
	u32 FBIN  :  2;
	u32 WFFMD :  1;
	u32 EMODA :  2;
	u32 EMODC :  2;
	u32 PAD_1 :  5;
	u32 WDX   : 11;
	u32 WDY   : 11;
	u32 PAD_2 : 10;
GS_REG_END

GS_DEFINE_REG64(GSReg, EXTDATA)
	u32 SX    : 12;
	u32 SY    : 11;
	u32 SMPH  :  4;
	u32 SMPV  :  2;
	u32 PAD_1 :  3;
	u32 WW    : 12;
	u32 WH    : 11;
	u32 PAD_2 :  9;
GS_REG_END

GS_DEFINE_REG64(GSReg, EXTWRITE)
	u32 WRITE :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GSReg, IMR)
	u32 PAD_1     :  8;
	u32 SIGMSK    :  1;
	u32 FINISHMSK :  1;
	u32 HSMSK     :  1;
	u32 VSMSK     :  1;
	u32 EDWMSK    :  1;
	u32 PAD_2     : 19;
	u32 PAD_3     : 32;
GS_REG_END

GS_DEFINE_REG64(GSReg, PMODE)
union
{
	struct
	{
		u32 EN1   :  1;
		u32 EN2   :  1;
		u32 CRTMD :  3;
		u32 MMOD  :  1;
		u32 AMOD  :  1;
		u32 SLBG  :  1;
		u32 ALP   :  8;
		u32 PAD0  : 16;
		u32 PAD_1 : 32;
	};

	struct
	{
		u32 EN    :  2;
		u32 PAD_2 : 30;
		u32 PAD_3 : 32;
	};
};
GS_REG_END

GS_DEFINE_REG64(GSReg, SIGLBLID)
	u32 SIGID;
	u32 LBLID;
GS_REG_END

GS_DEFINE_REG64(GSReg, SMODE1)
	u32 RC     :  3;
	u32 LC     :  7;
	u32 T1248  :  2;
	u32 SLCK   :  1;
	u32 CMOD   :  2;
	u32 EX     :  1;
	u32 PRST   :  1;
	u32 SINT   :  1;
	u32 XPCK   :  1;
	u32 PCK2   :  2;
	u32 SPML   :  4;
	u32 GCONT  :  1; // YCrCb
	u32 PHS    :  1;
	u32 PVS    :  1;
	u32 PEHS   :  1;
	u32 PEVS   :  1;
	u32 CLKSEL :  2;
	u32 NVCK   :  1;
	u32 SLCK2  :  1;
	u32 VCKSEL :  2;
	u32 VHP    :  1;
	u32 PAD_1  : 27;
GS_REG_END

/*

// pal

CLKSEL=1 CMOD=3 EX=0 GCONT=0 LC=32 NVCK=1 PCK2=0 PEHS=0 PEVS=0 PHS=0 PRST=1 PVS=0 RC=4 SINT=0 SLCK=0 SLCK2=1 SPML=4 T1248=1 VCKSEL=1 VHP=0 XPCK=0

// ntsc

CLKSEL=1 CMOD=2 EX=0 GCONT=0 LC=32 NVCK=1 PCK2=0 PEHS=0 PEVS=0 PHS=0 PRST=1 PVS=0 RC=4 SINT=0 SLCK=0 SLCK2=1 SPML=4 T1248=1 VCKSEL=1 VHP=0 XPCK=0

// ntsc progressive (SoTC)

CLKSEL=1 CMOD=0 EX=0 GCONT=0 LC=32 NVCK=1 PCK2=0 PEHS=0 PEVS=0 PHS=0 PRST=1 PVS=0 RC=4 SINT=0 SLCK=0 SLCK2=1 SPML=2 T1248=1 VCKSEL=1 VHP=1 XPCK=0

*/

GS_DEFINE_REG64(GSReg, SMODE2)
	u32 INT   :  1;
	u32 FFMD  :  1;
	u32 DPMS  :  2;
	u32 PAD_2 : 28;
	u32 PAD_3 : 32;
GS_REG_END

GS_DEFINE_REG64(GSReg, SRFSH)
	u32 DUMMY0;
	// TODO
GS_REG_END

GS_DEFINE_REG64(GSReg, SYNCH1)
	u32 DUMMY0;
	// TODO
GS_REG_END

GS_DEFINE_REG64(GSReg, SYNCH2)
	u32 DUMMY0;
	// TODO
GS_REG_END

GS_DEFINE_REG64(GSReg, SYNCV)
	u32 VFP  : 10; // Vertical Front Porchinterval (?s)
	u32 VFPE : 10; // Vertical Front Porchinterval End (?s)
	u32 VBP  : 12; // Vertical Back Porchinterval (?s)
	u32 VBPE : 10; // Vertical Back Porchinterval End (?s)
	u32 VDP  : 11; // Vertical Differential Phase
	u32 VS   : 11; // Vertical Synchronization Timing
GS_REG_END

union GSReg
{
	u64 U64;
	u32 U32[2];
	GSRegBGCOLOR  BGCOLOR;
	GSRegBUSDIR   BUSDIR;
	GSRegCSR      CSR;
	GSRegDISPFB   DISPFB;
	GSRegDISPLAY  DISPLAY;
	GSRegEXTBUF   EXTBUF;
	GSRegEXTDATA  EXTDATA;
	GSRegEXTWRITE EXTWRITE;
	GSRegIMR      IMR;
	GSRegPMODE    PMODE;
	GSRegSIGLBLID SIGLBLID;
	GSRegSMODE1   SMODE1;
	GSRegSMODE2   SMODE2;
GS_REG_SET_END

//
// GIFTag

union GIFTag
{
	u64 U64[2];
	u32 U32[4];
	struct {
	u32 NLOOP : 15;
	u32 EOP   :  1;
	u32 PAD_1 : 16;
	u32 PAD_2 : 14;
	u32 PRE   :  1;
	u32 PRIM  : 11;
	u32 FLG   :  2; // enum GIF_FLG
	u32 NREG  :  4;
	u64 REGS;
GS_REG_END

// GIFReg

GS_DEFINE_REG64(GIFReg, ALPHA)
	u32 A     :  2;
	u32 B     :  2;
	u32 C     :  2;
	u32 D     :  2;
	u32 PAD_1 : 24;
	u8 FIX;
	u8 PAD_2[3];
GS_REG_END2
	// opaque => output will be Cs/As/zero
	PCSX2_FORCE_INLINE bool IsOpaque() const { return ((A == B || (C == 2 && FIX == 0)) && D == 0) || (A == 0 && B == D && C == 2 && FIX == 0x80); }
	PCSX2_FORCE_INLINE bool IsOpaque(int amin, int amax) const { return ((A == B || amax == 0) && D == 0) || (A == 0 && B == D && amin == 0x80 && amax == 0x80); }
	PCSX2_FORCE_INLINE bool IsCd() const { return (A == B) && (D == 1); }
	PCSX2_FORCE_INLINE bool IsAdditive() const { return (A == 0 && B == 2 && (C != 2 || FIX != 0) && D == 1); }

	// output will be Cd, Cs is discarded
	PCSX2_FORCE_INLINE bool IsCdOutput() const { return (C == 2 && D != 1 && FIX == 0x00); }
	PCSX2_FORCE_INLINE bool IsCdInBlend() const { return (A == 1 || B == 1 || D == 1); }
	PCSX2_FORCE_INLINE bool IsUsingCs() const { return (A == 0 || B == 0 || D == 0); }
	PCSX2_FORCE_INLINE bool IsUsingAs() const { return (A != B && C == 0); }

	PCSX2_FORCE_INLINE bool IsBlack() const { return ((C == 2 && FIX == 0) || (A == 2 && A == B)) && D == 2; }
GS_REG_END2

GS_DEFINE_REG64(GIFReg, BITBLTBUF)
	u32 SBP   : 14;
	u32 PAD_1 :  2;
	u32 SBW   :  6;
	u32 PAD_2 :  2;
	u32 SPSM  :  6;
	u32 PAD_3 :  2;
	u32 DBP   : 14;
	u32 PAD_4 :  2;
	u32 DBW   :  6;
	u32 PAD_5 :  2;
	u32 DPSM  :  6;
	u32 PAD_6 :  2;
GS_REG_END

GS_DEFINE_REG64(GIFReg, CLAMP)
union
{
	struct
	{
		u32 WMS   :  2;
		u32 WMT   :  2;
		u32 MINU  : 10;
		u32 MAXU  : 10;
		u32 PAD_1 :  8;
		u32 PAD_2 :  2;
		u32 MAXV  : 10;
		u32 PAD_3 : 20;
	};

	struct
	{
		u64 PAD_4 : 24;
		u64 MINV  : 10;
		u64 PAD_5 : 30;
	};
};
GS_REG_END

GS_DEFINE_REG64(GIFReg, COLCLAMP)
	u32 CLAMP :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, DIMX)
	s32   DM00 : 3;
	s32 PAD_00 : 1;
	s32   DM01 : 3;
	s32 PAD_01 : 1;
	s32   DM02 : 3;
	s32 PAD_02 : 1;
	s32   DM03 : 3;
	s32 PAD_03 : 1;
	s32   DM10 : 3;
	s32 PAD_10 : 1;
	s32   DM11 : 3;
	s32 PAD_11 : 1;
	s32   DM12 : 3;
	s32 PAD_12 : 1;
	s32   DM13 : 3;
	s32 PAD_13 : 1;
	s32   DM20 : 3;
	s32 PAD_20 : 1;
	s32   DM21 : 3;
	s32 PAD_21 : 1;
	s32   DM22 : 3;
	s32 PAD_22 : 1;
	s32   DM23 : 3;
	s32 PAD_23 : 1;
	s32   DM30 : 3;
	s32 PAD_30 : 1;
	s32   DM31 : 3;
	s32 PAD_31 : 1;
	s32   DM32 : 3;
	s32 PAD_32 : 1;
	s32   DM33 : 3;
	s32 PAD_33 : 1;
GS_REG_END

GS_DEFINE_REG64(GIFReg, DTHE)
	u32 DTHE  :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, FBA)
	u32 FBA   :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, FINISH)
	u32 PAD_1[2];
GS_REG_END

GS_DEFINE_REG64(GIFReg, FOG)
	u8 PAD_1[7];
	u8 F;
GS_REG_END

GS_DEFINE_REG64(GIFReg, FOGCOL)
	u8 FCR;
	u8 FCG;
	u8 FCB;
	u8 PAD_1[5];
GS_REG_END

GS_DEFINE_REG64(GIFReg, FRAME)
	u32 FBP   : 9;
	u32 PAD_1 : 7;
	u32 FBW   : 6;
	u32 PAD_2 : 2;
	u32 PSM   : 6;
	u32 PAD_3 : 2;
	u32 FBMSK;
GS_REG_END2
	u32 Block() const { return static_cast<u32>(FBP) << 5U; }
GS_REG_END2

GS_DEFINE_REG64(GIFReg, HWREG)
	u32 DATA_LOWER;
	u32 DATA_UPPER;
GS_REG_END

GS_DEFINE_REG64(GIFReg, LABEL)
	u32 ID;
	u32 IDMSK;
GS_REG_END

GS_DEFINE_REG64(GIFReg, MIPTBP1)
	u64 TBP1 : 14;
	u64 TBW1 :  6;
	u64 TBP2 : 14;
	u64 TBW2 :  6;
	u64 TBP3 : 14;
	u64 TBW3 :  6;
	u64 PAD0 :  4;
GS_REG_END

GS_DEFINE_REG64(GIFReg, MIPTBP2)
	u64 TBP4 : 14;
	u64 TBW4 :  6;
	u64 TBP5 : 14;
	u64 TBW5 :  6;
	u64 TBP6 : 14;
	u64 TBW6 :  6;
	u64 PAD0 :  4;
GS_REG_END

GS_DEFINE_REG64(GIFReg, NOP)
	u32 PAD0[2];
GS_REG_END

GS_DEFINE_REG64(GIFReg, PABE)
	u32 PABE  :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, PRIM)
	u32 PRIM  :  3;
	u32 IIP   :  1;
	u32 TME   :  1;
	u32 FGE   :  1;
	u32 ABE   :  1;
	u32 AA1   :  1;
	u32 FST   :  1;
	u32 CTXT  :  1;
	u32 FIX   :  1;
	u32 PAD_1 : 21;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, PRMODE)
	u32 PAD_PRIM :  3;
	u32 IIP   :  1;
	u32 TME   :  1;
	u32 FGE   :  1;
	u32 ABE   :  1;
	u32 AA1   :  1;
	u32 FST   :  1;
	u32 CTXT  :  1;
	u32 FIX   :  1;
	u32 PAD_2 : 21;
	u32 PAD_3 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, PRMODECONT)
	u32 AC    :  1;
	u32 PAD_1 : 31;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, RGBAQ)
	u8 R;
	u8 G;
	u8 B;
	u8 A;
	float Q;
GS_REG_END

GS_DEFINE_REG64(GIFReg, SCANMSK)
	u32 MSK   :  2;
	u32 PAD_1 : 30;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, SCISSOR)
	u32 SCAX0 : 11;
	u32 PAD_1 :  5;
	u32 SCAX1 : 11;
	u32 PAD_2 :  5;
	u32 SCAY0 : 11;
	u32 PAD_3 :  5;
	u32 SCAY1 : 11;
	u32 PAD_4 :  5;
GS_REG_END

GS_DEFINE_REG64(GIFReg, SIGNAL)
	u32 ID;
	u32 IDMSK;
GS_REG_END

GS_DEFINE_REG64(GIFReg, ST)
	float S;
	float T;
GS_REG_END

GS_DEFINE_REG64(GIFReg, TEST)
	u32 ATE   :  1;
	u32 ATST  :  3;
	u32 AREF  :  8;
	u32 AFAIL :  2;
	u32 DATE  :  1;
	u32 DATM  :  1;
	u32 ZTE   :  1;
	u32 ZTST  :  2;
	u32 PAD_1 : 13;
	u32 PAD_2 : 32;
GS_REG_END2
	// FB Only when not 32bit Framebuffer
	PCSX2_FORCE_INLINE u32 GetAFAIL(u32 fpsm) const
	{
		switch (static_cast<GS_AFAIL>(AFAIL))
		{
			case AFAIL_RGB_ONLY:
			{
				if ((fpsm & 0xFU) != 0)
				{
					return static_cast<u32>(AFAIL_FB_ONLY);
				}
				return AFAIL;
			}
			default:
			{
				return AFAIL;
			}
		}
	}
GS_REG_END2

GS_DEFINE_REG64(GIFReg, TEX0)
union
{
	struct
	{
		u32 TBP0  : 14;
		u32 TBW   :  6;
		u32 PSM   :  6;
		u32 TW    :  4;
		u32 PAD_1 :  2;
		u32 PAD_2 :  2;
		u32 TCC   :  1;
		u32 TFX   :  2;
		u32 CBP   : 14;
		u32 CPSM  :  4;
		u32 CSM   :  1;
		u32 CSA   :  5;
		u32 CLD   :  3;
	};

	struct
	{
		u64 PAD_3 : 30;
		u64 TH    :  4;
		u64 PAD_4 : 30;
	};
};
GS_REG_END2
	PCSX2_FORCE_INLINE bool IsRepeating() const
	{
		// This is actually "does the texture span more than one page".
		const bool repeating = (static_cast<u32>(TBW) << 6U) < (1U << static_cast<u32>(TW));
		if (TBW >= 2)
		{
			return repeating;
		}
		switch (static_cast<GS_PSM>(PSM))
		{
			case PSMT8:
			{
				return TW > 7 || TH > 6;
			}
			case PSMT4:
			{
				return TW > 7 || TH > 7;
			}
			default:
			{
				return repeating;
			}
		}
	}

	struct MemoryLayout
	{
		u32 block_pointer = 0;
		u32 buffer_width = 0;
		u32 pixel_storage = 0;
	};

	PCSX2_FORCE_INLINE static GIFRegTEX0 Create(const MemoryLayout layout)
	{
		GIFRegTEX0 ret = {};
		ret.TBP0 = layout.block_pointer;
		ret.TBW = layout.buffer_width;
		ret.PSM = layout.pixel_storage;
		return ret;
	}
GS_REG_END2

GS_DEFINE_REG64(GIFReg, TEX1)
	u32 LCM   :  1;
	u32 PAD_1 :  1;
	u32 MXL   :  3;
	u32 MMAG  :  1;
	u32 MMIN  :  3;
	u32 MTBA  :  1;
	u32 PAD_2 :  9;
	u32 L     :  2;
	u32 PAD_3 : 11;
	s32  K    : 12; // 1:7:4
	u32 PAD_4 : 20;
GS_REG_END2
	bool IsMinLinear() const { return (MMIN == 1) || ((static_cast<u32>(MMIN) & 4U) != 0); }
	bool IsMagLinear() const { return MMAG; }
GS_REG_END2

GS_DEFINE_REG64(GIFReg, TEX2)
	u32 PAD_1 : 20;
	u32 PSM   :  6;
	u32 PAD_2 :  6;
	u32 PAD_3 :  5;
	u32 CBP   : 14;
	u32 CPSM  :  4;
	u32 CSM   :  1;
	u32 CSA   :  5;
	u32 CLD   :  3;
GS_REG_END

GS_DEFINE_REG64(GIFReg, TEXA)
	u8 TA0;
	u8 PAD_1 : 7;
	u8 AEM   : 1;
	u16 PAD_2;
	u8 TA1   : 8;
	u8 PAD_3[3];
GS_REG_END

GS_DEFINE_REG64(GIFReg, TEXCLUT)
	u32 CBW   :  6;
	u32 COU   :  6;
	u32 COV   : 10;
	u32 PAD_1 : 10;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, TEXFLUSH)
	u32 PAD_1 : 32;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, TRXDIR)
	u32 XDIR  :  2;
	u32 PAD_1 : 30;
	u32 PAD_2 : 32;
GS_REG_END

GS_DEFINE_REG64(GIFReg, TRXPOS)
	u32 SSAX  : 11;
	u32 PAD_1 :  5;
	u32 SSAY  : 11;
	u32 PAD_2 :  5;
	u32 DSAX  : 11;
	u32 PAD_3 :  5;
	u32 DSAY  : 11;
	u32 DIRY  :  1;
	u32 DIRX  :  1;
	u32 PAD_4 :  3;
GS_REG_END

GS_DEFINE_REG64(GIFReg, TRXREG)
	u32 RRW   : 12;
	u32 PAD_1 : 20;
	u32 RRH   : 12;
	u32 PAD_2 : 20;
GS_REG_END

// GSState::GIFPackedRegHandlerUV and GSState::GIFRegHandlerUV will make sure that the PAD_1/PAD_2 bits are set to zero

GS_DEFINE_REG64(GIFReg, UV)
	u16 U;
	// u32 _PAD1 : 2;
	u16 V;
	// u32 _PAD2 : 2;
	u32 PAD_3;
GS_REG_END

// GSState::GIFRegHandlerXYOFFSET will make sure that the _PAD1/2 bits are set to zero

GS_DEFINE_REG64(GIFReg, XYOFFSET)
	u32 OFX; // : 16; u32 _PAD1 : 16;
	u32 OFY; // : 16; u32 _PAD2 : 16;
GS_REG_END

GS_DEFINE_REG64(GIFReg, XYZ)
	u16 X;
	u16 Y;
	u32 Z;
GS_REG_END

GS_DEFINE_REG64(GIFReg, XYZF)
	u16 X;
	u16 Y;
	u32 Z : 24;
	u32 F :  8;
GS_REG_END

GS_DEFINE_REG64(GIFReg, ZBUF)
	u32 ZBP   :  9;
	u32 PAD_1 : 15;
	// u32 PSM   :  4;
	// u32 _PAD2 :  4;
	u32 PSM   :  6;
	u32 PAD_2 :  2;
	u32 ZMSK  :  1;
	u32 PAD_3 : 31;
GS_REG_END2
	u32 Block() const { return static_cast<u32>(ZBP) << 5U; }
GS_REG_END2

union GIFReg
{
	u64 U64;
	u32 U32[2];
	GIFRegALPHA      ALPHA;
	GIFRegBITBLTBUF  BITBLTBUF;
	GIFRegCLAMP      CLAMP;
	GIFRegCOLCLAMP   COLCLAMP;
	GIFRegDIMX       DIMX;
	GIFRegDTHE       DTHE;
	GIFRegFBA        FBA;
	GIFRegFINISH     FINISH;
	GIFRegFOG        FOG;
	GIFRegFOGCOL     FOGCOL;
	GIFRegFRAME      FRAME;
	GIFRegHWREG      HWREG;
	GIFRegLABEL      LABEL;
	GIFRegMIPTBP1    MIPTBP1;
	GIFRegMIPTBP2    MIPTBP2;
	GIFRegNOP        NOP;
	GIFRegPABE       PABE;
	GIFRegPRIM       PRIM;
	GIFRegPRMODE     PRMODE;
	GIFRegPRMODECONT PRMODECONT;
	GIFRegRGBAQ      RGBAQ;
	GIFRegSCANMSK    SCANMSK;
	GIFRegSCISSOR    SCISSOR;
	GIFRegSIGNAL     SIGNAL;
	GIFRegST         ST;
	GIFRegTEST       TEST;
	GIFRegTEX0       TEX0;
	GIFRegTEX1       TEX1;
	GIFRegTEX2       TEX2;
	GIFRegTEXA       TEXA;
	GIFRegTEXCLUT    TEXCLUT;
	GIFRegTEXFLUSH   TEXFLUSH;
	GIFRegTRXDIR     TRXDIR;
	GIFRegTRXPOS     TRXPOS;
	GIFRegTRXREG     TRXREG;
	GIFRegUV         UV;
	GIFRegXYOFFSET   XYOFFSET;
	GIFRegXYZ        XYZ;
	GIFRegXYZF       XYZF;
	GIFRegZBUF       ZBUF;
GS_REG_SET_END

// GIFPacked

GS_DEFINE_REG128(GIFPacked, PRIM)
	u32 PRIM  : 11;
	u32 PAD_1 : 21;
	u32 PAD_2[3];
GS_REG_END

GS_DEFINE_REG128(GIFPacked, RGBA)
	u8 R;
	u8 PAD_1[3];
	u8 G;
	u8 PAD_2[3];
	u8 B;
	u8 PAD_3[3];
	u8 A;
	u8 PAD_4[3];
GS_REG_END

GS_DEFINE_REG128(GIFPacked, STQ)
	float S;
	float T;
	float Q;
	u32 PAD_1 : 32;
GS_REG_END

GS_DEFINE_REG128(GIFPacked, UV)
	u32 U     : 14;
	u32 PAD_1 : 18;
	u32 V     : 14;
	u32 PAD_2 : 18;
	u32 PAD_3 : 32;
	u32 PAD_4 : 32;
GS_REG_END

GS_DEFINE_REG128(GIFPacked, XYZF2)
	u16 X;
	u16 PAD_1;
	u16 Y;
	u16 PAD_2;
	u32 PAD_3 :  4;
	u32 Z     : 24;
	u32 PAD_4 :  4;
	u32 PAD_5 :  4;
	u32 F     :  8;
	u32 PAD_6 :  3;
	u32 ADC   :  1;
	u32 PAD_7 : 16;
GS_REG_END2
u32 Skip() const { return U32[3] & 0x8000U; }
GS_REG_END2

GS_DEFINE_REG128(GIFPacked, XYZ2)
	u16 X;
	u16 PAD_1;
	u16 Y;
	u16 PAD_2;
	u32 Z;
	u32 PAD_3 : 15;
	u32 ADC   :  1;
	u32 PAD_4 : 16;
GS_REG_END2
	u32 Skip() const { return U32[3] & 0x8000U; }
GS_REG_END2

GS_DEFINE_REG128(GIFPacked, FOG)
	u32 PAD_1;
	u32 PAD_2;
	u32 PAD_3;
	u32 PAD_4 :  4;
	u32 F     :  8;
	u32 PAD_5 : 20;
GS_REG_END

GS_DEFINE_REG128(GIFPacked, A_D)
	u64 DATA;
	u8 ADDR : 8; // enum GIF_A_D_REG
	u8 PAD_1[3 + 4];
GS_REG_END

GS_DEFINE_REG128(GIFPacked, NOP)
	u32 PAD_1;
	u32 PAD_2;
	u32 PAD_3;
	u32 PAD_4;
GS_REG_END

union GIFPackedReg
{
	u64 U64[2];
	u32 U32[4];
	GIFReg          r;
	GIFPackedPRIM   PRIM;
	GIFPackedRGBA   RGBA;
	GIFPackedSTQ    STQ;
	GIFPackedUV     UV;
	GIFPackedXYZF2  XYZF2;
	GIFPackedXYZ2   XYZ2;
	GIFPackedFOG    FOG;
	GIFPackedA_D    A_D;
	GIFPackedNOP    NOP;
GS_REG_SET_END

struct alignas(32) GIFPath
{
	GIFTag tag;
	u32 nloop;
	u32 nreg;
	u32 reg;
	u32 type;
	GSVector4i regs;

	enum : u8
	{
		TYPE_UNKNOWN,
		TYPE_ADONLY,
		TYPE_STQRGBAXYZF2,
		TYPE_STQRGBAXYZ2
	};

	PCSX2_FORCE_INLINE void SetTag(const void* mem)
	{
		const GIFTag* RESTRICT src = static_cast<const GIFTag*>(mem);

		// the compiler has a hard time not reloading every time a field of src is accessed

		const u32 a = src->U32[0];
		const u32 b = src->U32[1];

		tag.U32[0] = a;
		tag.U32[1] = b;

		nloop = a & 0x7fffU;

		if (nloop == 0)
		{
			return;
		}

		const GSVector4i v = GSVector4i::loadl(&src->REGS); // REGS not stored to tag.REGS, only into this->regs, restored before saving the state though

		nreg = (b & 0xf0000000U) ? (b >> 28U) : 16U; // src->NREG
		regs = v.upl8(v >> 4) & GSVector4i::x0f(static_cast<int>(nreg));
		reg = 0;

		type = TYPE_UNKNOWN;

		switch (static_cast<GIF_FLG>(tag.FLG))
		{
			case GIF_FLG_PACKED:
			{
				break;
			}
			default:
			{
				return;
			}
		}

		if (static_cast<u32>(regs.eq8(GSVector4i(0x0e0e0e0e)).mask()) == (1U << nreg) - 1U)
		{
			type = TYPE_ADONLY;
			return;
		}

		switch (nreg)
		{
			case 3:
			{
				// many games, TODO: formats mixed with NOPs (xeno2: 040f010f02, 04010f020f, mgs3: 04010f0f02, 0401020f0f, 04010f020f)
				switch (regs.U32[0])
				{
					case 0x00040102U:
					{
						type = TYPE_STQRGBAXYZF2;
						break;
					}
					case 0x00050102U:
					{
						// GoW (has other crazy formats, like ...030503050103)
						type = TYPE_STQRGBAXYZ2;
						break;
					}
					default:
					{
						break;
					}
				}
				// TODO: common types with UV instead
				break;
			}
			case 9:
			{
				// Keep the remaining loop count representable in a saved GIF tag.
				if (nloop > 0x7fffu / 3u || regs.U32[0] != 0x02040102U)
				{
					break;
				}
				if (regs.U32[1] != 0x01020401U)
				{
					break;
				}
				if (regs.U32[2] != 0x00000004U)
				{
					break;
				}
				type = TYPE_STQRGBAXYZF2;
				nreg = 3;
				nloop *= 3U;
				break;
			}
			case 12:
			{
				// Four repeated triplets must also fit in the 15-bit count.
				if (nloop > 0x7fffu / 4u || regs.U32[0] != 0x02040102U)
				{
					break;
				}
				if (regs.U32[1] != 0x01020401U)
				{
					break;
				}
				if (regs.U32[2] != 0x04010204U)
				{
					break;
				}
				type = TYPE_STQRGBAXYZF2;
				nreg = 3;
				nloop *= 4U;
				break;
			}
			case 1:
			case 2:
			case 4:
			case 5:
			case 6:
			case 7:
			case 8:
			case 10:
			case 11:
			case 13:
			case 14:
			case 15:
			case 16:
			{
				break;
			}
			default:
			{
				ASSUME(0);
				break;
			}
		}
	}

	PCSX2_FORCE_INLINE u8 GetReg() const
	{
		return regs.U8[reg];
	}

	PCSX2_FORCE_INLINE u8 GetReg(u32 index) const
	{
		return regs.U8[index];
	}

	PCSX2_FORCE_INLINE bool StepReg()
	{
		if (++reg == nreg)
		{
			reg = 0;

			if (--nloop == 0)
			{
				return false;
			}
		}

		return true;
	}
};

struct GSPrivRegSet
{
	union
	{
		struct
		{
			GSRegPMODE  PMODE;
			u64         _pad1;
			GSRegSMODE1 SMODE1;
			u64         _pad2;
			GSRegSMODE2 SMODE2;
			u64         _pad3;
			GSRegSRFSH  SRFSH;
			u64         _pad4;
			GSRegSYNCH1 SYNCH1;
			u64         _pad5;
			GSRegSYNCH2 SYNCH2;
			u64         _pad6;
			GSRegSYNCV  SYNCV;
			u64         _pad7;
			struct
			{
				GSRegDISPFB  DISPFB;
				u64          _pad1;
				GSRegDISPLAY DISPLAY;
				u64          _pad2;
			} DISP[2];
			GSRegEXTBUF   EXTBUF;
			u64           _pad8;
			GSRegEXTDATA  EXTDATA;
			u64           _pad9;
			GSRegEXTWRITE EXTWRITE;
			u64           _pad10;
			GSRegBGCOLOR  BGCOLOR;
			u64           _pad11;
		};

		u8 _pad12[0x1000];
	};

	union
	{
		struct
		{
			GSRegCSR      CSR;
			u64           _pad13;
			GSRegIMR      IMR;
			u64           _pad14;
			u64           _unk1[4];
			GSRegBUSDIR   BUSDIR;
			u64           _pad15;
			u64           _unk2[6];
			GSRegSIGLBLID SIGLBLID;
			u64           _pad16;
		};

		u8 _pad17[0x1000];
	};

	bool Has480pTiming() const
	{
		return SMODE1.CMOD == 0 && SMODE1.LC == 32 && SYNCV.VDP == 480;
	}

	bool Has480pScanout() const
	{
		return Has480pTiming() && !SMODE2.INT && (PMODE.EN1 || PMODE.EN2);
	}

	bool HasFullHeight480pScanout() const
	{
		// Check both active circuits before host scaling or deinterlacing.
		// A repeated 240-line image or a fitted PAL frame is not full height.
		const auto full = [](const GSRegDISPLAY& display) {
			return display.MAGV == 0 && display.DH == 479;
		};
		return Has480pScanout() && (!PMODE.EN1 || full(DISP[0].DISPLAY)) && (!PMODE.EN2 || full(DISP[1].DISPLAY));
	}
};

#pragma pack(pop)

