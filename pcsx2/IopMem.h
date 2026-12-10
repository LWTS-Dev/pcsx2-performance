// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "MemoryTypes.h"

#include "common/MemoryInterface.h"

#include <string>

extern uptr* psxMemWLUT;
extern const uptr* psxMemRLUT;


// Obtains a writable pointer into the IOP's memory, with TLB address translation.
// If the address maps to read-only memory, NULL is returned.
// Hacky!  This should really never be used, ever, since it bypasses the iop's Hardware
// Register handler and SPU/DEV/USB maps.
template <typename T>
static PCSX2_FORCE_INLINE T* iopVirtMemW(u32 mem)
{
	const uptr base = psxMemWLUT[mem >> 16u];
	if (base == 0)
		return nullptr;
	return reinterpret_cast<T*>(base + (mem & 0xffffu));
}

// Obtains a read-safe pointer into the IOP's physical memory, with TLB address translation.
// Returns NULL if the address maps to an invalid/unmapped physical address.
//
// Hacky!  This should really never be used, since anything reading through the
// TLB should be using iopMemRead/Write instead for each individual access.  That ensures
// correct handling of page boundary crossings.
template <typename T>
static PCSX2_FORCE_INLINE const T* iopVirtMemR(u32 mem)
{
	mem &= 0x1fffffffu;
	const uptr base = psxMemRLUT[mem >> 16u];
	if (base == 0)
		return nullptr;
	return reinterpret_cast<const T*>(base + (mem & 0xffffu));
}

// Obtains a pointer to the IOP's physical mapping (bypasses the TLB)
static PCSX2_FORCE_INLINE u8* iopPhysMem(u32 addr)
{
	return &iopMem->Main[addr & (Ps2MemSize::ExposedIopRam - 1u)];
}

#define psxSs8(mem) iopMem->Sif[static_cast<u32>(mem) & 0x00ffu]
#define psxSs16(mem) (*reinterpret_cast<s16*>(&iopMem->Sif[static_cast<u32>(mem) & 0x00ffu]))
#define psxSs32(mem) (*reinterpret_cast<s32*>(&iopMem->Sif[static_cast<u32>(mem) & 0x00ffu]))
#define psxSu8(mem) (*reinterpret_cast<u8*>(&iopMem->Sif[static_cast<u32>(mem) & 0x00ffu]))
#define psxSu16(mem) (*reinterpret_cast<u16*>(&iopMem->Sif[static_cast<u32>(mem) & 0x00ffu]))
#define psxSu32(mem) (*reinterpret_cast<u32*>(&iopMem->Sif[static_cast<u32>(mem) & 0x00ffu]))

#define psxPs8(mem) iopMem->P[static_cast<u32>(mem) & 0xffffu]
#define psxPs16(mem) (*reinterpret_cast<s16*>(&iopMem->P[static_cast<u32>(mem) & 0xffffu]))
#define psxPs32(mem) (*reinterpret_cast<s32*>(&iopMem->P[static_cast<u32>(mem) & 0xffffu]))
#define psxPu8(mem) (*reinterpret_cast<u8*>(&iopMem->P[static_cast<u32>(mem) & 0xffffu]))
#define psxPu16(mem) (*reinterpret_cast<u16*>(&iopMem->P[static_cast<u32>(mem) & 0xffffu]))
#define psxPu32(mem) (*reinterpret_cast<u32*>(&iopMem->P[static_cast<u32>(mem) & 0xffffu]))

#define psxHs8(mem) iopHw[static_cast<u32>(mem) & 0xffffu]
#define psxHs16(mem) (*reinterpret_cast<s16*>(&iopHw[static_cast<u32>(mem) & 0xffffu]))
#define psxHs32(mem) (*reinterpret_cast<s32*>(&iopHw[static_cast<u32>(mem) & 0xffffu]))
#define psxHu8(mem) (*reinterpret_cast<u8*>(&iopHw[static_cast<u32>(mem) & 0xffffu]))
#define psxHu16(mem) (*reinterpret_cast<u16*>(&iopHw[static_cast<u32>(mem) & 0xffffu]))
#define psxHu32(mem) (*reinterpret_cast<u32*>(&iopHw[static_cast<u32>(mem) & 0xffffu]))

