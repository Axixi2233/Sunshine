/**
 * @file src/platform/windows/virtual_display_resolution.h
 * @brief Select a SudoVDA target and wait for its active Windows source.
 */
#pragma once

#include "virtual_display.h"

#include <algorithm>
#include <chrono>
#include <span>

namespace VDISPLAY::detail {
  /**
   * @brief Verify that a device interface belongs to the opened SudoVDA node.
   * @param path Device interface path returned by Windows.
   * @param instance PnP device instance of the SudoVDA control handle.
   * @return True only when the instance and hardware ID both match.
   */
  bool matches_driver_interface(const wchar_t *path, DWORD instance);

  /** @brief Compare both halves of a Windows adapter identifier. */
  inline bool same_adapter(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
  }

  /**
   * @brief Match complete hardware IDs from a double-null-terminated SetupAPI list.
   * @param ids REG_MULTI_SZ value on the device node.
   * @return True for either hardware ID supported by the bundled SudoVDA INF.
   */
  inline bool is_sudovda(const wchar_t *ids) {
    for (const auto *id = ids; *id; id += wcslen(id) + 1) {
      if (_wcsicmp(id, L"Root\\SudoMaker\\SudoVDA") == 0 || _wcsicmp(id, L"SudoVDA") == 0) {
        return true;
      }
    }
    return false;
  }

  /**
   * @brief Select one available target, preferring its active source over alternate source paths.
   * @param paths CCD paths from one snapshot.
   * @param adapter Adapter reported by the add request.
   * @param target Target number scoped to that adapter.
   * @param verified Check a mismatched adapter against the opened SudoVDA device.
   * @return A path in the snapshot or nullptr if identity is uncertain.
   */
  template<class Verify>
  const DISPLAYCONFIG_PATH_INFO *select_target(std::span<const DISPLAYCONFIG_PATH_INFO> paths, LUID adapter, UINT32 target, Verify verified) {
    const DISPLAYCONFIG_PATH_INFO *exact {};
    const DISPLAYCONFIG_PATH_INFO *fallback {};
    bool ambiguous {};
    for (const auto &path : paths) {
      const auto &info = path.targetInfo;
      if (info.id != target || !info.targetAvailable) {
        continue;
      }
      if (!same_adapter(adapter, LUID {}) && same_adapter(info.adapterId, adapter)) {
        if (!exact || (path.flags & DISPLAYCONFIG_PATH_ACTIVE)) {
          exact = &path;
        }
      } else if (fallback && same_adapter(info.adapterId, fallback->targetInfo.adapterId)) {
        if (path.flags & DISPLAYCONFIG_PATH_ACTIVE) {
          fallback = &path;
        }
      } else if (!exact && verified(info.adapterId)) {
        ambiguous = fallback != nullptr;
        fallback = &path;
      }
    }
    return exact ? exact : (ambiguous ? nullptr : fallback);
  }

  /** @brief An observed monitor can be active before its GDI source name is ready. */
  struct observation_t {
    display_t display;  ///< Identity from the selected target.
    bool active;  ///< Whether CCD reports an active path.
  };

  /**
   * @brief Poll through the deadline, allowing Windows to finish hot-plug before attempting activation.
   * @param now Monotonic clock.
   * @param sleep_until Wait for the next scheduled probe.
   * @param probe Read the target, including inactive paths after a grace period.
   * @param activate Request the session layout for a verified target.
   * @param diagnose Report the final snapshot only if polling failed.
   * @param restore Revert a provisional activation if the monitor never becomes usable.
   * @return The active monitor with a valid display name, or no result on timeout.
   */
  template<class Now, class Sleep, class Probe, class Activate, class Diagnose, class Restore>
  std::optional<display_t> wait_for_target(Now now, Sleep sleep_until, Probe probe, Activate activate, Diagnose diagnose, Restore restore) {
    using namespace std::chrono_literals;
    const auto start = now();
    const auto deadline = start + 5s;
    auto next_activation = start + 800ms;
    auto interval = 20ms;
    std::string requested_id;
    bool accepted {};
    for (;;) {
      const auto time = now();
      const auto observed = probe(time >= start + 800ms, time >= deadline);
      if (observed && !observed->display.device_id.empty() &&
          (requested_id.empty() || requested_id == observed->display.device_id)) {
        if (observed->active && !observed->display.name.empty()) {
          return observed->display;
        }
        if (!observed->active && !accepted && time >= next_activation && now() < deadline) {
          requested_id = observed->display.device_id;
          accepted = activate(requested_id);
          next_activation = now() + 1s;
          interval = 20ms;
        }
      }
      if (time >= deadline) {
        break;
      }
      sleep_until((std::min) (deadline, now() + interval));
      interval = (std::min) (interval * 2, 320ms);
    }
    diagnose();
    if (!requested_id.empty()) {
      restore();
    }
    return std::nullopt;
  }
}  // namespace VDISPLAY::detail
