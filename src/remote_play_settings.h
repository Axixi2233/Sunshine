/**
 * @file src/remote_play_settings.h
 * @brief Read and replace the two persisted Remote Play settings.
 */
#pragma once

#include <string>
#include <string_view>

namespace config {
  /**
   * @brief Persisted Remote Play fields exposed on the dedicated Web UI page.
   */
  struct remote_play_settings_t {
    bool enabled;  ///< Whether the Tailcat bridge should start on the next launch.
    std::string derp_map;  ///< Optional DERP map URL for the next launch.
  };

  /**
   * @brief Read Remote Play settings with the same defaults and boolean parsing as startup.
   * @param contents Sunshine configuration file contents.
   * @return Settings to use on the next launch.
   */
  remote_play_settings_t read_remote_play_settings(std::string_view contents);

  /**
   * @brief Update only the Remote Play entries while preserving other configuration text.
   * @param contents Original configuration text.
   * @param settings Remote Play values to persist.
   * @return Updated configuration text.
   */
  std::string update_remote_play_settings(std::string_view contents, const remote_play_settings_t &settings);
}  // namespace config