extern void iopMemAlloc();
extern void iopMemReset();
extern void iopMemRelease();

extern u8 iopMemRead8(u32 mem);
extern u16 iopMemRead16(u32 mem);
extern u32 iopMemRead32(u32 mem);
extern void iopMemWrite8(u32 mem, u8 value);
extern void iopMemWrite16(u32 mem, u16 value);
extern void iopMemWrite32(u32 mem, u32 value);

// NOTE: Does not call MMIO handlers.
extern int iopMemSafeCmpBytes(u32 mem, const void* src, u32 size);
extern bool iopMemSafeReadBytes(u32 mem, void* dst, u32 size);
extern bool iopMemSafeWriteBytes(u32 mem, const void* src, u32 size);

std::string iopMemReadString(u32 mem, int maxlen = 65536);

namespace IopMemory
{
	// Sif functions not made yet (will for future Iop improvements):
	extern mem8_t SifRead8(u32 iopaddr);
	extern mem16_t SifRead16(u32 iopaddr);
	extern mem32_t SifRead32(u32 iopaddr);

	extern void SifWrite8(u32 iopaddr, mem8_t data);
	extern void SifWrite16(u32 iopaddr, mem16_t data);
	extern void SifWrite32(u32 iopaddr, mem32_t data);

	extern mem8_t iopHwRead8_generic(u32 addr);
	extern mem16_t iopHwRead16_generic(u32 addr);
	extern mem32_t iopHwRead32_generic(u32 addr);
	extern void iopHwWrite8_generic(u32 addr, mem8_t val);
	extern void iopHwWrite16_generic(u32 addr, mem16_t val);
	extern void iopHwWrite32_generic(u32 addr, mem32_t val);


	extern mem8_t iopHwRead8_Page1(u32 iopaddr);
	extern mem8_t iopHwRead8_Page3(u32 iopaddr);
	extern mem8_t iopHwRead8_Page8(u32 iopaddr);
	extern mem16_t iopHwRead16_Page1(u32 iopaddr);
	extern mem16_t iopHwRead16_Page3(u32 iopaddr);
	extern mem16_t iopHwRead16_Page8(u32 iopaddr);
	extern mem32_t iopHwRead32_Page1(u32 iopaddr);
	extern mem32_t iopHwRead32_Page3(u32 iopaddr);
	extern mem32_t iopHwRead32_Page8(u32 iopaddr);

	extern void iopHwWrite8_Page1(u32 iopaddr, mem8_t data);
	extern void iopHwWrite8_Page3(u32 iopaddr, mem8_t data);
	extern void iopHwWrite8_Page8(u32 iopaddr, mem8_t data);
	extern void iopHwWrite16_Page1(u32 iopaddr, mem16_t data);
	extern void iopHwWrite16_Page3(u32 iopaddr, mem16_t data);
	extern void iopHwWrite16_Page8(u32 iopaddr, mem16_t data);
	extern void iopHwWrite32_Page1(u32 iopaddr, mem32_t data);
	extern void iopHwWrite32_Page3(u32 iopaddr, mem32_t data);
	extern void iopHwWrite32_Page8(u32 iopaddr, mem32_t data);
} // namespace IopMemory

class IOPMemoryInterface final : public MemoryInterface
{
public:
	u8 Read8(u32 address, bool* valid = nullptr) override;
	u16 Read16(u32 address, bool* valid = nullptr) override;
	u32 Read32(u32 address, bool* valid = nullptr) override;
	u64 Read64(u32 address, bool* valid = nullptr) override;
	u128 Read128(u32 address, bool* valid = nullptr) override;
	bool ReadBytes(u32 address, void* dest, u32 size) override;

	bool Write8(u32 address, u8 value) override;
	bool Write16(u32 address, u16 value) override;
	bool Write32(u32 address, u32 value) override;
	bool Write64(u32 address, u64 value) override;
	bool Write128(u32 address, u128 value) override;
	bool WriteBytes(u32 address, const void* src, u32 size) override;

	bool CompareBytes(u32 address, const void* src, u32 size) override;
};
