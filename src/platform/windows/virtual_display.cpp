/**
 * @file src/platform/windows/virtual_display.cpp
 * @brief Minimal SudoVDA virtual display helpers for Sunshine.
 */
#include "virtual_display.h"

#include "misc.h"
#include "src/display_device.h"
#include "src/logging.h"
#include "src/utility.h"
#include "utf_utils.h"
#include "virtual_display_resolution.h"

#include <algorithm>
#include <atomic>
#include <devguid.h>
#include <display_device/windows/win_api_layer.h>
#include <dxgi.h>
#include <format>
#include <setupapi.h>
#include <sudovda/sudovda.h>
#include <thread>
#include <wrl/client.h>

namespace VDISPLAY {
  using namespace SUDOVDA;

  bool detail::matches_driver_interface(const wchar_t *path, DWORD instance) {
    const auto devices = SetupDiCreateDeviceInfoList(nullptr, nullptr);
    if (devices == INVALID_HANDLE_VALUE) {
      return false;
    }
    const auto cleanup = util::fail_guard([devices]() {
      SetupDiDestroyDeviceInfoList(devices);
    });
    SP_DEVICE_INTERFACE_DATA iface {};
    iface.cbSize = sizeof(iface);
    if (!SetupDiOpenDeviceInterfaceW(devices, path, 0, &iface)) {
      return false;
    }

    // SetupAPI supplies the owning node during the size query, without parsing the symbolic link.
    SP_DEVINFO_DATA node {};
    node.cbSize = sizeof(node);
    DWORD size {};
    SetupDiGetDeviceInterfaceDetailW(devices, &iface, nullptr, 0, &size, &node);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || node.DevInst != instance) {
      return false;
    }
    wchar_t ids[512] {};
    DWORD type {};
    if (!SetupDiGetDeviceRegistryPropertyW(devices, &node, SPDRP_HARDWAREID, &type, reinterpret_cast<BYTE *>(ids), sizeof(ids) - 2 * sizeof(wchar_t), nullptr) || type != REG_MULTI_SZ) {
      return false;
    }
    return detail::is_sudovda(ids);
  }

  namespace {
    std::atomic<HANDLE> DRIVER_HANDLE {INVALID_HANDLE_VALUE};  ///< Open SudoVDA control interface.
    std::atomic<DWORD> driver_instance {};  ///< PnP device node that owns the control interface.

    /** @brief Format both halves of an adapter LUID for correlating driver and CCD observations. */
    std::string adapter_label(LUID adapter) {
      return std::format("{:08X}:{:08X}", static_cast<DWORD>(adapter.HighPart), adapter.LowPart);
    }

    /** @brief Record installed display drivers once per driver open, including GPUs without active outputs. */
    void log_display_drivers() {
      const auto devices = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
      if (devices == INVALID_HANDLE_VALUE) {
        return;
      }
      const auto cleanup = util::fail_guard([devices]() {
        SetupDiDestroyDeviceInfoList(devices);
      });
      SP_DEVINFO_DATA node {};
      node.cbSize = sizeof(node);
      for (DWORD i = 0; SetupDiEnumDeviceInfo(devices, i, &node); ++i) {
        wchar_t name[256] {};
        if (!SetupDiGetDeviceRegistryPropertyW(devices, &node, SPDRP_DEVICEDESC, nullptr, reinterpret_cast<BYTE *>(name), sizeof(name), nullptr)) {
          continue;
        }
        const auto key = SetupDiOpenDevRegKey(devices, &node, DICS_FLAG_GLOBAL, 0, DIREG_DRV, KEY_QUERY_VALUE);
        if (key != INVALID_HANDLE_VALUE) {
          wchar_t version[128] {};
          DWORD size = sizeof(version);
          const auto status = RegGetValueW(key, nullptr, L"DriverVersion", RRF_RT_REG_SZ, nullptr, version, &size);
          RegCloseKey(key);
          BOOST_LOG(info) << "Display driver [" << utf_utils::to_utf8(name) << "] version "
                          << (status == ERROR_SUCCESS ? utf_utils::to_utf8(version) : "unknown");
        }
      }
    }

    /**
     * @brief Verify that a CCD adapter belongs to the exact SudoVDA device we opened.
     * @param adapter CCD target adapter, which can differ from the preferred render GPU.
     * @return True only for the same device node with a supported hardware ID.
     */
    bool is_driver_adapter(LUID adapter) {
      DISPLAYCONFIG_ADAPTER_NAME name {};
      name.header = {DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME, sizeof(name), adapter, 0};
      const auto status = DisplayConfigGetDeviceInfo(&name.header);
      if (status != ERROR_SUCCESS) {
        BOOST_LOG(debug) << "SudoVDA adapter lookup failed for " << adapter_label(adapter) << ": " << status;
        return false;
      }
      return detail::matches_driver_interface(name.adapterDevicePath, driver_instance);
    }

    /**
     * @brief Inspect one CCD snapshot. The shared API queries virtual modes and retries buffer races.
     * @param output Identity returned by the SudoVDA add IOCTL.
     * @param all Include inactive paths.
     * @param diagnostic Collect timeout details on the final probe.
     * @param fallback_logged Suppress duplicate adapter diagnostics during polling.
     * @return The selected target and its current source state, if known.
     */
    std::optional<detail::observation_t> probe_target(const VIRTUAL_DISPLAY_ADD_OUT &output, bool all, std::string *diagnostic, bool &fallback_logged) {
      const display_device::WinApiLayer api;
      const auto data = api.queryDisplayConfig(all ? display_device::QueryType::All : display_device::QueryType::Active);
      if (!data) {
        return std::nullopt;
      }
      const auto *path = detail::select_target(data->m_paths, output.AdapterLuid, output.TargetId, is_driver_adapter);
      if (diagnostic) {
        *diagnostic = std::format("SudoVDA CCD paths={}", data->m_paths.size());
        for (const auto &candidate : data->m_paths) {
          const auto &target = candidate.targetInfo;
          const auto active = candidate.flags & DISPLAYCONFIG_PATH_ACTIVE;
          if (!target.targetAvailable && !active && target.id != output.TargetId) {
            continue;
          }
          *diagnostic += std::format("\nSudoVDA CCD target {}/{} available={} active={} source={}/{}",
                                     adapter_label(target.adapterId), target.id, target.targetAvailable, active,
                                     adapter_label(candidate.sourceInfo.adapterId), candidate.sourceInfo.id);
          if (target.id == output.TargetId) {
            *diagnostic += std::format(" driver_match={}", static_cast<int>(is_driver_adapter(target.adapterId)));
          }
        }
      }
      if (!path) {
        return std::nullopt;
      }
      if (!fallback_logged && !detail::same_adapter(path->targetInfo.adapterId, output.AdapterLuid)) {
        fallback_logged = true;
        BOOST_LOG(info) << "SudoVDA verified adapter fallback " << adapter_label(output.AdapterLuid) << " -> " << adapter_label(path->targetInfo.adapterId) << " target " << output.TargetId;
      }
      const auto id = api.getDeviceId(*path);
      const bool active = (path->flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
      // Resolve by target ID, never reverse-map a possibly shared or stale GDI source name.
      auto name = active && !id.empty() ? api.getDisplayName(*path) : std::string {};
      const auto mapped = !name.empty() ? display_device::map_output_name(id) : std::string {};
      if (diagnostic) {
        *diagnostic += std::format("\nSudoVDA final target lookup id=[{}] raw_source=[{}] mapped_source=[{}] active={}", id, name, mapped, active);
      }
      if (mapped != name) {
        name.clear();
      }
      return detail::observation_t {{id, name}, active};
    }
  }  // namespace

  void closeVDisplayDevice() {
    const auto handle = DRIVER_HANDLE.exchange(INVALID_HANDLE_VALUE);
    driver_instance = 0;
    if (handle != INVALID_HANDLE_VALUE) {
      CloseHandle(handle);
    }
  }

  DRIVER_STATUS openVDisplayDevice() {
    uint32_t retry_interval = 20;
    while (true) {
      DWORD instance {};
      const auto handle = OpenDevice(&SUVDA_INTERFACE_GUID, instance);
      driver_instance = instance;
      DRIVER_HANDLE = handle;
      if (DRIVER_HANDLE != INVALID_HANDLE_VALUE) {
        break;
      }

      if (retry_interval > 320) {
        return DRIVER_STATUS::FAILED;
      }

      retry_interval *= 2;
      Sleep(retry_interval);
    }

    if (!CheckProtocolCompatible(DRIVER_HANDLE)) {
      closeVDisplayDevice();
      return DRIVER_STATUS::VERSION_INCOMPATIBLE;
    }

    log_display_drivers();
    return DRIVER_STATUS::OK;
  }

  bool startPingThread(std::function<void()> fail_cb) {
    if (DRIVER_HANDLE == INVALID_HANDLE_VALUE) {
      return false;
    }

    VIRTUAL_DISPLAY_GET_WATCHDOG_OUT watchdog_out;
    if (!GetWatchdogTimeout(DRIVER_HANDLE, watchdog_out)) {
      return false;
    }

    if (!watchdog_out.Timeout) {
      return true;
    }

    const auto sleep_interval = watchdog_out.Timeout * 1000 / 3;
    std::thread ping_thread([sleep_interval, fail_cb = std::move(fail_cb)]() mutable {
      uint8_t fail_count = 0;
      for (;;) {
        if (!PingDriver(DRIVER_HANDLE)) {
          ++fail_count;
          if (fail_count > 3) {
            fail_cb();
            return;
          }
        } else {
          fail_count = 0;
        }

        Sleep(sleep_interval);
      }
    });

    ping_thread.detach();
    return true;
  }

  bool setRenderAdapterByName(const std::wstring &adapter_name) {
    if (DRIVER_HANDLE == INVALID_HANDLE_VALUE) {
      return false;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    const auto hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
      BOOST_LOG(warning) << "SudoVDA DXGI factory creation failed with HRESULT " << hr;
      return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc;
    for (UINT index = 0; SUCCEEDED(factory->EnumAdapters(index, &adapter)); ++index) {
      if (FAILED(adapter->GetDesc(&desc))) {
        adapter.Reset();
        continue;
      }

      if (std::wstring_view(desc.Description) == std::wstring_view(adapter_name)) {
        const bool accepted = SetRenderAdapter(DRIVER_HANDLE, desc.AdapterLuid);
        const auto status = accepted ? ERROR_SUCCESS : GetLastError();
        BOOST_LOG(info) << "SudoVDA render adapter [" << utf_utils::to_utf8(adapter_name) << "] LUID " << adapter_label(desc.AdapterLuid) << " IOCTL status=" << status;
        return accepted;
      }

      adapter.Reset();
    }

    BOOST_LOG(warning) << "SudoVDA found no DXGI adapter named [" << utf_utils::to_utf8(adapter_name) << "]";
    return false;
  }

  std::optional<display_t> createVirtualDisplay(
    const char *serial_number,
    const char *device_name,
    uint32_t width,
    uint32_t height,
    uint32_t refresh_rate,
    const GUID &guid,
    bool exclusive
  ) {
    if (DRIVER_HANDLE == INVALID_HANDLE_VALUE) {
      BOOST_LOG(error) << "SudoVDA virtual display creation requires an open driver handle.";
      return {};
    }

    VIRTUAL_DISPLAY_ADD_OUT output {};
    if (!AddVirtualDisplay(DRIVER_HANDLE, width, height, refresh_rate, guid, device_name, serial_number, output)) {
      const auto winerr = GetLastError();
      BOOST_LOG(error) << "SudoVDA rejected virtual display creation. Win32 error: " << winerr;
      return {};
    }

    using clock = std::chrono::steady_clock;
    const auto started = clock::now();
    BOOST_LOG(info) << "SudoVDA added target " << adapter_label(output.AdapterLuid) << "/" << output.TargetId
                    << " mode=" << width << "x" << height << "@" << refresh_rate << "mHz";
    auto cleanup = util::fail_guard([&guid]() {
      if (!removeVirtualDisplay(guid)) {
        BOOST_LOG(warning) << "Could not remove the virtual display after enumeration failed.";
      }
    });
    bool fallback_logged {};
    std::string diagnostic {"SudoVDA final CCD query failed."};
    const auto result = detail::wait_for_target(
      clock::now,
      [](auto time) {
        std::this_thread::sleep_until(time);
      },
      [&](bool all, bool final) {
        return probe_target(output, all, final ? &diagnostic : nullptr, fallback_logged);
      },
      [exclusive](const std::string &id) {
        const bool activated = display_device::ensure_device_active(id, exclusive);
        BOOST_LOG(info) << "SudoVDA temporary activation for " << id << " exclusive=" << exclusive << " succeeded=" << activated;
        return activated;
      },
      [&diagnostic]() {
        BOOST_LOG(warning) << diagnostic;
      },
      []() {
        display_device::revert_configuration(true);
      }
    );
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - started).count();
    if (!result) {
      BOOST_LOG(error) << "SudoVDA target " << adapter_label(output.AdapterLuid) << "/" << output.TargetId
                       << " did not resolve to an active display after " << elapsed << "ms.";
      return std::nullopt;
    }
    cleanup.disable();
    BOOST_LOG(info) << "SudoVDA target " << output.TargetId << " ready as " << result->name << " after " << elapsed << "ms.";
    return result;
  }

  bool removeVirtualDisplay(const GUID &guid) {
    return DRIVER_HANDLE != INVALID_HANDLE_VALUE && SUDOVDA::RemoveVirtualDisplay(DRIVER_HANDLE, guid);
  }

  LONG changeDisplaySettings(const wchar_t *device_name, int width, int height, int refresh_rate) {
    LONG result {ERROR_INVALID_PARAMETER};
    platf::run_on_input_desktop([&]() {
      DEVMODEW device_mode {};
      device_mode.dmSize = sizeof(device_mode);

      if (!EnumDisplaySettingsW(device_name, ENUM_CURRENT_SETTINGS, &device_mode)) {
        result = ERROR_INVALID_PARAMETER;
        return;
      }

      DWORD target_refresh_rate = refresh_rate / 1000;
      DWORD fallback_refresh_rate = target_refresh_rate;

      if (refresh_rate % 1000) {
        if (refresh_rate % 1000 >= 900) {
          ++target_refresh_rate;
        } else {
          ++fallback_refresh_rate;
        }
      } else if (fallback_refresh_rate > 1) {
        --fallback_refresh_rate;
      }

      device_mode.dmPelsWidth = width;
      device_mode.dmPelsHeight = height;
      device_mode.dmDisplayFrequency = target_refresh_rate;
      device_mode.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;

      result = ChangeDisplaySettingsExW(device_name, &device_mode, nullptr, 0, nullptr);
      if (result == ERROR_SUCCESS) {
        return;
      }

      device_mode.dmDisplayFrequency = fallback_refresh_rate;
      result = ChangeDisplaySettingsExW(device_name, &device_mode, nullptr, 0, nullptr);
    });
    return result;
  }
}  // namespace VDISPLAY
