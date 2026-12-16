/**
 * @file third-party/sudovda/sudovda.h
 * @brief SudoVDA device and control requests. Sunshine resolves CCD paths separately.
 */
#pragma once

#include "sudovda-ioctl.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <setupapi.h>

#ifdef __cplusplus
namespace SUDOVDA {
#endif

  /**
   * @brief Open a driver interface and remember its PnP instance for later CCD verification.
   * @param interface_guid Driver interface class.
   * @param instance Receives the device node of the opened interface.
   * @return An open driver handle or INVALID_HANDLE_VALUE.
   */
  static HANDLE OpenDevice(const GUID *interface_guid, DWORD &instance) {
    HDEVINFO device_info_set = SetupDiGetClassDevs(interface_guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (device_info_set == INVALID_HANDLE_VALUE) {
      return INVALID_HANDLE_VALUE;
    }

    HANDLE handle = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA device_interface_data;
    ZeroMemory(&device_interface_data, sizeof(device_interface_data));
    device_interface_data.cbSize = sizeof(device_interface_data);

    for (DWORD index = 0; SetupDiEnumDeviceInterfaces(device_info_set, nullptr, interface_guid, index, &device_interface_data); ++index) {
      DWORD detail_size = 0;
      SetupDiGetDeviceInterfaceDetailA(device_info_set, &device_interface_data, nullptr, 0, &detail_size, nullptr);

      if (detail_size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A)) {
        continue;
      }
      auto *detail = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_A *>(calloc(1, detail_size));
      if (!detail) {
        break;
      }
      detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);

      SP_DEVINFO_DATA node {};
      node.cbSize = sizeof(node);
      if (SetupDiGetDeviceInterfaceDetailA(device_info_set, &device_interface_data, detail, detail_size, &detail_size, &node)) {
        handle = CreateFileA(
          detail->DevicePath,
          GENERIC_READ | GENERIC_WRITE,
          FILE_SHARE_READ | FILE_SHARE_WRITE,
          nullptr,
          OPEN_EXISTING,
          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED | FILE_FLAG_WRITE_THROUGH,
          nullptr
        );

        if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
          instance = node.DevInst;
          free(detail);
          break;
        }
      }

      free(detail);
    }

    SetupDiDestroyDeviceInfoList(device_info_set);
    return handle;
  }

  /** @brief Add a virtual monitor and preserve the Win32 error for the caller on failure. */
  static const bool AddVirtualDisplay(HANDLE device, UINT width, UINT height, UINT refresh_rate, const GUID &monitor_guid, const CHAR *device_name, const CHAR *serial_number, VIRTUAL_DISPLAY_ADD_OUT &output) {
    VIRTUAL_DISPLAY_ADD_PARAMS params {width, height, refresh_rate, monitor_guid, {}, {}};
    strncpy(params.DeviceName, device_name, 13);
    strncpy(params.SerialNumber, serial_number, 13);

    DWORD bytes_returned;
    BOOL success = DeviceIoControl(device, IOCTL_ADD_VIRTUAL_DISPLAY, &params, sizeof(params), &output, sizeof(output), &bytes_returned, nullptr);
    if (!success) {
      const auto error = GetLastError();
      std::cerr << "[SUDOVDA] AddVirtualDisplay failed: " << error << std::endl;
      SetLastError(error);
    }

    return success;
  }

  /** @brief Remove a previously added target by its stable identity. */
  static const bool RemoveVirtualDisplay(HANDLE device, const GUID &monitor_guid) {
    VIRTUAL_DISPLAY_REMOVE_PARAMS params {monitor_guid};
    DWORD bytes_returned;
    BOOL success = DeviceIoControl(device, IOCTL_REMOVE_VIRTUAL_DISPLAY, &params, sizeof(params), nullptr, 0, &bytes_returned, nullptr);
    if (!success) {
      std::cerr << "[SUDOVDA] RemoveVirtualDisplay failed: " << GetLastError() << std::endl;
    }

    return success;
  }

  /** @brief Request a render adapter, leaving the IOCTL error available to the caller. */
  static bool SetRenderAdapter(HANDLE device, const LUID &adapter_luid) {
    VIRTUAL_DISPLAY_SET_RENDER_ADAPTER_PARAMS params {adapter_luid};
    DWORD bytes_returned;
    return DeviceIoControl(device, IOCTL_SET_RENDER_ADAPTER, &params, sizeof(params), nullptr, 0, &bytes_returned, nullptr);
  }

  /** @brief Read the driver heartbeat timeout. */
  static const bool GetWatchdogTimeout(HANDLE device, VIRTUAL_DISPLAY_GET_WATCHDOG_OUT &output) {
    DWORD bytes_returned;
    BOOL success = DeviceIoControl(device, IOCTL_GET_WATCHDOG, nullptr, 0, &output, sizeof(output), &bytes_returned, nullptr);
    if (!success) {
      std::cerr << "[SUDOVDA] GetWatchdogTimeout failed: " << GetLastError() << std::endl;
    }

    return success;
  }

  /** @brief Read the control protocol version. */
  static const bool GetProtocolVersion(HANDLE device, VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT &output) {
    DWORD bytes_returned;
    BOOL success = DeviceIoControl(device, IOCTL_GET_PROTOCOL_VERSION, nullptr, 0, &output, sizeof(output), &bytes_returned, nullptr);
    if (!success) {
      std::cerr << "[SUDOVDA] GetProtocolVersion failed: " << GetLastError() << std::endl;
    }

    return success;
  }

  /** @brief Check major and minimum minor protocol compatibility. */
  static const bool isProtocolCompatible(const SUVDA_PROTOCAL_VERSION &other_version) {
    if (VDAProtocolVersion.Major != other_version.Major) {
      return false;
    }

    return VDAProtocolVersion.Minor <= other_version.Minor;
  }

  /** @brief Verify that the open driver supports the required control protocol. */
  static const bool CheckProtocolCompatible(HANDLE device) {
    VIRTUAL_DISPLAY_GET_PROTOCOL_VERSION_OUT protocol_version;
    return GetProtocolVersion(device, protocol_version) && isProtocolCompatible(protocol_version.Version);
  }

  /** @brief Send a heartbeat to keep session monitors alive. */
  static const bool PingDriver(HANDLE device) {
    DWORD bytes_returned;
    BOOL success = DeviceIoControl(device, IOCTL_DRIVER_PING, nullptr, 0, nullptr, 0, &bytes_returned, nullptr);
    if (!success) {
      std::cerr << "[SUDOVDA] PingDriver failed: " << GetLastError() << std::endl;
    }

    return success;
  }

#ifdef __cplusplus
}  // namespace SUDOVDA
#endif
