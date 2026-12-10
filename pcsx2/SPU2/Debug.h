// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Config.h"

#include "SPU2/defs.h"

namespace SPU2
{
#ifdef PCSX2_DEVBUILD
	PCSX2_FORCE_INLINE static bool MsgToConsole()
	{
		return EmuConfig.SPU2.DebugEnabled;
	}

	PCSX2_FORCE_INLINE static bool MsgKeyOnOff() { return EmuConfig.SPU2.MsgKeyOnOff; }
	PCSX2_FORCE_INLINE static bool MsgVoiceOff() { return EmuConfig.SPU2.MsgVoiceOff; }
	PCSX2_FORCE_INLINE static bool MsgDMA() { return EmuConfig.SPU2.MsgDMA; }
	PCSX2_FORCE_INLINE static bool MsgAutoDMA() { return EmuConfig.SPU2.MsgAutoDMA; }
	PCSX2_FORCE_INLINE static bool MsgCache() { return EmuConfig.SPU2.MsgCache; }

	PCSX2_FORCE_INLINE static bool AccessLog() { return EmuConfig.SPU2.AccessLog; }
	PCSX2_FORCE_INLINE static bool DMALog() { return EmuConfig.SPU2.DMALog; }
	PCSX2_FORCE_INLINE static bool WaveLog() { return EmuConfig.SPU2.WaveLog; }

	PCSX2_FORCE_INLINE static bool CoresDump() { return EmuConfig.SPU2.CoresDump; }
	PCSX2_FORCE_INLINE static bool MemDump() { return EmuConfig.SPU2.MemDump; }
	PCSX2_FORCE_INLINE static bool RegDump() { return EmuConfig.SPU2.RegDump; }
	PCSX2_FORCE_INLINE static bool VisualDebug() { return EmuConfig.SPU2.VisualDebugEnabled; }

	extern void OpenFileLog();
	extern void CloseFileLog();
	extern void FileLog(const char* fmt, ...);
	extern void ConLog(const char* fmt, ...);

	extern void DoFullDump();

	extern void WriteRegLog(const char* action, u32 rmem, u16 value);

#else
	PCSX2_FORCE_INLINE static constexpr bool MsgToConsole() { return false; }

	PCSX2_FORCE_INLINE static constexpr bool MsgKeyOnOff() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool MsgVoiceOff() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool MsgDMA() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool MsgAutoDMA() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool MsgOverruns() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool MsgCache() { return false; }

	PCSX2_FORCE_INLINE static constexpr bool AccessLog() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool DMALog() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool WaveLog() { return false; }

	PCSX2_FORCE_INLINE static constexpr bool CoresDump() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool MemDump() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool RegDump() { return false; }
	PCSX2_FORCE_INLINE static constexpr bool VisualDebug() { return false; }

	PCSX2_FORCE_INLINE static void FileLog(const char* fmt, ...) {}
	PCSX2_FORCE_INLINE static void ConLog(const char* fmt, ...) {}
#endif
} // namespace SPU2

#ifdef PCSX2_DEVBUILD

namespace WaveDump
{
	enum CoreSourceType
	{
		// Core's input stream, usually pulled from ADMA streams.
		CoreSrc_Input = 0,

		// Output of the actual 24 input voices which have dry output enabled.
		CoreSrc_DryVoiceMix,

		// Output of the actual 24 input voices that have wet output enabled.
		CoreSrc_WetVoiceMix,

		// Wet mix including inputs and externals, prior to the application of reverb.
		CoreSrc_PreReverb,

		// Wet mix after reverb has turned it into a pile of garbly gook.
		CoreSrc_PostReverb,

		// Final output of the core.  For core 0, it's the feed into Core1.
		// For Core1, it's the feed into SndOut.
		CoreSrc_External,

		CoreSrc_Count
	};

	extern void Open();
	extern void Close();
	extern void WriteCore(uint coreidx, CoreSourceType src, s16 left, s16 right);
	extern void WriteCore(uint coreidx, CoreSourceType src, const StereoOut32& sample);
} // namespace WaveDump

using WaveDump::CoreSrc_DryVoiceMix;
using WaveDump::CoreSrc_External;
using WaveDump::CoreSrc_Input;
using WaveDump::CoreSrc_PostReverb;
using WaveDump::CoreSrc_PreReverb;
using WaveDump::CoreSrc_WetVoiceMix;

#endif
