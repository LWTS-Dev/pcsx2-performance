// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "iR5900.h"
#include "iCore.h"

namespace R5900
{
	// Integer stores, including unaligned merges, can touch DMA control.
	// SQ can also feed VIF0 directly. Keep both COP2 passes in agreement.
	constexpr bool CanStartVU0Transfer(u32 opcode)
	{
		return (opcode >= 050 && opcode <= 056) || opcode == 037 || opcode == 071 || opcode == 077;
	}

	class AnalysisPass
	{
	public:
		AnalysisPass();
		virtual ~AnalysisPass();

		/// Runs the actual pass.
		virtual void Run(u32 start, u32 end, EEINST* inst_cache);

	protected:
		/// Takes a functor of bool(pc, EEINST*), returning false if iteration should stop.
		template <class F>
		void ForEachInstruction(u32 start, u32 end, EEINST* inst_cache, const F& func);

		/// Dumps the block to the console, calling the functor void(pc, EEINST*, std::string&) for each instruction.
		template <class F>
		void DumpAnnotatedBlock(u32 start, u32 end, EEINST* inst_cache, const F& func);
	};

	class COP2FlagHackPass final : public AnalysisPass
	{
	public:
		COP2FlagHackPass();
		~COP2FlagHackPass();

		void Run(u32 start, u32 end, EEINST* inst_cache) override;

	private:
		void DumpAnnotatedBlock(u32 start, u32 end, EEINST* inst_cache);

		void CommitStatusFlag();
		void CommitMACFlag();
		void TrackMacroFlags(EEINST* inst, bool sticky_required);
		void CommitAllFlags();

		EEINST* m_last_status_write = nullptr;
		EEINST* m_last_mac_write = nullptr;
	};

	class COP2MicroFinishPass final : public AnalysisPass
	{
	public:
		explicit COP2MicroFinishPass(bool interlocked);
		~COP2MicroFinishPass();

		void Run(u32 start, u32 end, EEINST* inst_cache) override;

	private:
		const bool m_interlocked;
	};
} // namespace R5900

void recBackpropBSC(u32 code, EEINST* prev, EEINST* pinst);
