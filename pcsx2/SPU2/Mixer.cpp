// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "GS/GSVector.h"
#include "Host/AudioStream.h"
#include "SPU2/Debug.h"
#include "SPU2/defs.h"
#include "SPU2/spu2.h"
#include "SPU2/interpolate_table.h"

#include "common/Assertions.h"

// LOOP/END sets the ENDX bit and sets NAX to LSA, and the voice is muted if LOOP is not set
// LOOP seems to only have any effect on the block with LOOP/END set, where it prevents muting the voice
// (the documented requirement that every block in a loop has the LOOP bit set is nonsense according to tests)
// LOOP/START sets LSA to NAX unless LSA was written manually since sound generation started
// (see LoopMode, the method by which this is achieved on the real SPU2 is unknown)
#define XAFLAG_LOOP_END (1ul << 0)
#define XAFLAG_LOOP (1ul << 1)
#define XAFLAG_LOOP_START (1ul << 2)

#if MULTI_ISA_COMPILE_ONCE
// decoded pcm data, used to cache the decoded data so that it needn't be decoded
// multiple times.  Cache chunks are decoded when the mixer requests the blocks, and
// invalided when DMA transfers and memory writes are performed.
PcmCacheEntry pcm_cache_data[pcm_BlockCount];
bool pcm_cache_valid[pcm_BlockCount];
alignas(64) s16 pcm_voice_samples[2][V_Core::NumVoices][pcm_DecodedSamplesPerBlock];

int g_counter_cache_hits = 0;
int g_counter_cache_misses = 0;
int g_counter_cache_ignores = 0;
#endif

MULTI_ISA_UNSHARED_START

static const s32 tbl_XA_Factor[16][2] =
	{
		{0, 0},
		{60, 0},
		{115, -52},
		{98, -55},
		{122, -60}};

static void PCSX2_FORCE_INLINE XA_decode_block(s16* buffer, const s16* block, s32& prev1, s32& prev2)
{
	const s32 header = *block;
	const s32 shift = (header & 0xF) + 16;
	const int id = header >> 4 & 0xF;
	if (id > 4 && SPU2::MsgToConsole())
		SPU2::ConLog("* SPU2: Unknown ADPCM coefficients table id %d\n", id);
	const s32 pred1 = tbl_XA_Factor[id][0];
	const s32 pred2 = tbl_XA_Factor[id][1];

	const s8* blockbytes = (s8*)&block[1];
	const s8* blockend = &blockbytes[13];

	for (; blockbytes <= blockend; ++blockbytes)
	{
		s32 data = ((*blockbytes) << 28) & 0xF0000000;
		s32 pcm = (data >> shift) + (((pred1 * prev1) + (pred2 * prev2) + 32) >> 6);

		pcm = std::clamp<s32>(pcm, -0x8000, 0x7fff);
		*(buffer++) = pcm;

		data = ((*blockbytes) << 24) & 0xF0000000;
		s32 pcm2 = (data >> shift) + (((pred1 * pcm) + (pred2 * prev1) + 32) >> 6);

		pcm2 = std::clamp<s32>(pcm2, -0x8000, 0x7fff);
		*(buffer++) = pcm2;

		prev2 = pcm;
		prev1 = pcm2;
	}
}

// Both cores observe every voice read. IRQ acknowledgement and address writes
// cannot occur inside a mixer tick, so resolve the two comparators once.
struct VoiceIrqs
{
	u32 first;
	u32 second;

	PCSX2_FORCE_INLINE void Check(u32 address) const
	{
		if (address == first) [[unlikely]]
		{
			SetIrqCall(0);
		}
		if (address == second) [[unlikely]]
		{
			SetIrqCall(1);
		}
	}

	PCSX2_FORCE_INLINE void Advance(V_Voice& voice) const
	{
		Check(voice.NextA);
		voice.NextA = (voice.NextA + 1) & 0xFFFFF;
	}
};

