/**
 * @file tests/unit/platform/windows/test_virtual_display_backend.cpp
 * @brief Unit tests for pluggable Windows virtual display backends.
 */
#ifdef _WIN32

  // lib includes
  #include <gtest/gtest.h>

  // local includes
  #include "src/platform/windows/virtual_display_backend.h"

namespace {
  using display_device::EnumeratedDevice;
  using display_device::EnumeratedDeviceList;

  /**
   * @brief Build a sample list of active and inactive Windows displays.
   *
   * @return Sample display list containing physical and external virtual monitors.
   */
  EnumeratedDeviceList sample_devices() {
    return {
      {
        .m_device_id = "{physical-primary-id}",
        .m_display_name = R"(\\.\DISPLAY1)",
        .m_friendly_name = "ROG PG279Q",
        .m_info = EnumeratedDevice::Info {.m_primary = true},
      },
      {
        .m_device_id = "{external-vdd-active}",
        .m_display_name = R"(\\.\DISPLAY2)",
        .m_friendly_name = "Virtual Display Driver",
        .m_info = EnumeratedDevice::Info {.m_primary = false},
      },
      {
        .m_device_id = "{external-dummy-inactive}",
        .m_display_name = "",
        .m_friendly_name = "HDMI Dummy Plug",
        .m_info = std::nullopt,
      },
    };
  }

  /** @brief Verify external display matching by device ID, GDI name fallback, and whitespace trimming. */
  TEST(VirtualDisplayBackend, FindsExternalDisplayByIdOrDisplayName) {
    const auto devices {sample_devices()};

    EXPECT_FALSE(VDISPLAY::find_external_display(devices, "").has_value());
    EXPECT_FALSE(VDISPLAY::find_external_display(devices, "   \t\r\n  ").has_value());
    EXPECT_FALSE(VDISPLAY::find_external_display(devices, "{missing-id}").has_value());

    const auto by_id {VDISPLAY::find_external_display(devices, "  {external-vdd-active} \n")};
    ASSERT_TRUE(by_id.has_value());
    EXPECT_EQ(by_id->m_device_id, "{external-vdd-active}");
    EXPECT_EQ(by_id->m_display_name, R"(\\.\DISPLAY2)");

    const auto inactive {VDISPLAY::find_external_display(devices, "{external-dummy-inactive}")};
    ASSERT_TRUE(inactive.has_value());
    EXPECT_EQ(inactive->m_device_id, "{external-dummy-inactive}");
    EXPECT_FALSE(inactive->m_info.has_value());

    const auto by_name {VDISPLAY::find_external_display(devices, R"( \\.\DISPLAY2 )")};
    ASSERT_TRUE(by_name.has_value());
    EXPECT_EQ(by_name->m_device_id, "{external-vdd-active}");
  }

  /** @brief Verify external backend rejects empty or missing targets and acquires active/inactive displays cleanly. */
  TEST(VirtualDisplayBackend, ExternalBackendAcquireLifecycle) {
    const auto devices {sample_devices()};
    VDISPLAY::external_backend_t backend {[devices]() {
      return devices;
    }};

    EXPECT_EQ(backend.name(), "external");

    VDISPLAY::backend_request_t request {};
    request.app_id = "1";
    request.app_name = "Desktop";
    request.width = 1920;
    request.height = 1080;
    request.refresh_rate = 60000;
    request.exclusive = true;

    // Missing target ID fails cleanly.
    request.external_device_id = "   ";
    EXPECT_FALSE(backend.acquire(request).has_value());

    // Unknown target ID fails cleanly.
    request.external_device_id = "{disconnected-dummy}";
    EXPECT_FALSE(backend.acquire(request).has_value());

    // Inactive display is accepted without mutating topology ahead of configure_virtual_display.
    request.external_device_id = "{external-dummy-inactive}";
    const auto inactive_acquired {backend.acquire(request)};
    ASSERT_TRUE(inactive_acquired.has_value());
    EXPECT_EQ(inactive_acquired->backend_name, "external");
    EXPECT_EQ(inactive_acquired->device_id, "{external-dummy-inactive}");
    EXPECT_TRUE(inactive_acquired->display_name.empty());
    EXPECT_TRUE(inactive_acquired->supports_immediate_revert);
    EXPECT_FALSE(inactive_acquired->is_ephemeral);
    EXPECT_FALSE(static_cast<bool>(inactive_acquired->release));

    // Active display matched by GDI display name resolves to its stable device ID.
    request.external_device_id = R"(\\.\DISPLAY2)";
    const auto active_acquired {backend.acquire(request)};
    ASSERT_TRUE(active_acquired.has_value());
    EXPECT_EQ(active_acquired->backend_name, "external");
    EXPECT_EQ(active_acquired->device_id, "{external-vdd-active}");
    EXPECT_EQ(active_acquired->display_name, R"(\\.\DISPLAY2)");
    EXPECT_FALSE(active_acquired->is_ephemeral);
    EXPECT_FALSE(static_cast<bool>(active_acquired->release));
  }

  /** @brief Verify backend naming and singleton lookup match the configuration enum. */
  TEST(VirtualDisplayBackend, BackendRegistryAndNames) {
    using enum config::video_t::virtual_display_backend_e;

    EXPECT_EQ(VDISPLAY::to_string(sudovda), "sudovda");
    EXPECT_EQ(VDISPLAY::to_string(external), "external");
    EXPECT_EQ(VDISPLAY::get_backend(sudovda).name(), "sudovda");
    EXPECT_EQ(VDISPLAY::get_backend(external).name(), "external");
  }
}  // namespace

#endif
