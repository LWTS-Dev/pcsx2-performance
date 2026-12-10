// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "StateWrapper.h"
#include "common/Console.h"
#include "fmt/format.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

StateWrapper::IStream::~IStream() = default;

StateWrapper::StateWrapper(IStream* stream, Mode mode, u32 version)
	: m_stream(stream)
	, m_mode(mode)
	, m_version(version)
{
	if (!m_stream)
	{
		Console.Error("Cannot serialize state: stream is null.");
		m_error = true;
	}
}

StateWrapper::~StateWrapper() = default;

void StateWrapper::SetError(std::string_view message)
{
	if (m_error)
		return;
	Console.Error(fmt::format("Cannot serialize state: {}", message));
	m_error = true;
}

bool StateWrapper::CheckReadSize(size_t byte_count)
{
	if (m_error)
		return false;
	if (m_mode != Mode::Read)
	{
		SetError("Read range requested in write mode.");
		return false;
	}
	if (byte_count > std::numeric_limits<u32>::max())
	{
		SetError("Read payload exceeds the stream byte-count range.");
		return false;
	}
	if (byte_count == 0)
		return true;
	const u32 count = static_cast<u32>(byte_count);
	const u32 position = m_stream->GetPosition();
	if (count > std::numeric_limits<u32>::max() - position)
	{
		SetError("Read payload exceeds the stream position range.");
		return false;
	}
	if (!m_stream->SeekAbsolute(position + count))
	{
		SetError("Read payload is incomplete.");
		return false;
	}
	if (!m_stream->SeekAbsolute(position))
	{
		SetError("Failed to restore the payload position.");
		return false;
	}
	return true;
}

void StateWrapper::SkipBytes(u32 count)
{
	if (m_error)
		return;
	if (m_mode != Mode::Read)
	{
		SetError("Byte skip requested in write mode.");
		return;
	}
	if (count == 0)
		return;
	const u32 position = m_stream->GetPosition();
	if (count > std::numeric_limits<u32>::max() - position)
	{
		SetError("Byte skip exceeds the stream position range.");
		return;
	}
	if (!m_stream->SeekAbsolute(position + count))
		SetError("Byte skip exceeds the available payload.");
}

void StateWrapper::DoBytes(void* data, size_t length)
{
	if (length == 0)
		return;
	if (length > std::numeric_limits<u32>::max())
	{
		Console.Error("Cannot serialize state: byte count exceeds the stream range.");
		m_error = true;
		return;
	}
	if (!data)
	{
		Console.Error("Cannot serialize state: nonempty buffer is null.");
		m_error = true;
		return;
	}
	const u32 byte_count = static_cast<u32>(length);
	if (m_mode != Mode::Read)
	{
		if (m_error)
			return;
		m_error = (m_stream->Write(data, byte_count) != byte_count);
		return;
	}
	if (!m_error)
		m_error = (m_stream->Read(data, byte_count) != byte_count);
	if (!m_error)
		return;
	std::memset(data, 0, length);
}

void StateWrapper::Do(bool* value_ptr)
{
	if (!value_ptr)
	{
		SetError("Boolean value is null.");
		return;
	}
	if (m_mode == Mode::Read)
	{
		u8 value = 0;
		if (!m_error)
			m_error |= (m_stream->Read(&value, sizeof(value)) != sizeof(value));
		*value_ptr = (value != 0);
	}
	else
	{
		const u8 value = static_cast<u8>(*value_ptr);
		if (!m_error)
			m_error |= (m_stream->Write(&value, sizeof(value)) != sizeof(value));
	}
}

void StateWrapper::Do(std::string* value_ptr)
{
	if (m_error)
		return;
	if (!value_ptr)
	{
		Console.Error("Cannot serialize state: string is null.");
		m_error = true;
		return;
	}
	const size_t source_size = (m_mode != Mode::Read) ? value_ptr->size() : 0;
	if (source_size > std::numeric_limits<u32>::max())
	{
		Console.Error("Cannot serialize state: string exceeds the length-prefix range.");
		m_error = true;
		return;
	}
	u32 length = static_cast<u32>(source_size);
	Do(&length);
	if (m_error)
		return;
	if (m_mode != Mode::Read)
	{
		DoBytes(value_ptr->data(), length);
		if (m_error)
			return;
		value_ptr->resize(std::strlen(value_ptr->c_str()));
		return;
	}
	if (length > value_ptr->max_size())
	{
		Console.Error("Cannot deserialize state: string exceeds container capacity.");
		m_error = true;
		return;
	}
	if (!CheckReadSize(length))
		return;
	std::string decoded;
	decoded.resize(length);
	DoBytes(decoded.data(), length);
	if (m_error)
		return;
	decoded.resize(std::strlen(decoded.c_str()));
	*value_ptr = std::move(decoded);
}

bool StateWrapper::DoMarker(const char* marker)
{
	std::string file_value(marker);
	Do(&file_value);
	if (m_error)
		return false;

	if (m_mode == Mode::Write || file_value == marker)
		return true;

	Console.WriteLn("Marker mismatch at offset %u: found '%s' expected '%s'", m_stream->GetPosition(),
		file_value.c_str(), marker);

	return false;
}

StateWrapper::ReadOnlyMemoryStream::ReadOnlyMemoryStream(const void* buf, u32 buf_length)
	: m_buf(static_cast<const u8*>(buf))
	, m_buf_length(buf_length)
{
}