static PCSX2_FORCE_INLINE void DecodeVoiceBlock(V_Voice& vc, s16* samples)
{
	// Another voice can decode the same address with different predictors.
	vc.SBuffer = samples;
	const u32 address = vc.NextA & 0xFFFF8;
	if (address < SPU2_DYN_MEMLINE)
	{
		if (IsDevBuild)
		{
			g_counter_cache_ignores++;
		}
		XA_decode_block(samples, GetMemPtr(address), vc.Prev1, vc.Prev2);
		return;
	}

	const u32 index = address / pcm_WordsPerBlock;
	PcmCacheEntry& block = pcm_cache_data[index];
	if (pcm_cache_valid[index] && vc.Prev1 == block.Prev1 && vc.Prev2 == block.Prev2)
	{
		std::copy_n(block.Sampledata, pcm_DecodedSamplesPerBlock, samples);
		vc.Prev1 = samples[pcm_DecodedSamplesPerBlock - 1];
		vc.Prev2 = samples[pcm_DecodedSamplesPerBlock - 2];
		if (IsDevBuild)
		{
			g_counter_cache_hits++;
		}
		return;
	}

	if (IsDevBuild)
	{
		g_counter_cache_misses++;
	}
	block.Prev1 = vc.Prev1;
	block.Prev2 = vc.Prev2;
	XA_decode_block(samples, GetMemPtr(address), vc.Prev1, vc.Prev2);
	std::copy_n(samples, pcm_DecodedSamplesPerBlock, block.Sampledata);
	pcm_cache_valid[index] = true;
}

static PCSX2_FORCE_INLINE void GetNextDataBuffered(uint coreidx, uint voiceidx)
{
	V_Voice& vc(Cores[coreidx].Voices[voiceidx]);
	if (!vc.SBuffer)
	{
		DecodeVoiceBlock(vc, pcm_voice_samples[coreidx][voiceidx]);
	}

	// Get the sample index for NextA, we have to subtract 1 to ignore the loop header
	const int sampleIdx = (static_cast<int>(vc.NextA % pcm_WordsPerBlock) - 1) * 4;
	if (sampleIdx < 0) [[unlikely]]
	{
		// A restored block header has no samples preceding the first word.
		return;
	}
	const u32 write = vc.DecPosWrite % std::size(vc.DecodeFifo);
	// Normal writes advance in groups of four. Preserve wraparound for
	// restored voices with an unaligned FIFO position.
	if (write <= std::size(vc.DecodeFifo) - 4)
	{
		std::copy_n(vc.SBuffer + sampleIdx, 4, vc.DecodeFifo + write);
		return;
	}
	for (u32 i = 0; i < 4; i++)
	{
		vc.DecodeFifo[(write + i) % std::size(vc.DecodeFifo)] = vc.SBuffer[sampleIdx + i];
	}
}

/////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////
//                                                                                     //

static PCSX2_FORCE_INLINE s32 ApplyVolume(s32 data, s32 volume)
{
	return (volume * data) >> 15;
}

static PCSX2_FORCE_INLINE StereoOut32 ApplyVolume(const StereoOut32& data, const V_VolumeLR& volume)
{
	return StereoOut32(
		ApplyVolume(data.Left, volume.Left),
		ApplyVolume(data.Right, volume.Right));
}

static PCSX2_FORCE_INLINE StereoOut32 ApplyVolume(const StereoOut32& data, const V_VolumeSlideLR& volume)
{
	return StereoOut32(
		ApplyVolume(data.Left, volume.Left.Value),
		ApplyVolume(data.Right, volume.Right.Value));
}

static PCSX2_FORCE_INLINE void UpdateBlockHeader(V_Core& thiscore, uint voiceidx, VoiceIrqs irqs)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	irqs.Check(vc.NextA & 0xFFFF8);

	s16* memptr = GetMemPtr(vc.NextA & 0xFFFF8);
	vc.LoopFlags = *memptr >> 8; // grab loop flags from the upper byte.

	if ((vc.LoopFlags & XAFLAG_LOOP_START) && !vc.LoopMode)
	{
		vc.LoopStartA = vc.NextA & 0xFFFF8;
	}
}

