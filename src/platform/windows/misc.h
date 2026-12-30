/**
 * @file src/platform/windows/misc.h
 * @brief Miscellaneous declarations for Windows.
 */
#pragma once

// standard includes
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// platform includes
#include <Windows.h>
#include <winnt.h>

namespace platf {
  /**
   * @brief Run filesystem work using the desktop user's privileges in service mode.
   * @param callback Synchronous work to run under the user's token.
   * @throws std::system_error If no desktop token is available or impersonation fails.
   */
  void with_desktop_user(const std::function<void()> &callback);

  /**
   * @brief Return unicast addresses on active Windows adapters for local pairing.
   * @return Numeric IPv4 and IPv6 addresses.
   */
  std::vector<std::string> local_adapter_addresses();

  /**
   * @brief Format a Windows status code as a UTF-8 system message.
   *
   * @param status Native status code returned by the platform API.
   * @return Trimmed message, or an empty string if Windows cannot format it.
   */
  std::string format_system_message(DWORD status);

  /**
   * @brief Write status details to the log.
   *
   * @param prefix Text prefix used when formatting the message.
   * @param status Native status code returned by the platform API.
   */
  void print_status(const std::string_view &prefix, HRESULT status);
  /**
   * @brief Synchronize thread desktop.
   *
   * @return true when the thread desktop was synchronized successfully.
   */
  HDESK syncThreadDesktop();

  /**
   * @brief Run synchronous work on the currently active Windows input desktop.
   *
   * When the calling thread is already attached to the active input desktop (or the input desktop
   * cannot be opened), the callback runs inline on the calling thread. When the active input
   * desktop differs (for example, `Winlogon` on the lock/login screen or a UAC secure desktop
   * while running as `SYSTEM`), the callback executes synchronously on a short-lived worker thread
   * attached to that desktop so display configuration APIs succeed without altering the caller
   * thread's desktop.
   *
   * @param callback Synchronous work to run on the active input desktop.
   */
  void run_on_input_desktop(const std::function<void()> &callback);

  /**
   * @brief Read the current Windows high-resolution performance counter.
   *
   * @return Raw QPC tick value from `QueryPerformanceCounter`.
   */
  int64_t qpc_counter();

  /**
   * @brief Convert the difference between two QPC readings to nanoseconds.
   *
   * @param performance_counter1 Newer performance-counter reading.
   * @param performance_counter2 Older performance-counter reading.
   * @return Duration represented by the difference between two QPC values.
   */
  std::chrono::nanoseconds qpc_time_difference(int64_t performance_counter1, int64_t performance_counter2);

  /**
   * @brief Get file version information from a Windows executable or driver file.
   * @param file_path Path to the file to query.
   * @param version_str Output parameter for version string in format "major.minor.build.revision".
   * @return true if version info was successfully extracted, false otherwise.
   */
  bool getFileVersionInfo(const std::filesystem::path &file_path, std::string &version_str);
}  // namespace platf
