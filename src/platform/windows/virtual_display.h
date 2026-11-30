/**
 * @file src/platform/windows/virtual_display.h
 * @brief Minimal SudoVDA virtual display helpers for Sunshine.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include <windows.h>

namespace VDISPLAY {
  enum class DRIVER_STATUS {
    UNKNOWN = 1,
    OK = 0,
    FAILED = -1,
    VERSION_INCOMPATIBLE = -2,
    WATCHDOG_FAILED = -3,
  };

  void closeVDisplayDevice();
  DRIVER_STATUS openVDisplayDevice();
  bool startPingThread(std::function<void()> fail_cb);
  bool setRenderAdapterByName(const std::wstring &adapter_name);
  /**
   * @brief Add a virtual target and resolve its Windows display name, removing it if enumeration times out.
   * @param serial_number Display identity used for EDID serial.
   * @param device_name Display name used for EDID.
   * @param width Initial width in pixels.
   * @param height Initial height in pixels.
   * @param refresh_rate Initial refresh rate in millihertz.
   * @param guid Stable identity for removal.
   * @return Windows display name, or an empty name on failure.
   */
  std::wstring createVirtualDisplay(
    const char *serial_number,
    const char *device_name,
    uint32_t width,
    uint32_t height,
    uint32_t refresh_rate,
    const GUID &guid
  );
  bool removeVirtualDisplay(const GUID &guid);
  LONG changeDisplaySettings(const wchar_t *device_name, int width, int height, int refresh_rate);
  bool setDisplayHDRByName(const wchar_t *display_name, bool enable_advanced_color);
}  // namespace VDISPLAY