static PCSX2_FORCE_INLINE void DecodeSamples(uint coreidx, uint voiceidx, VoiceIrqs irqs)
{
	V_Core& thiscore(Cores[coreidx]);
	V_Voice& vc(thiscore.Voices[voiceidx]);

	// Update the block header on every audio frame
	UpdateBlockHeader(thiscore, voiceidx, irqs);

	// When a voice is started at 0 pitch, NAX quickly advances to SSA + 5
	// So that would mean the decode buffer holds around 12 samples
	if (((int)(vc.DecPosWrite - vc.DecPosRead)) > 12)
	{
		// Sufficient data buffered
		return;
	}

	if (vc.ADSR.Phase > V_ADSR::PHASE_STOPPED)
	{
		GetNextDataBuffered(coreidx, voiceidx);
	}

	vc.DecPosWrite += 4;

	irqs.Advance(vc);
	if ((vc.NextA & 7) == 0)
	{
		if (vc.LoopFlags & XAFLAG_LOOP_END)
		{
			thiscore.Regs.ENDX |= (1 << voiceidx);
			vc.NextA = vc.LoopStartA;
			if (!(vc.LoopFlags & XAFLAG_LOOP))
			{
				vc.Stop();

				if (IsDevBuild)
				{
					if (SPU2::MsgVoiceOff())
						SPU2::ConLog("* SPU2: Voice Off by EndPoint: %d \n", voiceidx);
				}
			}
		}

		irqs.Advance(vc);
		vc.SBuffer = nullptr;
	}
}

static PCSX2_FORCE_INLINE void UpdatePitch(uint coreidx, uint voiceidx)
{
	V_Core& core = Cores[coreidx];
	V_Voice& voice = core.Voices[voiceidx];
	if (voice.Modulated && voiceidx != 0)
	{
		// Pitch is an unsigned 16-bit register. A positive sample can push
		// the product past INT32_MAX before the shift and saturation.
		const s64 factor = 32768LL + core.Voices[voiceidx - 1].OutX;
		const s64 pitch = (voice.Pitch * factor) >> 15;
		voice.SP += static_cast<s32>(std::clamp<s64>(pitch, 0, 0x3fff));
	}
	else
	{
		voice.SP += std::min<s32>(voice.Pitch, 0x3fff);
	}
}

static PCSX2_FORCE_INLINE void CalculateADSR(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	if (vc.ADSR.Phase == V_ADSR::PHASE_STOPPED)
	{
		vc.ADSR.Value = 0;
		return;
	}

	if (!vc.ADSR.Calculate(thiscore.Index | (voiceidx << 1)))
	{
		if (IsDevBuild)
		{
			if (SPU2::MsgVoiceOff())
				SPU2::ConLog("* SPU2: Voice Off by ADSR: %d \n", voiceidx);
		}
		vc.Stop();
	}

	pxAssume(vc.ADSR.Value >= 0); // ADSR should never be negative...
}

static PCSX2_FORCE_INLINE void ConsumeSamples(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	int consumed = vc.SP >> 12;
	vc.SP &= 0xfff;
	vc.DecPosRead += consumed;
}

static PCSX2_FORCE_INLINE s32 GetVoiceValues(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	const u32 phase = (vc.SP & 0x0ff0) >> 4;
	const u32 offset = vc.DecPosRead % std::size(vc.DecodeFifo);
	if (offset <= std::size(vc.DecodeFifo) - 4)
	{
		// Each tap must truncate before summing. The FIFO holds
		// sign-extended 16-bit decoded samples in 32-bit slots.
#if defined(ARCH_X86)
		const GSVector4i samples = GSVector4i::load<false>(vc.DecodeFifo + offset);
		// Pair each signed coefficient with zero to discard the sign
		// extension word in PMADDWD without packing the samples first.
		const GSVector4i coeff = GSVector4i::loadl(interpTable[phase].data()).u16to32();
		const GSVector4i taps = samples.madd(coeff).sra32<15>();
		const GSVector4i pairs = taps.hadd32(taps);
		return pairs.hadd32(pairs).I32[0];
#elif defined(ARCH_ARM64)
		const int32x4_t samples = vld1q_s32(vc.DecodeFifo + offset);
		const int16x4_t coeff = vld1_s16(interpTable[phase].data());
		return vaddvq_s32(vshrq_n_s32(vmulq_s32(samples, vmovl_s16(coeff)), 15));
#endif
	}

	// Last three FIFO positions straddle the circular boundary.
	s32 out = 0;
	out += (interpTable[phase][0] * vc.DecodeFifo[(vc.DecPosRead + 0) % 32]) >> 15;
	out += (interpTable[phase][1] * vc.DecodeFifo[(vc.DecPosRead + 1) % 32]) >> 15;
	out += (interpTable[phase][2] * vc.DecodeFifo[(vc.DecPosRead + 2) % 32]) >> 15;
	out += (interpTable[phase][3] * vc.DecodeFifo[(vc.DecPosRead + 3) % 32]) >> 15;

	return out;
}

