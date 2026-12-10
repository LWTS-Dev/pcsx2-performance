// SPDX-FileCopyrightText: 2002-2025 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "MemoryInterface.h"

#include <bit>
#include <limits>

template <MemoryAccessType Value>
Value MemoryInterface::Read(u32 address, bool* valid)
{
	if constexpr (std::is_same_v<Value, u8> || std::is_same_v<Value, s8>)
		return static_cast<Value>(Read8(address, valid));
	else if constexpr (std::is_same_v<Value, u16> || std::is_same_v<Value, s16>)
		return static_cast<Value>(Read16(address, valid));
	else if constexpr (std::is_same_v<Value, u32> || std::is_same_v<Value, s32>)
		return static_cast<Value>(Read32(address, valid));
	else if constexpr (std::is_same_v<Value, u64> || std::is_same_v<Value, s64>)
		return static_cast<Value>(Read64(address, valid));
	else if constexpr (std::is_same_v<Value, u128>)
		return Read128(address, valid);
	else if constexpr (std::is_same_v<Value, s128>)
	{
		const u128 value = Read128(address, valid);
		return s128{
			.lo = static_cast<s64>(value.lo),
			.hi = static_cast<s64>(value.hi),
		};
	}
	else if constexpr (std::is_same_v<Value, float>)
		return std::bit_cast<float>(Read32(address, valid));
	else if constexpr (std::is_same_v<Value, double>)
		return std::bit_cast<double>(Read64(address, valid));
	else
		return Value(0);
}

std::optional<std::string> MemoryInterface::ReadString(u32 address, ReadStringOptions options)
{
	std::string string;
	const u32 flag_bits = static_cast<u32>(options.flags);

	for (u32 i = 0; i < options.max_size; i++)
	{
		if (i > std::numeric_limits<u32>::max() - address)
			return std::nullopt;
		bool valid = false;
		const u8 c = Read8(address + i, &valid);
		if (!valid)
			return std::nullopt;

		if (c == '\0')
			return string;
		if (!(flag_bits & static_cast<u32>(ALLOW_NON_PRINTABLE_CHARACTERS)) && (c < ' ' || c > '~'))
			return std::nullopt;

		string += std::bit_cast<char>(c);
	}

	if (!(flag_bits & static_cast<u32>(ALLOW_LONG_STRINGS)))
		return std::nullopt;

	string += '~';
	return string;
}

template <MemoryAccessType Value>
bool MemoryInterface::Write(u32 address, Value value)
{
	if constexpr (std::is_same_v<Value, u8> || std::is_same_v<Value, s8>)
		return Write8(address, static_cast<u8>(value));
	else if constexpr (std::is_same_v<Value, u16> || std::is_same_v<Value, s16>)
		return Write16(address, static_cast<u16>(value));
	else if constexpr (std::is_same_v<Value, u32> || std::is_same_v<Value, s32>)
		return Write32(address, static_cast<u32>(value));
	else if constexpr (std::is_same_v<Value, u64> || std::is_same_v<Value, s64>)
		return Write64(address, static_cast<u64>(value));
	else if constexpr (std::is_same_v<Value, u128>)
		return Write128(address, value);
	else if constexpr (std::is_same_v<Value, s128>)
	{
		const u128 unsigned_value{.lo = static_cast<u64>(value.lo), .hi = static_cast<u64>(value.hi)};
		return Write128(address, unsigned_value);
	}
	else if constexpr (std::is_same_v<Value, float>)
		return Write32(address, std::bit_cast<u32>(value));
	else if constexpr (std::is_same_v<Value, double>)
		return Write64(address, std::bit_cast<u64>(value));
	else
		return false;
}

bool MemoryInterface::WriteString(u32 address, std::string_view string)
{
	if (string.size() > std::numeric_limits<u32>::max())
		return false;
	const u32 size = static_cast<u32>(string.size());
	if (size > std::numeric_limits<u32>::max() - address)
		return false;
	if (!WriteBytes(address, string.data(), size))
		return false;

	if (!Write8(address + size, '\0'))
		return false;

	return true;
}

bool MemoryInterface::IdempotentWrite8(u32 address, u8 value)
{
	bool valid = false;
	const u8 existing_value = Read8(address, &valid);
	if (!valid || existing_value == value)
		return valid;

	return Write8(address, value);
}

bool MemoryInterface::IdempotentWrite16(u32 address, u16 value)
{
	bool valid = false;
	const u16 existing_value = Read16(address, &valid);
	if (!valid || existing_value == value)
		return valid;

	return Write16(address, value);
}