u32 StateWrapper::ReadOnlyMemoryStream::Read(void* buf, u32 count)
{
	count = std::min(m_buf_length - m_buf_position, count);
	if (count == 0)
		return 0;
	if (!buf)
	{
		Console.Error("Cannot read state: destination is null.");
		return 0;
	}
	if (!m_buf)
	{
		Console.Error("Cannot read state: source is null.");
		return 0;
	}
	std::memcpy(buf, m_buf + m_buf_position, count);
	m_buf_position += count;
	return count;
}

u32 StateWrapper::ReadOnlyMemoryStream::Write(const void* buf, u32 count)
{
	return 0;
}

u32 StateWrapper::ReadOnlyMemoryStream::GetPosition()
{
	return m_buf_position;
}

bool StateWrapper::ReadOnlyMemoryStream::SeekAbsolute(u32 pos)
{
	if (pos > m_buf_length)
		return false;

	m_buf_position = pos;
	return true;
}

bool StateWrapper::ReadOnlyMemoryStream::SeekRelative(s32 count)
{
	const s64 target = static_cast<s64>(m_buf_position) + static_cast<s64>(count);
	if (target < 0)
		return false;
	if (target > static_cast<s64>(std::numeric_limits<u32>::max()))
		return false;
	return SeekAbsolute(static_cast<u32>(target));
}

StateWrapper::MemoryStream::MemoryStream(void* buf, u32 buf_length)
	: m_buf(static_cast<u8*>(buf))
	, m_buf_length(buf_length)
{
}

u32 StateWrapper::MemoryStream::Read(void* buf, u32 count)
{
	count = std::min(m_buf_length - m_buf_position, count);
	if (count == 0)
		return 0;
	if (!buf)
	{
		Console.Error("Cannot read state: destination is null.");
		return 0;
	}
	if (!m_buf)
	{
		Console.Error("Cannot read state: source is null.");
		return 0;
	}
	std::memcpy(buf, m_buf + m_buf_position, count);
	m_buf_position += count;
	return count;
}

u32 StateWrapper::MemoryStream::Write(const void* buf, u32 count)
{
	count = std::min(m_buf_length - m_buf_position, count);
	if (count == 0)
		return 0;
	if (!buf)
	{
		Console.Error("Cannot write state: source is null.");
		return 0;
	}
	if (!m_buf)
	{
		Console.Error("Cannot write state: destination is null.");
		return 0;
	}
	std::memcpy(m_buf + m_buf_position, buf, count);
	m_buf_position += count;
	return count;
}

u32 StateWrapper::MemoryStream::GetPosition()
{
	return m_buf_position;
}

bool StateWrapper::MemoryStream::SeekAbsolute(u32 pos)
{
	if (pos > m_buf_length)
		return false;

	m_buf_position = pos;
	return true;
}

bool StateWrapper::MemoryStream::SeekRelative(s32 count)
{
	const s64 target = static_cast<s64>(m_buf_position) + static_cast<s64>(count);
	if (target < 0)
		return false;
	if (target > static_cast<s64>(std::numeric_limits<u32>::max()))
		return false;
	return SeekAbsolute(static_cast<u32>(target));
}

StateWrapper::VectorMemoryStream::VectorMemoryStream() = default;

StateWrapper::VectorMemoryStream::VectorMemoryStream(u32 reserve)
{
	m_buf.reserve(reserve);
}

u32 StateWrapper::VectorMemoryStream::Read(void* buf, u32 count)
{
	count = std::min(static_cast<u32>(m_buf.size() - m_buf_position), count);
	if (count == 0)
		return 0;
	if (!buf)
	{
		Console.Error("Cannot read state: destination is null.");
		return 0;
	}
	std::memcpy(buf, m_buf.data() + m_buf_position, count);
	m_buf_position += count;
	return count;
}

u32 StateWrapper::VectorMemoryStream::Write(const void* buf, u32 count)
{
	if (count == 0)
		return 0;
	if (!buf)
	{
		Console.Error("Cannot write state: source is null.");
		return 0;
	}
	if (count > std::numeric_limits<u32>::max() - m_buf_position)
	{
		Console.Error("Cannot write state: byte count exceeds the stream position range.");
		return 0;
	}
	const u32 new_size = m_buf_position + count;
	if (new_size > m_buf.max_size())
	{
		Console.Error("Cannot write state: size exceeds vector capacity.");
		return 0;
	}
	Expand(new_size);
	std::memcpy(m_buf.data() + m_buf_position, buf, count);
	m_buf_position = new_size;
	return count;
}

u32 StateWrapper::VectorMemoryStream::GetPosition()
{
	return m_buf_position;
}

bool StateWrapper::VectorMemoryStream::SeekAbsolute(u32 pos)
{
	if (pos > m_buf.size())
		return false;

	m_buf_position = pos;
	return true;
}

bool StateWrapper::VectorMemoryStream::SeekRelative(s32 count)
{
	const s64 target = static_cast<s64>(m_buf_position) + static_cast<s64>(count);
	if (target < 0)
		return false;
	if (target > static_cast<s64>(std::numeric_limits<u32>::max()))
		return false;
	return SeekAbsolute(static_cast<u32>(target));
}

void StateWrapper::VectorMemoryStream::Expand(u32 new_size)
{
	if (m_buf.size() >= new_size)
		return;

	constexpr size_t growth_chunk = 4096;
	const size_t maximum_size = std::min(m_buf.max_size(), static_cast<size_t>(std::numeric_limits<u32>::max()));
	const size_t grow_size = std::min({growth_chunk, m_buf.size(), maximum_size - m_buf.size()});
	m_buf.reserve(std::max(static_cast<size_t>(new_size), m_buf.size() + grow_size));
	m_buf.resize(new_size);
}