// This is Dr. Hell's noise algorithm as implemented in pcsxr
// Supposedly this is 100% accurate
static PCSX2_FORCE_INLINE void UpdateNoise(V_Core& thiscore)
{
	static const uint8_t noise_add[64] = {
		1, 0, 0, 1, 0, 1, 1, 0,
		1, 0, 0, 1, 0, 1, 1, 0,
		1, 0, 0, 1, 0, 1, 1, 0,
		1, 0, 0, 1, 0, 1, 1, 0,
		0, 1, 1, 0, 1, 0, 0, 1,
		0, 1, 1, 0, 1, 0, 0, 1,
		0, 1, 1, 0, 1, 0, 0, 1,
		0, 1, 1, 0, 1, 0, 0, 1};

	static const uint16_t noise_freq_add[5] = {
		0, 84, 140, 180, 210};


	// The hardware clock is six bits, including after a state restore.
	const u32 clock = thiscore.NoiseClk & 0x3fu;
	const u32 level = 0x80000000u >> (clock >> 2);

	thiscore.NoiseCnt += 0x10000;

	thiscore.NoiseCnt += noise_freq_add[thiscore.NoiseClk & 3];
	if ((thiscore.NoiseCnt & 0xffff) >= noise_freq_add[4])
	{
		thiscore.NoiseCnt += 0x10000;
		thiscore.NoiseCnt -= noise_freq_add[thiscore.NoiseClk & 3];
	}

	if (thiscore.NoiseCnt >= level)
	{
		// A clock change can leave many periods in the accumulator.
		// The period is always a power of two and advances the LFSR once.
		thiscore.NoiseCnt &= level - 1u;

		thiscore.NoiseOut = (thiscore.NoiseOut << 1) | noise_add[(thiscore.NoiseOut >> 10) & 63];
	}
}

static PCSX2_FORCE_INLINE s32 GetNoiseValues(V_Core& thiscore)
{
	return (s16)thiscore.NoiseOut;
}

/////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////
//                                                                                     //

// writes a signed value to the SPU2 ram
// Performs no cache invalidation -- use only for dynamic memory ranges
// of the SPU2 (between 0x0000 and SPU2_DYN_MEMLINE)
static PCSX2_FORCE_INLINE void spu2M_WriteFast(u32 addr, s16 value)
{
	// Fixes some of the oldest hangs in pcsx2's history! :p
	for (int i = 0; i < 2; i++)
	{
		if (Cores[i].IRQEnable && Cores[i].IRQA == addr)
		{
			//printf("Core %d special write IRQ Called (IRQ passed). IRQA = %x\n",i,addr);
			SetIrqCall(i);
		}
	}
// throw an assertion if the memory range is invalid:
#ifndef DEBUG_FAST
	pxAssume(addr < SPU2_DYN_MEMLINE);
#endif
	*GetMemPtr(addr) = value;
}


static PCSX2_FORCE_INLINE void MixVoice(GSVector4i& dest, uint coreidx, uint voiceidx, VoiceIrqs irqs)
{
	V_Core& thiscore(Cores[coreidx]);
	V_Voice& vc(thiscore.Voices[voiceidx]);

	// Skip both out-of-line slide calls for fixed-volume voices.
	if (vc.Volume.Left.Enable | vc.Volume.Right.Enable)
	{
		vc.Volume.Update();
	}

	DecodeSamples(coreidx, voiceidx, irqs);

	s32 Value = 0;

	if (vc.ADSR.Phase > V_ADSR::PHASE_STOPPED)
	{
		if (vc.Noise)
			Value = GetNoiseValues(thiscore);
		else
			Value = GetVoiceValues(thiscore, voiceidx);

		// Update and Apply ADSR  (applies to normal and noise sources)

		CalculateADSR(thiscore, voiceidx);
		Value = ApplyVolume(Value, vc.ADSR.Value);
		vc.OutX = Value;

		if (IsDevBuild)
			DebugCores[coreidx].Voices[voiceidx].displayPeak = std::max(DebugCores[coreidx].Voices[voiceidx].displayPeak, (s32)vc.OutX);

		// Stopped voices still decode and advance for IRQ timing, but
		// their zero contribution needs no gate loads or accumulation.
		const StereoOut32 voiceOut = ApplyVolume(StereoOut32(Value, Value), vc.Volume);
		// The channel gates are laid out as dry L/R followed by wet L/R.
		static_assert(sizeof(V_VoiceGates) == sizeof(GSVector4i));
		const GSVector4i gates = GSVector4i::load<false>(&thiscore.VoiceGates[voiceidx]);
		const GSVector4i stereo(voiceOut.Left, voiceOut.Right);
		dest = dest.add32(stereo.xyxy() & gates);
	}

	// SPU2 Note: The spu2 continues to process voices for eternity, always, so we
	// have to run through all the motions of updating the voice regardless of it's
	// audible status.  Otherwise IRQs might not trigger and emulation might fail.

	UpdatePitch(coreidx, voiceidx);

	ConsumeSamples(thiscore, voiceidx);

	// Write-back of raw voice data (post ADSR applied)
	if (voiceidx == 1)
		spu2M_WriteFast(((0 == coreidx) ? 0x400 : 0xc00) + OutPos, Value);
	else if (voiceidx == 3)
		spu2M_WriteFast(((0 == coreidx) ? 0x600 : 0xe00) + OutPos, Value);
}

