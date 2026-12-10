// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once
#include "common/HeapArray.h"
#include "common/Pcsx2Defs.h"
#include <array>
#include <cstring>
#include <deque>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

class String;

class StateWrapper
{
public:
	enum class Mode
	{
		Read,
		Write
	};

	// Only supports up to 4GB. More than enough.
	class IStream
	{
	public:
		virtual ~IStream();
		virtual u32 Read(void* buf, u32 count) = 0;
		virtual u32 Write(const void* buf, u32 count) = 0;
		virtual u32 GetPosition() = 0;
		virtual bool SeekAbsolute(u32 pos) = 0;
		virtual bool SeekRelative(s32 count) = 0;
	};

	class ReadOnlyMemoryStream : public IStream
	{
	public:
		ReadOnlyMemoryStream(const void* buf, u32 buf_length);

		u32 Read(void* buf, u32 count) override;
		u32 Write(const void* buf, u32 count) override;
		u32 GetPosition() override;
		bool SeekAbsolute(u32 pos) override;
		bool SeekRelative(s32 count) override;

	private:
		const u8* m_buf;
		u32 m_buf_length;
		u32 m_buf_position = 0;
	};

	class MemoryStream : public IStream
	{
	public:
		MemoryStream(void* buf, u32 buf_length);

		u32 Read(void* buf, u32 count) override;
		u32 Write(const void* buf, u32 count) override;
		u32 GetPosition() override;
		bool SeekAbsolute(u32 pos) override;
		bool SeekRelative(s32 count) override;

	private:
		u8* m_buf;
		u32 m_buf_length;
		u32 m_buf_position = 0;
	};

	class VectorMemoryStream : public IStream
	{
	public:
		VectorMemoryStream();
		VectorMemoryStream(u32 reserve);

		const std::vector<u8>& GetBuffer() const { return m_buf; }

		u32 Read(void* buf, u32 count) override;
		u32 Write(const void* buf, u32 count) override;
		u32 GetPosition() override;
		bool SeekAbsolute(u32 pos) override;
		bool SeekRelative(s32 count) override;

	private:
		void Expand(u32 new_size);

		std::vector<u8> m_buf;
		u32 m_buf_position = 0;
	};

public:
	StateWrapper(IStream* stream, Mode mode, u32 version);
	StateWrapper(const StateWrapper&) = delete;
	~StateWrapper();

	IStream* GetStream() const { return m_stream; }
	bool HasError() const { return m_error; }
	bool IsGood() const { return !m_error; }
	bool IsReading() const { return (m_mode == Mode::Read); }
	bool IsWriting() const { return (m_mode == Mode::Write); }
	Mode GetMode() const { return m_mode; }
	void SetMode(Mode mode) { m_mode = mode; }
	u32 GetVersion() const { return m_version; }

	/// Overload for integral or floating-point types. Writes bytes as-is.
	template <typename T>
		requires std::is_integral_v<T> || std::is_floating_point_v<T>
	void Do(T* value_ptr)
	{
		static_assert(sizeof(T) <= std::numeric_limits<u32>::max());
		if (!value_ptr)
		{
			SetError("Scalar value is null.");
			return;
		}
		DoBytes(value_ptr, sizeof(T));
		if (m_mode != Mode::Read)
			return;
		if (!m_error)
			return;
		*value_ptr = static_cast<T>(0);
	}

	/// Overload for enum types. Uses the underlying type.
	template <typename T>
		requires std::is_enum_v<T>
	void Do(T* value_ptr)
	{
		using TType = std::underlying_type_t<T>;
		if (!value_ptr)
		{
			SetError("Enum value is null.");
			return;
		}
		TType temp = static_cast<TType>(0);
		if (m_mode != Mode::Read)
			std::memcpy(&temp, value_ptr, sizeof(TType));
		DoBytes(&temp, sizeof(TType));
		if (m_mode != Mode::Read)
			return;
		if (m_error)
			temp = static_cast<TType>(0);
		*value_ptr = static_cast<T>(temp);
	}

	/// Overload for POD types, such as structs.
	template <typename T>
		requires std::is_standard_layout_v<T> && std::is_trivial_v<T>
	void DoPOD(T* value_ptr)
	{
		static_assert(sizeof(T) <= std::numeric_limits<u32>::max());
		DoBytes(value_ptr, sizeof(T));
	}

	template <typename T>
	void DoArray(T* values, size_t count)
	{
		if (count == 0)
			return;
		if (!values)
		{
			SetError("Nonempty array is null.");
			return;
		}
		for (size_t i = 0; i < count; i++)
			Do(&values[i]);
	}

