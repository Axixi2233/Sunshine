/**
 * @file src/platform/windows/virtual_display.h
 * @brief Minimal SudoVDA virtual display helpers for Sunshine.
 */
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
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
  /**
   * @brief Request the preferred rendering adapter and log its LUID and IOCTL result.
   * @param adapter_name DXGI adapter description.
   * @return True if the driver accepted the request.
   */
  bool setRenderAdapterByName(const std::wstring &adapter_name);

  /** @brief Identity and current source of a virtual monitor, resolved from its target path. */
  struct display_t {
    std::string device_id;  ///< Stable libdisplaydevice ID, also available before activation.
    std::string name;  ///< Active GDI display name, empty until Windows assigns a source.
  };

  /**
   * @brief Add a virtual target and resolve its Windows display name, removing it if enumeration times out.
   * @param serial_number Display identity used for EDID serial.
   * @param device_name Display name used for EDID.
   * @param width Initial width in pixels.
   * @param height Initial height in pixels.
   * @param refresh_rate Initial refresh rate in millihertz.
   * @param guid Stable identity for removal.
   * @param exclusive Activate only this display if Windows leaves it inactive.
   * @return The verified display or no value after cleanup on failure.
   */
  std::optional<display_t> createVirtualDisplay(
    const char *serial_number,
    const char *device_name,
    uint32_t width,
    uint32_t height,
    uint32_t refresh_rate,
    const GUID &guid,
    bool exclusive
  );
  bool removeVirtualDisplay(const GUID &guid);
  /**
   * @brief Apply a temporary mode without updating the user's saved display settings.
   * @param device_name Active GDI name.
   * @param width Width in pixels.
   * @param height Height in pixels.
   * @param refresh_rate Refresh rate in millihertz.
   * @return Windows display mode change result.
   */
  LONG changeDisplaySettings(const wchar_t *device_name, int width, int height, int refresh_rate);
}  // namespace VDISPLAY