static PCSX2_FORCE_INLINE void MixCoreVoices(VoiceMixSet& dest, const uint coreidx, VoiceIrqs irqs)
{
	GSVector4i mix = GSVector4i::zero();
	for (uint voiceidx = 0; voiceidx < V_Core::NumVoices; ++voiceidx)
	{
		MixVoice(mix, coreidx, voiceidx, irqs);
	}
	dest.Dry = StereoOut32(mix.I32[0], mix.I32[1]);
	dest.Wet = StereoOut32(mix.I32[2], mix.I32[3]);
}

static PCSX2_FORCE_INLINE StereoOut32 MixCore(const uint coreidx, const VoiceMixSet& inVoices, const StereoOut32& Input, const StereoOut32& Ext)
{
	V_Core& thiscore(Cores[coreidx]);

	thiscore.MasterVol.Update();
	UpdateNoise(thiscore);

	// Saturate final result to standard 16 bit range.
	const VoiceMixSet Voices(clamp_mix(inVoices.Dry), clamp_mix(inVoices.Wet));

	// Write Mixed results To Output Area
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1000 : 0x1800) + OutPos, Voices.Dry.Left);
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1200 : 0x1A00) + OutPos, Voices.Dry.Right);
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1400 : 0x1C00) + OutPos, Voices.Wet.Left);
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1600 : 0x1E00) + OutPos, Voices.Wet.Right);

	// Write mixed results to logfile (if enabled)

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(thiscore.Index, CoreSrc_DryVoiceMix, Voices.Dry);
	WaveDump::WriteCore(thiscore.Index, CoreSrc_WetVoiceMix, Voices.Wet);
#endif

	// Mix in the Input data

	StereoOut32 TD(
		Input.Left & thiscore.DryGate.InpL,
		Input.Right & thiscore.DryGate.InpR);

	// Mix in the Voice data
	TD.Left += Voices.Dry.Left & thiscore.DryGate.SndL;
	TD.Right += Voices.Dry.Right & thiscore.DryGate.SndR;

	// Mix in the External (nothing/core0) data
	TD.Left += Ext.Left & thiscore.DryGate.ExtL;
	TD.Right += Ext.Right & thiscore.DryGate.ExtR;

	// ----------------------------------------------------------------------------
	//    Reverberation Effects Processing
	// ----------------------------------------------------------------------------
	// SPU2 has an FxEnable bit which seems to disable all reverb processing *and*
	// output, but does *not* disable the advancing buffers.  IRQs are not triggered
	// and reverb is rendered silent.
	//
	// Technically we should advance the buffers even when fx are disabled.  However
	// there are two things that make this very unlikely to matter:
	//
	//  1. Any SPU2 app wanting to avoid noise or pops needs to clear the reverb buffers
	//     when adjusting settings anyway; so the read/write positions in the reverb
	//     buffer after FxEnabled is set back to 1 doesn't really matter.
	//
	//  2. Writes to ESA (and possibly EEA) reset the buffer pointers to 0.
	//
	// On the other hand, updating the buffer is cheap and easy, so might as well. ;)

	StereoOut32 TW;

	// Mix Input, Voice, and External data:

	TW.Left = Input.Left & thiscore.WetGate.InpL;
	TW.Right = Input.Right & thiscore.WetGate.InpR;

	TW.Left += Voices.Wet.Left & thiscore.WetGate.SndL;
	TW.Right += Voices.Wet.Right & thiscore.WetGate.SndR;
	TW.Left += Ext.Left & thiscore.WetGate.ExtL;
	TW.Right += Ext.Right & thiscore.WetGate.ExtR;

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(thiscore.Index, CoreSrc_PreReverb, TW);
#endif

	StereoOut32 RV = thiscore.DoReverb(TW);

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(thiscore.Index, CoreSrc_PostReverb, RV);
#endif

	// Mix Dry + Wet
	// (master volume is applied later to the result of both outputs added together).
	return TD + ApplyVolume(RV, thiscore.FxVol);
}

