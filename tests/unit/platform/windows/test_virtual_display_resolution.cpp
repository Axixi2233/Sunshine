/**
 * @file tests/unit/platform/windows/test_virtual_display_resolution.cpp
 * @brief Exercise SudoVDA resolution and rollback without touching the host display configuration.
 */
#ifdef _WIN32
  #include "../../../tests_common.h"
  #include "src/platform/windows/virtual_display_resolution.h"
  #include "src/utility.h"

  #include <array>
  #include <setupapi.h>
  #include <sudovda/sudovda-ioctl.h>
  #include <vector>

  // Instantiate the Windows display adapter interface GUID in this translation unit.
  #include <initguid.h>
  #include <ntddvdeo.h>

namespace {
  using namespace std::chrono_literals;
  using VDISPLAY::detail::observation_t;
  using VDISPLAY::detail::select_target;

  /** @brief Construct a synthetic path to the same target number on different adapters. */
  DISPLAYCONFIG_PATH_INFO make_path(LUID adapter, bool active = true) {
    DISPLAYCONFIG_PATH_INFO result {};
    result.targetInfo.adapterId = adapter;
    result.targetInfo.id = 256;
    result.targetInfo.targetAvailable = TRUE;
    result.flags = active ? DISPLAYCONFIG_PATH_ACTIVE : 0;
    return result;
  }

  TEST(VirtualDisplayResolution, HardwareIdRequiresAnExactInfEntry) {
    EXPECT_TRUE(VDISPLAY::detail::is_sudovda(L"ROOT\\SUDOMAKER\\SUDOVDA\0"));
    EXPECT_TRUE(VDISPLAY::detail::is_sudovda(L"OTHER\0SudoVDA\0"));
    EXPECT_FALSE(VDISPLAY::detail::is_sudovda(L"ROOT\\DISPLAY\\0000\0AnotherSudoVDA\0SudoVDABeta\0"));
    EXPECT_FALSE(VDISPLAY::detail::is_sudovda(L""));
  }

