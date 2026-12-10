// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Pcsx2Types.h"

#if defined(OVERRIDE_HOST_PAGE_SIZE)
#include <bit>
#endif

// --------------------------------------------------------------------------------------
// Dev / Debug conditionals - Consts for using if() statements instead of uglier #ifdef.
// --------------------------------------------------------------------------------------
#ifdef PCSX2_DEVBUILD
static constexpr bool IsDevBuild = true;
#else
static constexpr bool IsDevBuild = false;
#endif

#ifdef PCSX2_DEBUG
static constexpr bool IsDebugBuild = true;
#else
static constexpr bool IsDebugBuild = false;
#endif

#if defined(_M_ARM64) || defined(__aarch64__)
#define ARCH_ARM64
#elif defined(_M_X86) || defined(__x86_64__) || defined(__i386__)
#define ARCH_X86
#else
#error Unsupported Platform
#endif

// Defines the memory page size for the target platform at compilation.
#if defined(OVERRIDE_HOST_PAGE_SIZE)
static constexpr unsigned int HostPageSize = OVERRIDE_HOST_PAGE_SIZE;
static constexpr unsigned int HostPageMask = HostPageSize - 1;
static constexpr unsigned int HostPageShift = std::bit_width(HostPageMask);
#elif defined(ARCH_ARM64)
// Apple Silicon uses 16KB pages and 128 byte cache lines.
static constexpr unsigned int HostPageSize = 0x4000;
static constexpr unsigned int HostPageShift = 14;
static constexpr unsigned int HostPageMask = HostPageSize - 1;
#else
// X86 uses a 4KB granularity and 64 byte cache lines.
static constexpr unsigned int HostPageSize = 0x1000;
static constexpr unsigned int HostPageShift = 12;
static constexpr unsigned int HostPageMask = HostPageSize - 1;
#endif
#if defined(OVERRIDE_HOST_CACHE_LINE_SIZE)
static constexpr unsigned int HostCacheLineSize = OVERRIDE_HOST_CACHE_LINE_SIZE;
#elif defined(ARCH_ARM64)
static constexpr unsigned int HostCacheLineSize = 128;
#else
static constexpr unsigned int HostCacheLineSize = 64;
#endif

// We use 4KB alignment for globals for both Apple and x86 platforms, since computing the
// address on ARM64 is a single instruction (adrp).
static constexpr unsigned int PageAlignmentSize = 0x1000;

// --------------------------------------------------------------------------------------
//  Microsoft Visual Studio
// --------------------------------------------------------------------------------------
#ifdef _MSC_VER

#define PCSX2_FORCE_INLINE __forceinline
#define PCSX2_FORCE_INLINE_ODR __forceinline
#define PCSX2_NOINLINE __declspec(noinline)

#define RESTRICT __restrict
#define ASSUME(x) __assume(x)

#else

#define PCSX2_FORCE_INLINE __attribute__((always_inline, unused))
#define PCSX2_FORCE_INLINE_ODR PCSX2_FORCE_INLINE inline
#define PCSX2_NOINLINE __attribute__((noinline))

#define RESTRICT __restrict__

#define ASSUME(x) \
	do \
	{ \
		if (!(x)) \
			__builtin_unreachable(); \
	} while (0)

#endif

#if defined(_MSC_VER) || defined(_WIN32)
#define PCSX2_VECTORCALL __vectorcall
#else
#define PCSX2_VECTORCALL
#endif

#ifdef PCSX2_DEVBUILD
#define PCSX2_RELEASE_INLINE
#else
#define PCSX2_RELEASE_INLINE PCSX2_FORCE_INLINE
#endif

//////////////////////////////////////////////////////////////////////////////////////////
// Safe deallocation macros -- checks pointer validity (non-null) when needed, and sets
// pointer to null after deallocation.

#define safe_delete(ptr) (delete (ptr), (ptr) = nullptr)
#define safe_delete_array(ptr) (delete[] (ptr), (ptr) = nullptr)
#define safe_free(ptr) (std::free(ptr), (ptr) = nullptr)

// --------------------------------------------------------------------------------------
//  Handy Human-readable constants for common immediate values (Size16KiB -> Size4GiB)

static constexpr sptr Size1KiB = sptr{1024};
static constexpr sptr Size4KiB = Size1KiB * 4;
static constexpr sptr Size16KiB = Size1KiB * 16;
static constexpr sptr Size32KiB = Size1KiB * 32;
static constexpr sptr Size64KiB = Size1KiB * 64;
static constexpr sptr Size128KiB = Size1KiB * 128;
static constexpr sptr Size256KiB = Size1KiB * 256;

static constexpr s64 Size1MiB = s64{1024} * 1024;
static constexpr s64 Size8MiB = Size1MiB * 8;
static constexpr s64 Size16MiB = Size1MiB * 16;
static constexpr s64 Size32MiB = Size1MiB * 32;
static constexpr s64 Size64MiB = Size1MiB * 64;
static constexpr s64 Size256MiB = Size1MiB * 256;
static constexpr s64 Size1GiB = Size1MiB * 1024;
static constexpr s64 Size4GiB = Size1GiB * 4;

// Disable some spammy warnings which wx appeared to disable.
// We probably should fix these at some point.
#ifdef _MSC_VER
#pragma warning(disable : 4244) // warning C4244: 'initializing': conversion from 'uptr' to 'uint', possible loss of data
#pragma warning(disable : 4267) // warning C4267: 'initializing': conversion from 'size_t' to 'uint', possible loss of data
#endif