void spu2Mix()
{
	// Note: Playmode 4 is SPDIF, which overrides other inputs.
	const StereoOut32 InputData[2] =
		{
			// SPDIF is on Core 0:
			// Fixme:
			// 1. We do not have an AC3 decoder for the bitstream.
			// 2. Games usually provide a normal ADMA stream as well and want to see it getting read!
			/*(PlayMode&4) ? StereoOut32::Empty : */ ApplyVolume(Cores[0].ReadInput(), Cores[0].InpVol),

			// CDDA is on Core 1:
			(PlayMode & 8) ? StereoOut32::Empty : ApplyVolume(Cores[1].ReadInput(), Cores[1].InpVol)};

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(0, CoreSrc_Input, InputData[0]);
	WaveDump::WriteCore(1, CoreSrc_Input, InputData[1]);
#endif

	// Todo: Replace me with memzero initializer!
	VoiceMixSet VoiceData[2];

	constexpr u32 disabled = 0x100000; // Outside the 20-bit sample address space.
	const VoiceIrqs irqs{Cores[0].IRQEnable ? Cores[0].IRQA : disabled,
		Cores[1].IRQEnable ? Cores[1].IRQA : disabled};
	MixCoreVoices(VoiceData[0], 0, irqs);
	MixCoreVoices(VoiceData[1], 1, irqs);

	StereoOut32 Ext(MixCore(0, VoiceData[0], InputData[0], StereoOut32::Empty));

	if ((PlayMode & 4) || (Cores[0].Mute != 0))
		Ext = StereoOut32::Empty;
	else
	{
		Ext = ApplyVolume(clamp_mix(Ext), Cores[0].MasterVol);
	}

	// Commit Core 0 output to ram before mixing Core 1:
	spu2M_WriteFast(0x800 + OutPos, Ext.Left);
	spu2M_WriteFast(0xA00 + OutPos, Ext.Right);

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(0, CoreSrc_External, Ext);
#endif

	Ext = ApplyVolume(Ext, Cores[1].ExtVol);
	StereoOut32 Out(MixCore(1, VoiceData[1], InputData[1], Ext));

	if (PlayMode & 8)
	{
		// Experimental CDDA support
		// The CDDA overrides all other mixer output.  It's a direct feed!

		Out = Cores[1].ReadInput_HiFi();
		//WaveLog::WriteCore( 1, "CDDA-32", OutL, OutR );
	}
	else
	{
		Out = ApplyVolume(clamp_mix(Out), Cores[1].MasterVol);
	}

#ifdef PCSX2_DEVBUILD
	// Log final output to wavefile.
	WaveDump::WriteCore(1, CoreSrc_External, Out);
#endif

	spu2Output(Out);

	// Update AutoDMA output positioning
	OutPos++;
	if (OutPos >= 0x200)
		OutPos = 0;

	if constexpr (IsDevBuild)
	{
		// used to throttle the output rate of cache stat reports
		static int p_cachestat_counter = 0;

		p_cachestat_counter++;
		if (p_cachestat_counter > (48000 * 10))
		{
			p_cachestat_counter = 0;
			if (SPU2::MsgCache())
			{
				SPU2::ConLog(" * SPU2 > CacheStats > Hits: %d  Misses: %d  Ignores: %d\n",
					g_counter_cache_hits,
					g_counter_cache_misses,
					g_counter_cache_ignores);
			}

			g_counter_cache_hits =
				g_counter_cache_misses =
					g_counter_cache_ignores = 0;
		}
	}
}

MULTI_ISA_UNSHARED_END
