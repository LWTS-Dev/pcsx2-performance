// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "GS/Renderers/Vulkan/VKLoader.h"

#include "vk_mem_alloc.h"

#include <deque>
#include <memory>

class VKStreamBuffer
{
public:
	VKStreamBuffer();
	VKStreamBuffer(VKStreamBuffer&& move);
	VKStreamBuffer(const VKStreamBuffer&) = delete;
	~VKStreamBuffer();

	VKStreamBuffer& operator=(VKStreamBuffer&& move);
	VKStreamBuffer& operator=(const VKStreamBuffer&) = delete;

	PCSX2_FORCE_INLINE bool IsValid() const { return (m_buffer != VK_NULL_HANDLE); }
	PCSX2_FORCE_INLINE VkBuffer GetBuffer() const { return m_buffer; }
	PCSX2_FORCE_INLINE const VkBuffer* GetBufferPtr() const { return &m_buffer; }
	PCSX2_FORCE_INLINE u8* GetHostPointer() const { return m_host_pointer; }
	PCSX2_FORCE_INLINE u8* GetCurrentHostPointer() const { return m_host_pointer + m_current_offset; }
	PCSX2_FORCE_INLINE u32 GetCurrentSize() const { return m_size; }
	PCSX2_FORCE_INLINE u32 GetCurrentSpace() const { return m_current_space; }
	PCSX2_FORCE_INLINE u32 GetCurrentOffset() const { return m_current_offset; }

	bool Create(VkBufferUsageFlags usage, u32 size);
	void Destroy(bool defer);

	bool ReserveMemory(u32 num_bytes, u32 alignment);
	void CommitMemory(u32 final_num_bytes);

private:
	bool AllocateBuffer(VkBufferUsageFlags usage, u32 size);
	void UpdateCurrentFencePosition();
	void UpdateGPUPosition();

	// Waits for as many fences as needed to allocate num_bytes bytes from the buffer.
	bool WaitForClearSpace(u32 num_bytes);

	u32 m_size = 0;
	u32 m_current_offset = 0;
	u32 m_current_space = 0;
	u32 m_current_gpu_position = 0;

	VmaAllocation m_allocation = VK_NULL_HANDLE;
	VkBuffer m_buffer = VK_NULL_HANDLE;
	u8* m_host_pointer = nullptr;
	bool m_needs_flush = false;

	// List of fences and the corresponding positions in the buffer
	std::deque<std::pair<u64, u32>> m_tracked_fences;
};