bool MemoryInterface::IdempotentWrite32(u32 address, u32 value)
{
	bool valid = false;
	const u32 existing_value = Read32(address, &valid);
	if (!valid || existing_value == value)
		return valid;

	return Write32(address, value);
}

bool MemoryInterface::IdempotentWrite64(u32 address, u64 value)
{
	bool valid = false;
	const u64 existing_value = Read64(address, &valid);
	if (!valid || existing_value == value)
		return valid;

	return Write64(address, value);
}

bool MemoryInterface::IdempotentWrite128(u32 address, u128 value)
{
	bool valid = false;
	const u128 existing_value = Read128(address, &valid);
	if (!valid || existing_value == value)
		return valid;

	return Write128(address, value);
}

bool MemoryInterface::IdempotentWriteBytes(u32 address, const void* src, u32 size)
{
	if (CompareBytes(address, src, size))
		return true;

	return WriteBytes(address, src, size);
}

template <MemoryAccessType Value>
bool MemoryInterface::IdempotentWrite(u32 address, Value value)
{
	if constexpr (std::is_same_v<Value, float>)
		return IdempotentWrite32(address, std::bit_cast<u32>(value));
	else if constexpr (std::is_same_v<Value, double>)
		return IdempotentWrite64(address, std::bit_cast<u64>(value));
	else
	{
		bool valid = false;
		const Value existing_value = Read<Value>(address, &valid);
		if (!valid || existing_value == value)
			return valid;

		return Write<Value>(address, value);
	}
}

template u8 MemoryInterface::Read<u8>(u32 address, bool* valid);
template bool MemoryInterface::Write<u8>(u32 address, u8 value);
template bool MemoryInterface::IdempotentWrite<u8>(u32 address, u8 value);

template s8 MemoryInterface::Read<s8>(u32 address, bool* valid);
template bool MemoryInterface::Write<s8>(u32 address, s8 value);
template bool MemoryInterface::IdempotentWrite<s8>(u32 address, s8 value);

template u16 MemoryInterface::Read<u16>(u32 address, bool* valid);
template bool MemoryInterface::Write<u16>(u32 address, u16 value);
template bool MemoryInterface::IdempotentWrite<u16>(u32 address, u16 value);

template s16 MemoryInterface::Read<s16>(u32 address, bool* valid);
template bool MemoryInterface::Write<s16>(u32 address, s16 value);
template bool MemoryInterface::IdempotentWrite<s16>(u32 address, s16 value);

template u32 MemoryInterface::Read<u32>(u32 address, bool* valid);
template bool MemoryInterface::Write<u32>(u32 address, u32 value);
template bool MemoryInterface::IdempotentWrite<u32>(u32 address, u32 value);

template s32 MemoryInterface::Read<s32>(u32 address, bool* valid);
template bool MemoryInterface::Write<s32>(u32 address, s32 value);
template bool MemoryInterface::IdempotentWrite<s32>(u32 address, s32 value);

template u64 MemoryInterface::Read<u64>(u32 address, bool* valid);
template bool MemoryInterface::Write<u64>(u32 address, u64 value);
template bool MemoryInterface::IdempotentWrite<u64>(u32 address, u64 value);

template s64 MemoryInterface::Read<s64>(u32 address, bool* valid);
template bool MemoryInterface::Write<s64>(u32 address, s64 value);
template bool MemoryInterface::IdempotentWrite<s64>(u32 address, s64 value);

template u128 MemoryInterface::Read<u128>(u32 address, bool* valid);
template bool MemoryInterface::Write<u128>(u32 address, u128 value);
template bool MemoryInterface::IdempotentWrite<u128>(u32 address, u128 value);

template s128 MemoryInterface::Read<s128>(u32 address, bool* valid);
template bool MemoryInterface::Write<s128>(u32 address, s128 value);
template bool MemoryInterface::IdempotentWrite<s128>(u32 address, s128 value);

template float MemoryInterface::Read<float>(u32 address, bool* valid);
template bool MemoryInterface::Write<float>(u32 address, float value);
template bool MemoryInterface::IdempotentWrite<float>(u32 address, float value);

template double MemoryInterface::Read<double>(u32 address, bool* valid);
template bool MemoryInterface::Write<double>(u32 address, double value);
template bool MemoryInterface::IdempotentWrite<double>(u32 address, double value);
