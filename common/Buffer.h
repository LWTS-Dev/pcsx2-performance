// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace Common
{

	/// Like std::vector<u8> but does not zero bytes on resize. Allocation failure is fatal.
	class Buffer
	{
		void* ptr_;
		std::size_t size_;
		std::size_t cap_;

		[[noreturn]] static void AllocationFailed()
		{
			std::fputs("Buffer allocation failed.\n", stderr);
			std::fflush(stderr);
			std::abort();
		}

	public:
		constexpr Buffer()
			: ptr_(nullptr)
			, size_(0)
			, cap_(0)
		{
		}

		explicit Buffer(const std::size_t size)
			: ptr_(std::malloc(size))
			, size_(size)
			, cap_(size)
		{
			if (size == 0)
			{
				return;
			}
			if (ptr_ == nullptr)
			{
				AllocationFailed();
			}
		}

		~Buffer() { std::free(ptr_); }

		Buffer(const Buffer& other)
			: Buffer(other.size_)
		{
			if (other.size_ == 0)
			{
				return;
			}

			std::memcpy(ptr_, other.ptr_, other.size_);
		}

		Buffer(Buffer&& other) noexcept
			: ptr_(std::exchange(other.ptr_, nullptr))
			, size_(std::exchange(other.size_, 0))
			, cap_(std::exchange(other.cap_, 0))
		{
		}

		Buffer& operator=(const Buffer& other)
		{
			if (this == &other)
			{
				return *this;
			}

			resize(other.size_);
			if (other.size_ == 0)
			{
				return *this;
			}

			std::memcpy(ptr_, other.ptr_, other.size_);
			return *this;
		}

		Buffer& operator=(Buffer&& other) noexcept
		{
			if (this == &other)
			{
				return *this;
			}

			std::free(ptr_);
			ptr_ = std::exchange(other.ptr_, nullptr);
			size_ = std::exchange(other.size_, 0);
			cap_ = std::exchange(other.cap_, 0);
			return *this;
		}

		template <typename T = void>
		[[nodiscard]] const T* get() const
		{
			return static_cast<const T*>(ptr_);
		}

		template <typename T = void>
		[[nodiscard]] T* get()
		{
			return static_cast<T*>(ptr_);
		}

		[[nodiscard]] std::size_t capacity() const { return cap_; }
		[[nodiscard]] std::size_t size() const { return size_; }

		void resize(const std::size_t size)
		{
			reserve(size);
			size_ = size;
		}

		void reserve(const std::size_t size)
		{
			if (cap_ >= size)
			{
				return;
			}

			void* const allocation = std::realloc(ptr_, size);
			if (allocation == nullptr)
			{
				AllocationFailed();
			}

			ptr_ = allocation;
			cap_ = size;
		}
	};

} // namespace Common
