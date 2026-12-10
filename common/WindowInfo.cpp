// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "WindowInfo.h"
#include "Console.h"
#include "Error.h"
#include "HeapArray.h"

#include <optional>

#if defined(_WIN32)

// Configures the Windows 10 SDK boundary, lean headers and NOMINMAX.
#include "RedtapeWindows.h" // IWYU pragma: keep
#include <cwchar>
#include <dwmapi.h>

[[nodiscard]] static std::optional<float> GetRefreshRateFromDisplayConfig(const HWND window)
{
	// Partially based on Chromium ui/display/win/display_config_helper.cc.
	const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONULL);
	if (!monitor)
	{
		ERROR_LOG("{}() failed: {}", "MonitorFromWindow", Error::CreateWin32(GetLastError()).GetDescription());
		return std::nullopt;
	}

	MONITORINFOEXW monitor_info = {};
	monitor_info.cbSize = sizeof(monitor_info);
	if (!GetMonitorInfoW(monitor, &monitor_info))
	{
		ERROR_LOG("{}() failed: {}", "GetMonitorInfoW", Error::CreateWin32(GetLastError()).GetDescription());
		return std::nullopt;
	}

	DynamicHeapArray<DISPLAYCONFIG_PATH_INFO> path_info;
	DynamicHeapArray<DISPLAYCONFIG_MODE_INFO> mode_info;
	UINT32 path_size = 0;
	UINT32 mode_size = 0;
	for (;;)
	{
		LONG status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_size, &mode_size);
		if (status != ERROR_SUCCESS)
		{
			ERROR_LOG("{}() failed: {}", "GetDisplayConfigBufferSizes",
				Error::CreateWin32(static_cast<DWORD>(status)).GetDescription());
			return std::nullopt;
		}
		if (path_size == 0)
			return std::nullopt;
		if (mode_size == 0)
			return std::nullopt;

		path_info.resize(path_size);
		mode_info.resize(mode_size);
		status = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_size, path_info.data(),
			&mode_size, mode_info.data(), nullptr);
		if (status == ERROR_SUCCESS)
			break;
		if (status != ERROR_INSUFFICIENT_BUFFER)
		{
			ERROR_LOG("{}() failed: {}", "QueryDisplayConfig",
				Error::CreateWin32(static_cast<DWORD>(status)).GetDescription());
			return std::nullopt;
		}
	}

	for (UINT32 path_index = 0; path_index < path_size; path_index++)
	{
		const DISPLAYCONFIG_PATH_INFO& path = path_info[path_index];
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source_name = {
			.header = {.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME,
				.size = sizeof(DISPLAYCONFIG_SOURCE_DEVICE_NAME),
				.adapterId = path.sourceInfo.adapterId,
				.id = path.sourceInfo.id}};
		const LONG status = DisplayConfigGetDeviceInfo(&source_name.header);
		if (status != ERROR_SUCCESS)
		{
			ERROR_LOG("{}() failed: {}", "DisplayConfigGetDeviceInfo",
				Error::CreateWin32(static_cast<DWORD>(status)).GetDescription());
			continue;
		}
		if (std::wcscmp(source_name.viewGdiDeviceName, monitor_info.szDevice) != 0)
			continue;
		if (path.targetInfo.refreshRate.Numerator == 0)
			return std::nullopt;
		if (path.targetInfo.refreshRate.Denominator == 0)
			return std::nullopt;
		return static_cast<float>(static_cast<double>(path.targetInfo.refreshRate.Numerator) /
								  static_cast<double>(path.targetInfo.refreshRate.Denominator));
	}
	return std::nullopt;
}

[[nodiscard]] static std::optional<float> GetRefreshRateFromDWM()
{
	BOOL composition_enabled = FALSE;
	if (FAILED(DwmIsCompositionEnabled(&composition_enabled)))
		return std::nullopt;
	if (!composition_enabled)
		return std::nullopt;

	DWM_TIMING_INFO timing_info = {};
	timing_info.cbSize = sizeof(timing_info);
	const HRESULT result = DwmGetCompositionTimingInfo(nullptr, &timing_info);
	if (FAILED(result))
		return std::nullopt;
	if (timing_info.rateRefresh.uiNumerator == 0)
		return std::nullopt;
	if (timing_info.rateRefresh.uiDenominator == 0)
		return std::nullopt;
	return static_cast<float>(timing_info.rateRefresh.uiNumerator) /
	       static_cast<float>(timing_info.rateRefresh.uiDenominator);
}

[[nodiscard]] static std::optional<float> GetRefreshRateFromMonitor(const HWND window)
{
	static constexpr DWORD MaximumDefaultDisplayFrequency = 1;
	const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
	if (!monitor)
		return std::nullopt;

	MONITORINFOEXW monitor_info = {};
	monitor_info.cbSize = sizeof(monitor_info);
	if (!GetMonitorInfoW(monitor, &monitor_info))
		return std::nullopt;

	DEVMODEW display_mode = {};
	display_mode.dmSize = sizeof(display_mode);
	if (!EnumDisplaySettingsW(monitor_info.szDevice, ENUM_CURRENT_SETTINGS, &display_mode))
		return std::nullopt;
	// 0/1 denote the system default rather than a measured refresh rate.
	if (display_mode.dmDisplayFrequency <= MaximumDefaultDisplayFrequency)
		return std::nullopt;
	return static_cast<float>(display_mode.dmDisplayFrequency);
}