	template <typename T>
	void DoPODArray(T* values, size_t count)
	{
		if (count == 0)
			return;
		if (!values)
		{
			SetError("Nonempty POD array is null.");
			return;
		}
		for (size_t i = 0; i < count; i++)
			DoPOD(&values[i]);
	}

	void DoBytes(void* data, size_t length);

	void Do(bool* value_ptr);
	void Do(std::string* value_ptr);
	void Do(String* value_ptr);

	template <typename T, size_t N>
	void Do(std::array<T, N>* data)
	{
		DoArray(data->data(), data->size());
	}

	template <typename T, size_t N, size_t A>
	void Do(FixedHeapArray<T, N, A>* data)
	{
		DoArray(data->data(), data->size());
	}

	template <typename T, size_t A>
	void Do(DynamicHeapArray<T, A>* data)
	{
		DoArray(data->data(), data->size());
	}

	template <typename T>
	void Do(std::vector<T>* data)
	{
		if (m_error)
			return;
		if (!data)
		{
			SetError("Vector is null.");
			return;
		}
		const size_t source_count = (m_mode != Mode::Read) ? data->size() : 0;
		if (source_count > std::numeric_limits<u32>::max())
		{
			SetError("Vector count exceeds the length-prefix range.");
			return;
		}
		u32 length = static_cast<u32>(source_count);
		Do(&length);
		if (m_error)
			return;
		if (m_mode != Mode::Read)
		{
			DoArray(data->data(), data->size());
			return;
		}
		if (length > data->max_size())
		{
			SetError("Vector count exceeds container capacity.");
			return;
		}
		if constexpr (std::is_integral_v<T> || std::is_floating_point_v<T> || std::is_enum_v<T>)
		{
			constexpr size_t wire_size = std::is_same_v<T, bool> ? sizeof(u8) : sizeof(T);
			if (length > std::numeric_limits<u32>::max() / wire_size)
			{
				SetError("Vector payload exceeds the stream byte-count range.");
				return;
			}
			if (!CheckReadSize(static_cast<size_t>(length) * wire_size))
				return;
			std::vector<T> decoded(length);
			DoArray(decoded.data(), decoded.size());
			if (m_error)
				return;
			*data = std::move(decoded);
			return;
		}
		else
		{
			for (u32 i = 0; i < length; i++)
			{
				if (i >= data->size())
					data->emplace_back();
				Do(&(*data)[i]);
				if (m_error)
					return;
			}
			data->resize(length);
		}
	}

	template <typename T>
	void Do(std::deque<T>* data)
	{
		if (m_error)
			return;
		if (!data)
		{
			SetError("Deque is null.");
			return;
		}
		const size_t source_count = (m_mode != Mode::Read) ? data->size() : 0;
		if (source_count > std::numeric_limits<u32>::max())
		{
			SetError("Deque count exceeds the length-prefix range.");
			return;
		}
		u32 length = static_cast<u32>(source_count);
		Do(&length);
		if (m_error)
			return;
		if (m_mode != Mode::Read)
		{
			for (T& ch : *data)
				Do(&ch);
			return;
		}
		if (length > data->max_size())
		{
			SetError("Deque count exceeds container capacity.");
			return;
		}
		if constexpr (std::is_integral_v<T> || std::is_floating_point_v<T> || std::is_enum_v<T>)
		{
			constexpr size_t wire_size = std::is_same_v<T, bool> ? sizeof(u8) : sizeof(T);
			if (length > std::numeric_limits<u32>::max() / wire_size)
			{
				SetError("Deque payload exceeds the stream byte-count range.");
				return;
			}
			if (!CheckReadSize(static_cast<size_t>(length) * wire_size))
				return;
		}
		std::deque<T> decoded;
		for (u32 i = 0; i < length; i++)
		{
			decoded.emplace_back();
			Do(&decoded.back());
			if (m_error)
				return;
		}
		*data = std::move(decoded);
	}

	template <typename T>
	T DoBitfield(T data)
	{
		Do(&data);
		return data;
	}

	bool DoMarker(const char* marker);

	template <typename T>
	void DoEx(T* data, u32 version_introduced, T default_value)
	{
		if (!data)
		{
			SetError("Versioned value is null.");
			return;
		}
		if (m_version < version_introduced)
		{
			*data = std::move(default_value);
			return;
		}

		Do(data);
	}

	void SkipBytes(u32 count);

private:
	void SetError(std::string_view message);
	[[nodiscard]] bool CheckReadSize(size_t byte_count);

	IStream* m_stream;
	Mode m_mode;
	u32 m_version;
	bool m_error = false;
};
