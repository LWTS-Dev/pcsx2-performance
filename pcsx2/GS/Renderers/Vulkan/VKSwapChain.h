// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "Config.h"
#include "GS/Renderers/Vulkan/GSTextureVK.h"

#include "common/WindowInfo.h"

#include <array>
#include <memory>
#include <optional>
#include <vector>

class VKSwapChain
{
public:
	// We don't actually need +1 semaphores, or, more than one really.
	// But, the validation layer gets cranky if we don't fence wait before the next image acquire.
	// So, add an additional semaphore to ensure that we're never acquiring before fence waiting.
	static constexpr u32 NUM_SEMAPHORES = 4; // Should be command buffers + 1

	~VKSwapChain();

	// Creates a vulkan-renderable surface for the specified window handle.
	static VkSurfaceKHR CreateVulkanSurface(VkInstance instance, VkPhysicalDevice physical_device, WindowInfo* wi);

	// Destroys a previously-created surface.
	static void DestroyVulkanSurface(VkInstance instance, WindowInfo* wi, VkSurfaceKHR surface);

	// Create a new swap chain from a pre-existing surface.
	static std::unique_ptr<VKSwapChain> Create(const WindowInfo& wi, VkSurfaceKHR surface, VkPresentModeKHR present_mode,
		std::optional<bool> exclusive_fullscreen_control);

	/// Returns the Vulkan present mode for a given vsync mode that is compatible with this device.
	static bool SelectPresentMode(VkSurfaceKHR surface, GSVSyncMode* vsync_mode, VkPresentModeKHR* present_mode);

	PCSX2_FORCE_INLINE VkSurfaceKHR GetSurface() const { return m_surface; }
	PCSX2_FORCE_INLINE VkSwapchainKHR GetSwapChain() const { return m_swap_chain; }
	PCSX2_FORCE_INLINE const VkSwapchainKHR* GetSwapChainPtr() const { return &m_swap_chain; }
	PCSX2_FORCE_INLINE const WindowInfo& GetWindowInfo() const { return m_window_info; }
	PCSX2_FORCE_INLINE u32 GetWidth() const { return m_window_info.surface_width; }
	PCSX2_FORCE_INLINE u32 GetHeight() const { return m_window_info.surface_height; }
	PCSX2_FORCE_INLINE float GetScale() const { return m_window_info.surface_scale; }
	PCSX2_FORCE_INLINE u32 GetCurrentImageIndex() const { return m_current_image; }
	PCSX2_FORCE_INLINE const u32* GetCurrentImageIndexPtr() const { return &m_current_image; }
	PCSX2_FORCE_INLINE u32 GetImageCount() const { return static_cast<u32>(m_images.size()); }
	PCSX2_FORCE_INLINE const GSTextureVK* GetCurrentTexture() const { return m_images[m_current_image].get(); }
	PCSX2_FORCE_INLINE GSTextureVK* GetCurrentTexture() { return m_images[m_current_image].get(); }
	PCSX2_FORCE_INLINE VkSemaphore GetImageAvailableSemaphore() const
	{
		return m_semaphores[m_current_semaphore].available_semaphore;
	}
	PCSX2_FORCE_INLINE const VkSemaphore* GetImageAvailableSemaphorePtr() const
	{
		return &m_semaphores[m_current_semaphore].available_semaphore;
	}
	PCSX2_FORCE_INLINE VkSemaphore GetRenderingFinishedSemaphore() const
	{
		return m_semaphores[m_current_semaphore].rendering_finished_semaphore;
	}
	PCSX2_FORCE_INLINE const VkSemaphore* GetRenderingFinishedSemaphorePtr() const
	{
		return &m_semaphores[m_current_semaphore].rendering_finished_semaphore;
	}

	VkFormat GetTextureFormat() const;
	VkResult AcquireNextImage();
	VkResult Present(VkQueue queue, const VkPresentInfoKHR& info);
	void ReleaseCurrentImage();
	void ResetImageAcquireResult();

	bool RecreateSurface(const WindowInfo& new_wi);
	bool ResizeSwapChain(u32 new_width = 0, u32 new_height = 0, float new_scale = 1.0f);

	// Change vsync enabled state. This may fail as it causes a swapchain recreation.
	bool SetPresentMode(VkPresentModeKHR present_mode);

private:
	VKSwapChain(const WindowInfo& wi, VkSurfaceKHR surface, VkPresentModeKHR present_mode,
		std::optional<bool> exclusive_fullscreen_control);

	static std::optional<VkSurfaceFormatKHR> SelectSurfaceFormat(VkSurfaceKHR surface);

	bool CreateSwapChain();
	bool SupportsScanoutTiming() const;
	void StartScanoutTiming();
	void ReadScanoutTiming();
	void DestroySwapChain();
	void DestroySwapChainImages();

	void DestroySurface();

	struct ImageSemaphores
	{
		VkSemaphore available_semaphore;
		VkSemaphore rendering_finished_semaphore;
	};

	static constexpr u32 TIMING_QUEUE_SIZE = 64;
	std::optional<u64> m_timing_domain;
	std::array<u64, TIMING_QUEUE_SIZE> m_submit_ticks{};
	u64 m_present_id = 0;

	WindowInfo m_window_info;

	VkSurfaceKHR m_surface = VK_NULL_HANDLE;
	VkSwapchainKHR m_swap_chain = VK_NULL_HANDLE;

	std::vector<std::unique_ptr<GSTextureVK>> m_images;
	std::array<ImageSemaphores, NUM_SEMAPHORES> m_semaphores = {};

	u32 m_current_image = 0;
	u32 m_current_semaphore = 0;

	VkPresentModeKHR m_present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;

	std::optional<VkResult> m_image_acquire_result;
	std::optional<bool> m_exclusive_fullscreen_control;
};
