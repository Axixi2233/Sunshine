/**
 * @file src/platform/windows/virtual_display_backend.h
 * @brief Pluggable Windows virtual display backends for Sunshine.
 */
#pragma once

// standard includes
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

// lib includes
#include <display_device/types.h>

// local includes
#include "src/config.h"

namespace VDISPLAY {
  /**
   * @brief Parameters required to acquire a virtual display for a streaming session.
   */
  struct backend_request_t {
    std::string app_id;  ///< Application identifier string.
    std::string app_name;  ///< Human-readable application name.
    std::string app_cmd;  ///< Application launch command used for deterministic identity seeds.
    uint32_t width {};  ///< Requested width in pixels.
    uint32_t height {};  ///< Requested height in pixels.
    uint32_t refresh_rate {};  ///< Requested refresh rate in millihertz.
    bool exclusive {};  ///< Whether only the virtual display should remain active.
    std::string adapter_name;  ///< Preferred rendering GPU description.
    std::string external_device_id;  ///< Configured display ID or display name for the external backend.
  };

  /**
   * @brief Handle describing an acquired virtual display and its teardown callback.
   */
  struct acquired_display_t {
    std::string backend_name;  ///< Backend identifier used in logs (e.g. "sudovda", "external").
    std::string device_id;  ///< Stable libdisplaydevice ID for display configuration and capture.
    std::string display_name;  ///< Current GDI display name, or empty if the display is inactive before setup.
    bool supports_immediate_revert {true};  ///< Whether display revert should bypass the configured delay on release.
    bool is_ephemeral {false};  ///< Whether this backend creates and removes the display per session.
    std::function<void()> release;  ///< Optional backend-specific teardown executed after display settings revert.
  };

  /**
   * @brief Abstract interface implemented by Windows virtual display backends.
   */
  class backend_interface_t {
  public:
    /**
     * @brief Destroy the backend interface.
     */
    virtual ~backend_interface_t() = default;

    /**
     * @brief Return the stable identifier for this backend.
     *
     * @return Backend identifier string view.
     */
    [[nodiscard]] virtual std::string_view name() const = 0;

    /**
     * @brief Acquire or prepare a virtual display for a streaming session.
     *
     * @param request Session and configuration parameters for the display.
     * @return Acquired display descriptor, or std::nullopt on failure.
     */
    [[nodiscard]] virtual std::optional<acquired_display_t> acquire(const backend_request_t &request) = 0;

    /**
     * @brief Release any persistent driver resources during Sunshine shutdown.
     */
    virtual void shutdown() {
    }
  };

  /**
   * @brief Match a configured external display target against enumerated Windows display devices.
   *
   * Leading and trailing ASCII whitespace is trimmed before matching. Stable device IDs are
   * matched first; GDI display names (such as `\\.\DISPLAY2`) are accepted as a fallback.
   *
   * @param devices Currently enumerated display devices, including inactive displays.
   * @param configured_id Configured `virtual_display_device_id` value.
   * @return The matched display device, or std::nullopt when empty or not found.
   */
  [[nodiscard]] std::optional<display_device::EnumeratedDevice> find_external_display(
    const display_device::EnumeratedDeviceList &devices,
    std::string_view configured_id
  );

  /**
   * @brief Backend that manages an already-installed virtual monitor or hardware dummy plug.
   */
  class external_backend_t final: public backend_interface_t {
  public:
    /**
     * @brief Callback signature used to enumerate available display devices.
     */
    using enumerate_fn_t = std::function<display_device::EnumeratedDeviceList()>;

    /**
     * @brief Construct an external virtual display backend.
     *
     * @param enumerate_fn Function returning available display devices. Defaults to `display_device::enumerate_devices`.
     */
    explicit external_backend_t(enumerate_fn_t enumerate_fn = {});

    /**
     * @copydoc backend_interface_t::name
     */
    [[nodiscard]] std::string_view name() const override;

    /**
     * @copydoc backend_interface_t::acquire
     */
    [[nodiscard]] std::optional<acquired_display_t> acquire(const backend_request_t &request) override;

  private:
    enumerate_fn_t _enumerate_fn;  ///< Device enumeration callback.
  };

  /**
   * @brief Convert a backend configuration enum to its stable text identifier.
   *
   * @param backend Configured virtual display backend.
   * @return Backend name string view.
   */
  [[nodiscard]] std::string_view to_string(config::video_t::virtual_display_backend_e backend);

  /**
   * @brief Return the singleton backend instance for the selected configuration.
   *
   * @param backend Configured virtual display backend.
   * @return Reference to the backend implementation.
   */
  [[nodiscard]] backend_interface_t &get_backend(config::video_t::virtual_display_backend_e backend);

  /**
   * @brief Shut down all initialized virtual display backends.
   */
  void shutdown_backends();
}  // namespace VDISPLAY
