// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "SymbolTreeLocation.h"

#include "DebugTools/DebugInterface.h"

#include <array>
#include <bit>

SymbolTreeLocation::SymbolTreeLocation() = default;

SymbolTreeLocation::SymbolTreeLocation(Type type_arg, u32 address_arg)
	: type(type_arg)
	, address(address_arg)
{
}

QString SymbolTreeLocation::toString(DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return QString("Reg %1").arg(address);
			return cpu.getRegisterName(0, static_cast<int>(address));
		case MEMORY:
			return QString::number(address, 16);
		default:
			return QString();
	}
}

SymbolTreeLocation SymbolTreeLocation::addOffset(u32 offset) const
{
	switch (type)
	{
		case REGISTER:
			if (offset != 0)
				return SymbolTreeLocation();
			return *this;
		case MEMORY:
			return SymbolTreeLocation(type, address + offset);
		default:
			return SymbolTreeLocation();
	}
}

u8 SymbolTreeLocation::read8(DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return 0;
			return std::bit_cast<std::array<u8, 16>>(cpu.getRegister(EECAT_GPR, static_cast<int>(address)))[0];
		case MEMORY:
			return cpu.Read8(address);
		default:
			return 0;
	}
}

u16 SymbolTreeLocation::read16(DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return 0;
			return std::bit_cast<std::array<u16, 8>>(cpu.getRegister(EECAT_GPR, static_cast<int>(address)))[0];
		case MEMORY:
			return cpu.Read16(address);
		default:
			return 0;
	}
}

u32 SymbolTreeLocation::read32(DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return 0;
			return std::bit_cast<std::array<u32, 4>>(cpu.getRegister(EECAT_GPR, static_cast<int>(address)))[0];
		case MEMORY:
			return cpu.Read32(address);
		default:
			return 0;
	}
}

u64 SymbolTreeLocation::read64(DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return 0;
			return std::bit_cast<std::array<u64, 2>>(cpu.getRegister(EECAT_GPR, static_cast<int>(address)))[0];
		case MEMORY:
			return cpu.Read64(address);
		default:
			return 0;
	}
}

u128 SymbolTreeLocation::read128(DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return u128::From32(0);
			return cpu.getRegister(EECAT_GPR, static_cast<int>(address));
		case MEMORY:
			return cpu.Read128(address);
		default:
			return u128::From32(0);
	}
}

bool SymbolTreeLocation::write8(u8 value, DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return false;
			cpu.setRegister(0, static_cast<int>(address), u128::From32(value));
			return true;
		case MEMORY:
			return cpu.Write8(address, value);
		default:
			return false;
	}
}

bool SymbolTreeLocation::write16(u16 value, DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return false;
			cpu.setRegister(0, static_cast<int>(address), u128::From32(value));
			return true;
		case MEMORY:
			return cpu.Write16(address, value);
		default:
			return false;
	}
}

bool SymbolTreeLocation::write32(u32 value, DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return false;
			cpu.setRegister(0, static_cast<int>(address), u128::From32(value));
			return true;
		case MEMORY:
			return cpu.Write32(address, value);
		default:
			return false;
	}
}

bool SymbolTreeLocation::write64(u64 value, DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return false;
			cpu.setRegister(0, static_cast<int>(address), u128::From64(value));
			return true;
		case MEMORY:
			return cpu.Write64(address, value);
		default:
			return false;
	}
}

bool SymbolTreeLocation::write128(u128 value, DebugInterface& cpu) const
{
	switch (type)
	{
		case REGISTER:
			if (address >= 32)
				return false;
			cpu.setRegister(0, static_cast<int>(address), value);
			return true;
		case MEMORY:
			return cpu.Write128(address, value);
		default:
			return false;
	}
}