std::optional<float> WindowInfo::QueryRefreshRateForWindow(const WindowInfo& window_info)
{
	if (window_info.type != Type::Win32)
		return std::nullopt;
	if (!window_info.window_handle)
		return std::nullopt;

	const HWND window = static_cast<HWND>(window_info.window_handle);
	std::optional<float> refresh_rate = GetRefreshRateFromDisplayConfig(window);
	if (!refresh_rate.has_value())
		refresh_rate = GetRefreshRateFromDWM();
	if (!refresh_rate.has_value())
		refresh_rate = GetRefreshRateFromMonitor(window);
	return refresh_rate;
}

#elif defined(__APPLE__)

#include "common/CocoaTools.h"

std::optional<float> WindowInfo::QueryRefreshRateForWindow(const WindowInfo& window_info)
{
	if (window_info.type != WindowInfo::Type::MacOS)
		return std::nullopt;
	return CocoaTools::GetViewRefreshRate(window_info);
}

#else

#if defined(X11_API)

#include <X11/extensions/Xrandr.h>
#include <X11/Xlib.h>
#include <memory>

using ScreenResourcesOwner = std::unique_ptr<XRRScreenResources, decltype(&XRRFreeScreenResources)>;
using MonitorInfoOwner = std::unique_ptr<XRRMonitorInfo, decltype(&XRRFreeMonitors)>;
using OutputInfoOwner = std::unique_ptr<XRROutputInfo, decltype(&XRRFreeOutputInfo)>;
using CrtcInfoOwner = std::unique_ptr<XRRCrtcInfo, decltype(&XRRFreeCrtcInfo)>;

[[nodiscard]] static std::optional<float> GetRefreshRateFromXRandR(const WindowInfo& window_info)
{
	Display* const display = static_cast<Display*>(window_info.display_connection);
	const Window window = static_cast<Window>(reinterpret_cast<uintptr_t>(window_info.window_handle));
	if (!display)
		return std::nullopt;
	if (!window)
		return std::nullopt;

	const ScreenResourcesOwner resources(XRRGetScreenResources(display, window), &XRRFreeScreenResources);
	if (!resources)
	{
		Console.Error("(GetRefreshRateFromXRandR) XRRGetScreenResources() failed");
		return std::nullopt;
	}

	int num_monitors = 0;
	const MonitorInfoOwner monitors(XRRGetMonitors(display, window, True, &num_monitors), &XRRFreeMonitors);
	if (num_monitors == 0)
		return std::nullopt;
	if (num_monitors < 0)
	{
		Console.Error("(GetRefreshRateFromXRandR) XRRGetMonitors() returned a negative count");
		return std::nullopt;
	}
	if (!monitors)
	{
		Console.Error("(GetRefreshRateFromXRandR) XRRGetMonitors() returned no monitor data");
		return std::nullopt;
	}
	if (num_monitors > 1)
		Console.Warning("(GetRefreshRateFromXRandR) XRRGetMonitors() returned %d monitors, using first", num_monitors);

	const XRRMonitorInfo& monitor = *monitors;
	if (monitor.noutput <= 0)
	{
		Console.Error("(GetRefreshRateFromXRandR) Monitor has no outputs");
		return std::nullopt;
	}
	if (!monitor.outputs)
	{
		Console.Error("(GetRefreshRateFromXRandR) Monitor has no output data");
		return std::nullopt;
	}

	const OutputInfoOwner output(XRRGetOutputInfo(display, resources.get(), monitor.outputs[0]), &XRRFreeOutputInfo);
	if (!output)
	{
		Console.Error("(GetRefreshRateFromXRandR) XRRGetOutputInfo() failed");
		return std::nullopt;
	}
	const XRROutputInfo& output_info = *output;
	const CrtcInfoOwner crtc(XRRGetCrtcInfo(display, resources.get(), output_info.crtc), &XRRFreeCrtcInfo);
	if (!crtc)
	{
		Console.Error("(GetRefreshRateFromXRandR) XRRGetCrtcInfo() failed");
		return std::nullopt;
	}
	const XRRCrtcInfo& crtc_info = *crtc;
	if (!resources->modes)
	{
		Console.Error("(GetRefreshRateFromXRandR) Screen resources contain no mode data");
		return std::nullopt;
	}

	const XRRModeInfo* mode = nullptr;
	for (int mode_index = 0; mode_index < resources->nmode; mode_index++)
	{
		const XRRModeInfo& candidate = resources->modes[mode_index];
		if (candidate.id != crtc_info.mode)
			continue;
		mode = &candidate;
		break;
	}
	if (!mode)
	{
		Console.Error("(GetRefreshRateFromXRandR) Failed to look up mode %lu (of %d)",
			static_cast<unsigned long>(crtc_info.mode), resources->nmode);
		return std::nullopt;
	}
	if (mode->dotClock == 0)
	{
		Console.Error("(GetRefreshRateFromXRandR) Modeline has a zero dot clock");
		return std::nullopt;
	}
	if (mode->hTotal == 0)
	{
		Console.Error("(GetRefreshRateFromXRandR) Modeline has a zero horizontal total");
		return std::nullopt;
	}
	if (mode->vTotal == 0)
	{
		Console.Error("(GetRefreshRateFromXRandR) Modeline has a zero vertical total");
		return std::nullopt;
	}
	return static_cast<float>(static_cast<double>(mode->dotClock) /
							  (static_cast<double>(mode->hTotal) * static_cast<double>(mode->vTotal)));
}

#endif // X11_API

std::optional<float> WindowInfo::QueryRefreshRateForWindow(const WindowInfo& window_info)
{
#if defined(X11_API)
	if (window_info.type != WindowInfo::Type::X11)
		return std::nullopt;
	return GetRefreshRateFromXRandR(window_info);
#else
	static_cast<void>(window_info);
	return std::nullopt;
#endif
}

#endif