  /** @brief Read-only integration check for hosts with SudoVDA and other display adapters. */
  TEST(VirtualDisplayResolution, MatchesOnlyTheInstalledDriverInstance) {
    constexpr DWORD flags = DIGCF_DEVICEINTERFACE | DIGCF_PRESENT;
    const auto controls = SetupDiGetClassDevsW(&SUDOVDA::SUVDA_INTERFACE_GUID, nullptr, nullptr, flags);
    ASSERT_NE(controls, INVALID_HANDLE_VALUE);
    const auto close_controls = util::fail_guard([&]() {
      SetupDiDestroyDeviceInfoList(controls);
    });
    SP_DEVINFO_DATA ctl {};
    ctl.cbSize = sizeof(ctl);
    if (!SetupDiEnumDeviceInfo(controls, 0, &ctl)) {
      ASSERT_EQ(GetLastError(), ERROR_NO_MORE_ITEMS);
      GTEST_SKIP() << "SudoVDA is not installed.";
    }

    const auto adapters = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_DISPLAY_ADAPTER, nullptr, nullptr, flags);
    ASSERT_NE(adapters, INVALID_HANDLE_VALUE);
    const auto close_adapters = util::fail_guard([&]() {
      SetupDiDestroyDeviceInfoList(adapters);
    });
    SP_DEVICE_INTERFACE_DATA iface {};
    iface.cbSize = sizeof(iface);
    bool found {};
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(adapters, nullptr, &GUID_DEVINTERFACE_DISPLAY_ADAPTER, i, &iface); ++i) {
      DWORD bytes {};
      SetupDiGetDeviceInterfaceDetailW(adapters, &iface, nullptr, 0, &bytes, nullptr);
      ASSERT_GE(bytes, sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W));
      std::vector<BYTE> buffer(bytes);
      auto *info = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buffer.data());
      info->cbSize = sizeof(*info);
      SP_DEVINFO_DATA node {};
      node.cbSize = sizeof(node);
      ASSERT_TRUE(SetupDiGetDeviceInterfaceDetailW(adapters, &iface, info, bytes, nullptr, &node));
      const bool expected = ctl.DevInst == node.DevInst;
      EXPECT_EQ(VDISPLAY::detail::matches_driver_interface(info->DevicePath, ctl.DevInst), expected);
      found |= expected;
    }
    EXPECT_TRUE(found);
  }

  TEST(VirtualDisplayResolution, ExactTargetWinsEvenIfInactive) {
    const LUID adapter {4, 7};
    auto paths = std::array {make_path({4, 6}), make_path({3, 7}), make_path(adapter, false), make_path(adapter)};
    const auto verify = [](LUID) {
      return true;
    };
    EXPECT_EQ(select_target(paths, adapter, 256, verify), &paths[3]);
    paths[3].targetInfo.targetAvailable = FALSE;
    EXPECT_EQ(select_target(paths, adapter, 256, verify), &paths[2]);
    EXPECT_EQ(select_target(paths, adapter, 257, verify), nullptr);
  }

  TEST(VirtualDisplayResolution, FallbackRequiresOneVerifiedTargetNotOneSource) {
    auto paths = std::array {make_path({1, 0}), make_path({2, 0}, false), make_path({2, 0})};
    paths[2].sourceInfo.id = 2;
    EXPECT_EQ(select_target(paths, {}, 256, [](LUID id) {
                return id.LowPart == 2;
              }),
              &paths[2]);
    EXPECT_EQ(select_target(paths, {8, 0}, 256, [](LUID) {
                return true;
              }),
              nullptr);
    EXPECT_EQ(select_target(paths, {}, 256, [](LUID) {
                return false;
              }),
              nullptr);
  }

  /** @brief Script hot-plug events against a deterministic clock. */
  class VirtualDisplayWait: public testing::Test {
  protected:
    std::chrono::steady_clock::time_point now {};  ///< Current simulated time.
    int attempts {};  ///< Requests for temporary activation.
    int restores {};  ///< Requests for immediate layout restoration.
    int diagnostics {};  ///< Failure snapshots emitted before restore.
    int final_checks {};  ///< Inspections at the deadline.
    int failures {};  ///< Number of transient activation failures.

    /** @brief Resolve a scripted sequence of CCD observations with the production retry policy. */
    template<class Probe>
    auto run_probe(Probe probe) {
      return VDISPLAY::detail::wait_for_target(
        [&]() {
          return now;
        },
        [&](auto next) {
          EXPECT_GT(next, now);
          now = next;
        },
        [&](bool all, bool final) -> std::optional<observation_t> {
          final_checks += final;
          EXPECT_EQ(all, now.time_since_epoch() >= 800ms);
          return probe(all);
        },
        [&](const std::string &id) {
          EXPECT_EQ(id, "virtual");
          return ++attempts > failures;
        },
        [&]() {
          ++diagnostics;
        },
        [&]() {
          EXPECT_EQ(diagnostics, 1);
          ++restores;
        }
      );
    }
  };

  TEST_F(VirtualDisplayWait, ActiveImmediately) {
    const auto result = run_probe([](bool) {
      return observation_t {{"virtual", "DISPLAY2"}, true};
    });
    ASSERT_TRUE(result);
    EXPECT_EQ(result->name, "DISPLAY2");
    EXPECT_EQ(now.time_since_epoch(), 0ms);
    EXPECT_EQ(attempts, 0);
    EXPECT_EQ(restores, 0);
  }

  TEST_F(VirtualDisplayWait, InspectsTheLastIntervalBeforeRemovingTarget) {
    const auto result = run_probe([&](bool) {
      return observation_t {{"virtual", now.time_since_epoch() < 5s ? "" : "DISPLAY3"}, true};
    });
    ASSERT_TRUE(result);
    EXPECT_EQ(result->name, "DISPLAY3");
    EXPECT_EQ(final_checks, 1);
    EXPECT_EQ(diagnostics, 0);
    EXPECT_EQ(attempts, 0);
    EXPECT_EQ(restores, 0);
  }

  TEST_F(VirtualDisplayWait, WaitsForGraceBeforeActivating) {
    EXPECT_TRUE(run_probe([&](bool all) {
      if (attempts) {
        EXPECT_GE(now.time_since_epoch(), 800ms);
        return observation_t {{"virtual", "DISPLAY4"}, true};
      }
      EXPECT_EQ(all, now.time_since_epoch() >= 800ms);
      return observation_t {{"virtual", ""}, false};
    }));
    EXPECT_EQ(attempts, 1);
    EXPECT_EQ(diagnostics, 0);
  }

  TEST_F(VirtualDisplayWait, RetriesFailedActivationAndWaitsForName) {
    failures = 1;
    const auto result = run_probe([&](bool all) -> std::optional<observation_t> {
      if (!all) {
        return std::nullopt;
      }
      return observation_t {{"virtual", now.time_since_epoch() >= 3s ? "DISPLAY4" : ""}, attempts >= 2};
    });
    ASSERT_TRUE(result);
    EXPECT_EQ(result->device_id, "virtual");
    EXPECT_EQ(attempts, 2);
    EXPECT_EQ(restores, 0);
  }

  TEST_F(VirtualDisplayWait, RejectsTargetReplacementAndRestoresBeforeCleanup) {
    const auto result = run_probe([&](bool) {
      return attempts ? observation_t {{"physical", "DISPLAY1"}, true} : observation_t {{"virtual", ""}, false};
    });
    EXPECT_FALSE(result);
    EXPECT_EQ(attempts, 1);
    EXPECT_EQ(restores, 1);
    EXPECT_EQ(final_checks, 1);
  }

  TEST_F(VirtualDisplayWait, NoIdentityNeverChangesTopology) {
    EXPECT_FALSE(run_probe([](bool) {
      return observation_t {{"", "DISPLAY1"}, false};
    }));
    EXPECT_EQ(attempts, 0);
    EXPECT_EQ(restores, 0);
    EXPECT_EQ(now.time_since_epoch(), 5s);
  }

  TEST_F(VirtualDisplayWait, ActivationFailuresAreRateLimited) {
    failures = 100;
    EXPECT_FALSE(run_probe([](bool) {
      return observation_t {{"virtual", ""}, false};
    }));
    EXPECT_GT(attempts, 1);
    EXPECT_LE(attempts, 5);
    EXPECT_EQ(restores, 1);
  }
}  // namespace
#endif
