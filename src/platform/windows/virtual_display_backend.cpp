/**
 * @file src/platform/windows/virtual_display_backend.cpp
 * @brief Definitions for pluggable Windows virtual display backends.
 */
#include "virtual_display_backend.h"

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

// lib includes
#include <boost/crc.hpp>

// local includes
#include "src/display_device.h"
#include "src/logging.h"
#include "utf_utils.h"
#include "virtual_display.h"

namespace VDISPLAY {
  using namespace std::literals;

  namespace {
    /**
     * @brief Trim leading and trailing ASCII whitespace from a string view.
     *
     * @param value Input text.
     * @return Trimmed view.
     */
    std::string_view trim_ascii(std::string_view value) {
      while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
        value.remove_prefix(1);
      }
      while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
        value.remove_suffix(1);
      }
      return value;
    }

    /**
     * @brief Compute the CRC-32 checksum used for deterministic SudoVDA monitor UUID seeds.
     *
     * @param input Bytes to hash.
     * @return CRC-32 checksum.
     */
    uint32_t calculate_crc32(const std::string &input) {
      boost::crc_32_type result;
      result.process_bytes(input.data(), input.length());
      return result.checksum();
    }

    /**
     * @brief Sanitize an EDID text field to alphanumeric characters within SudoVDA limits.
     *
     * @param value Input text.
     * @param fallback Fallback string when no alphanumeric characters remain.
     * @return Sanitized string up to 13 characters long.
     */
    std::string sanitize_virtual_display_identity(std::string value, const std::string_view fallback) {
      value.erase(
        std::remove_if(std::begin(value), std::end(value), [](unsigned char c) {
          return !std::isalnum(c);
        }),
        std::end(value)
      );

      if (value.empty()) {
        value = fallback;
      }

      if (value.size() > 13) {
        value.resize(13);
      }

      return value;
    }

    /**
     * @brief Build a deterministic GUID for a SudoVDA virtual monitor.
     *
     * @param request Virtual display request parameters.
     * @return Stable GUID matching the application and topology mode.
     */
    GUID make_sudovda_guid(const backend_request_t &request) {
      const auto mode_suffix {request.exclusive ? "Solo"sv : "Ext"sv};
      const auto seed_source {std::array<std::uint32_t, 4> {
        calculate_crc32("sunshine-vdisplay-0|"s + request.app_id + "|"s + request.app_name + "|"s + request.app_cmd + "|"s + std::string {mode_suffix}),
        calculate_crc32("sunshine-vdisplay-1|"s + request.app_id + "|"s + request.app_name + "|"s + request.app_cmd + "|"s + std::string {mode_suffix}),
        calculate_crc32("sunshine-vdisplay-2|"s + request.app_id + "|"s + request.app_name + "|"s + request.app_cmd + "|"s + std::string {mode_suffix}),
        calculate_crc32("sunshine-vdisplay-3|"s + request.app_id + "|"s + request.app_name + "|"s + request.app_cmd + "|"s + std::string {mode_suffix}),
      }};

      std::array<std::uint8_t, 16> bytes {};
      std::memcpy(bytes.data(), seed_source.data(), bytes.size());
      bytes[6] = static_cast<std::uint8_t>((bytes[6] & 0x0F) | 0x40);
      bytes[8] = static_cast<std::uint8_t>((bytes[8] & 0x3F) | 0x80);

      GUID guid {};
      std::memcpy(&guid, bytes.data(), sizeof(guid));
      return guid;
    }

    /**
     * @brief Enumerate stable device IDs of currently active Windows displays.
     *
     * @return List of active display device IDs.
     */
    std::vector<std::string> enumerate_active_display_device_ids() {
      const auto devices {display_device::enumerate_devices()};
      std::vector<std::string> active_device_ids;
      active_device_ids.reserve(devices.size());

      for (const auto &device : devices) {
        if (device.m_info.has_value()) {
          active_device_ids.emplace_back(device.m_device_id);
        }
      }

      return active_device_ids;
    }

    /**
     * @brief Format a range of display device IDs for diagnostic logging.
     *
     * @tparam Range Iterable range of strings.
     * @param device_ids Device IDs to format.
     * @return Comma-separated bracketed string.
     */
    template<typename Range>
    std::string format_device_ids(const Range &device_ids) {
      std::string formatted {"["};
      auto first = true;

      for (const auto &device_id : device_ids) {
        if (!first) {
          formatted += ", ";
        }

        formatted += device_id;
        first = false;
      }

      formatted += "]";
      return formatted;
    }

    /**
     * @brief Format enumerated display devices for diagnostic logging.
     *
     * @param devices Available display devices.
     * @return Summary string listing device IDs, friendly names, display names, and active status.
     */
    std::string format_available_displays(const display_device::EnumeratedDeviceList &devices) {
      std::string formatted {"["};
      bool first = true;
      for (const auto &device : devices) {
        if (!first) {
          formatted += ", ";
        }
        formatted += device.m_device_id;
        if (!device.m_friendly_name.empty()) {
          formatted += " (" + device.m_friendly_name + ")";
        }
        if (!device.m_display_name.empty()) {
          formatted += " " + device.m_display_name;
        }
        formatted += device.m_info.has_value() ? " active" : " inactive";
        first = false;
      }
      formatted += "]";
      return formatted;
    }

    /**
     * @brief Reactivate only outputs lost during SudoVDA hot-plug, preserving the extended layout.
     *
     * @param previously_active_device_ids Active outputs before adding the virtual target.
     * @param virtual_device_id Newly resolved virtual display.
     */
    void restore_extended_virtual_display_topology(const std::vector<std::string> &previously_active_device_ids, const std::string &virtual_device_id) {
      std::set<std::string> pending_devices;
      for (const auto &device_id : previously_active_device_ids) {
        if (!device_id.empty() && device_id != virtual_device_id) {
          pending_devices.emplace(device_id);
        }
      }

      for (const auto &id : enumerate_active_display_device_ids()) {
        pending_devices.erase(id);
      }
      if (pending_devices.empty()) {
        return;
      }

      BOOST_LOG(info) << "Restoring extended display topology for virtual display ["sv << virtual_device_id << "] with previous active devices "sv << format_device_ids(previously_active_device_ids);

      for (const auto &device_id : pending_devices) {
        if (!display_device::ensure_device_active(device_id)) {
          BOOST_LOG(warning) << "Failed to immediately reactivate display device ["sv << device_id << "] while preparing extended virtual display mode."sv;
        }
      }

      auto retry_interval = 20ms;
      while (retry_interval <= 640ms) {
        const auto active_device_ids {enumerate_active_display_device_ids()};
        for (const auto &id : active_device_ids) {
          pending_devices.erase(id);
        }

        if (pending_devices.empty()) {
          BOOST_LOG(info) << "Extended virtual display topology restored successfully for ["sv << virtual_device_id << "]."sv;
          return;
        }

        std::this_thread::sleep_for(retry_interval);
        retry_interval *= 2;
      }

      BOOST_LOG(warning) << "Some previously active display devices did not reactivate in time for extended virtual display mode: "sv << format_device_ids(pending_devices);
    }

    /**
     * @brief SudoVDA virtual display backend creating an on-demand virtual monitor per session.
     */
    class sudovda_backend_t final: public backend_interface_t {
    public:
      /**
       * @copydoc backend_interface_t::name
       */
      [[nodiscard]] std::string_view name() const override {
        return "sudovda"sv;
      }

      /**
       * @copydoc backend_interface_t::acquire
       */
      [[nodiscard]] std::optional<acquired_display_t> acquire(const backend_request_t &request) override {
        if (!ensure_driver_ready()) {
          BOOST_LOG(warning) << "Skipping virtual display setup for ["sv << request.app_name << "] because the SudoVDA driver is unavailable."sv;
          return std::nullopt;
        }

        if (!request.adapter_name.empty() && !setRenderAdapterByName(utf_utils::from_utf8(request.adapter_name))) {
          BOOST_LOG(warning) << "SudoVDA could not select render adapter [" << request.adapter_name << "]. Continuing with the driver's current preference.";
        }

        const auto previously_active_device_ids {!request.exclusive ? enumerate_active_display_device_ids() : std::vector<std::string> {}};
        const bool captured_initial_snapshot {display_device::snapshot_initial_configuration()};
        const auto guid {make_sudovda_guid(request)};

        const auto mode_suffix {request.exclusive ? "Solo"sv : "Ext"sv};
        const auto device_name {sanitize_virtual_display_identity(request.app_name, "Sunshine"sv)};
        const auto serial_number {sanitize_virtual_display_identity(request.app_id + std::string {mode_suffix}, "VirtualDisp"sv)};
        const auto display {createVirtualDisplay(serial_number.c_str(), device_name.c_str(), request.width, request.height, request.refresh_rate, guid, request.exclusive)};
        if (!display) {
          if (captured_initial_snapshot) {
            display_device::revert_configuration(true);
          }
          return std::nullopt;
        }

        const auto &[device_id, display_name] = *display;
        const auto status = changeDisplaySettings(utf_utils::from_utf8(display_name).c_str(), static_cast<int>(request.width), static_cast<int>(request.height), static_cast<int>(request.refresh_rate));
        if (status != DISP_CHANGE_SUCCESSFUL) {
          BOOST_LOG(warning) << "Could not set temporary virtual display mode for [" << display_name << "], status=" << status;
        }

        if (!request.exclusive) {
          restore_extended_virtual_display_topology(previously_active_device_ids, device_id);
        }

        return acquired_display_t {
          std::string {name()},
          device_id,
          display_name,
          true,
          true,
          [this, guid, display_name]() {
            if (_driver_status == DRIVER_STATUS::OK) {
              if (!removeVirtualDisplay(guid)) {
                BOOST_LOG(warning) << "Failed to remove SudoVDA virtual display ["sv << display_name << "]"sv;
              }
            } else {
              BOOST_LOG(warning) << "Skipping SudoVDA virtual display removal because the driver is no longer available."sv;
            }
          }
        };
      }

      /**
       * @copydoc backend_interface_t::shutdown
       */
      void shutdown() override {
        closeVDisplayDevice();
        _driver_status = DRIVER_STATUS::UNKNOWN;
      }

    private:
      /**
       * @brief Handle watchdog failures by closing the SudoVDA handle.
       */
      void on_watchdog_failed() {
        BOOST_LOG(error) << "Virtual display watchdog failed. Closing the SudoVDA driver handle."sv;
        _driver_status = DRIVER_STATUS::WATCHDOG_FAILED;
        closeVDisplayDevice();
      }

      /**
       * @brief Open the SudoVDA driver and start the watchdog thread when needed.
       *
       * @return True when SudoVDA is ready to create displays.
       */
      bool ensure_driver_ready() {
        if (_driver_status == DRIVER_STATUS::OK) {
          return true;
        }

        _driver_status = openVDisplayDevice();
        if (_driver_status != DRIVER_STATUS::OK) {
          BOOST_LOG(warning) << "Virtual display driver is not ready. Status=" << static_cast<int>(_driver_status);
          return false;
        }

        if (!startPingThread([this]() {
              on_watchdog_failed();
            })) {
          on_watchdog_failed();
          return false;
        }

        return true;
      }

      DRIVER_STATUS _driver_status {DRIVER_STATUS::UNKNOWN};  ///< Last observed SudoVDA driver status.
    };

    sudovda_backend_t &sudovda_backend() {
      static sudovda_backend_t instance;
      return instance;
    }

    external_backend_t &external_backend() {
      static external_backend_t instance;
      return instance;
    }
  }  // namespace

  std::optional<display_device::EnumeratedDevice> find_external_display(
    const display_device::EnumeratedDeviceList &devices,
    const std::string_view configured_id
  ) {
    const auto trimmed {trim_ascii(configured_id)};
    if (trimmed.empty()) {
      return std::nullopt;
    }

    const auto by_id = std::ranges::find_if(devices, [trimmed](const auto &device) {
      return device.m_device_id == trimmed;
    });
    if (by_id != devices.end()) {
      return *by_id;
    }

    const auto by_name = std::ranges::find_if(devices, [trimmed](const auto &device) {
      return !device.m_display_name.empty() && device.m_display_name == trimmed;
    });
    if (by_name != devices.end()) {
      return *by_name;
    }

    return std::nullopt;
  }

  external_backend_t::external_backend_t(enumerate_fn_t enumerate_fn):
      _enumerate_fn(enumerate_fn ? std::move(enumerate_fn) : enumerate_fn_t {display_device::enumerate_devices}) {
  }

  std::string_view external_backend_t::name() const {
    return "external"sv;
  }

  std::optional<acquired_display_t> external_backend_t::acquire(const backend_request_t &request) {
    const auto target_id {trim_ascii(request.external_device_id)};
    if (target_id.empty()) {
      BOOST_LOG(warning) << "External virtual display backend is selected, but virtual_display_device_id is empty."sv;
      return std::nullopt;
    }

    const auto devices {_enumerate_fn()};
    const auto matched {find_external_display(devices, target_id)};
    if (!matched) {
      BOOST_LOG(warning) << "Configured external virtual display ["sv << target_id << "] was not found. Available displays: "sv << format_available_displays(devices);
      return std::nullopt;
    }

    BOOST_LOG(info) << "Selected external virtual display ["sv << matched->m_friendly_name << "] (device_id="sv << matched->m_device_id
                    << ", display_name="sv << (matched->m_display_name.empty() ? "<inactive>"sv : std::string_view {matched->m_display_name})
                    << ", active="sv << (matched->m_info.has_value() ? "true"sv : "false"sv) << ')';

    // Do not activate the display here; display_device::configure_virtual_display() must
    // observe the pre-stream topology first so reverting restores its original inactive state.
    return acquired_display_t {
      std::string {name()},
      matched->m_device_id,
      matched->m_display_name,
      true,
      false,
      {}
    };
  }

  std::string_view to_string(const config::video_t::virtual_display_backend_e backend) {
    using enum config::video_t::virtual_display_backend_e;

    switch (backend) {
      case sudovda:
        return "sudovda"sv;
      case external:
        return "external"sv;
    }

    return "sudovda"sv;
  }

  backend_interface_t &get_backend(const config::video_t::virtual_display_backend_e backend) {
    using enum config::video_t::virtual_display_backend_e;

    switch (backend) {
      case external:
        return external_backend();
      case sudovda:
        return sudovda_backend();
    }

    return sudovda_backend();
  }

  void shutdown_backends() {
    sudovda_backend().shutdown();
    external_backend().shutdown();
  }
}  // namespace VDISPLAY
