/**
 * @file tests/unit/test_config_defaults.cpp
 * @brief Regression tests for Sunshine's aggregate configuration defaults.
 */

// lib includes
#include <gtest/gtest.h>

// local includes
#include "src/config.h"
#include "src/remote_play_settings.h"

namespace {
  TEST(ConfigDefaults, VirtualDisplayIsOptIn) {
    EXPECT_FALSE(config::video.virtual_display_enabled);
    EXPECT_EQ(config::video.virtual_display_mode, 1);
    EXPECT_EQ(config::video.virtual_display_backend, config::video_t::virtual_display_backend_e::sudovda);
    EXPECT_TRUE(config::video.virtual_display_device_id.empty());
  }

  /** @brief Verify parsing of virtual display backend and external target configuration options. */
  TEST(ConfigDefaults, ParsesVirtualDisplayBackendSettings) {
    struct restore_guard_t {
      config::video_t video {config::video};
      config::audio_t audio {config::audio};
      config::stream_t stream {config::stream};
      config::nvhttp_t nvhttp {config::nvhttp};
      config::input_t input {config::input};
      config::sunshine_t sunshine {config::sunshine};
      decltype(config::modified_config_settings) modified {config::modified_config_settings};

      ~restore_guard_t() {
        config::video = video;
        config::audio = audio;
        config::stream = stream;
        config::nvhttp = nvhttp;
        config::input = input;
        config::sunshine = sunshine;
        config::modified_config_settings = modified;
      }
    } restore;

    config::stream.file_apps = SUNSHINE_SOURCE_DIR "/tests/unit/test_config_defaults.cpp";

    config::apply_config_for_test("virtual_display_backend = external\nvirtual_display_device_id = {ext-vdd-1}\n");
    EXPECT_EQ(config::video.virtual_display_backend, config::video_t::virtual_display_backend_e::external);
    EXPECT_EQ(config::video.virtual_display_device_id, "{ext-vdd-1}");

    config::apply_config_for_test("virtual_display_backend = unknown_backend\n");
    EXPECT_EQ(config::video.virtual_display_backend, config::video_t::virtual_display_backend_e::sudovda);

    config::apply_config_for_test("virtual_display_backend = sudovda\n");
    EXPECT_EQ(config::video.virtual_display_backend, config::video_t::virtual_display_backend_e::sudovda);
  }

  /** @brief Verify Web UI saves hot-apply virtual display settings and reset omitted defaults. */
  TEST(ConfigDefaults, HotAppliesVirtualDisplaySettingsOnSave) {
    struct restore_guard_t {
      config::virtual_display_settings_t saved {config::virtual_display_settings()};
      ~restore_guard_t() {
        config::video.virtual_display_enabled = saved.enabled;
        config::video.virtual_display_mode = saved.mode;
        config::video.virtual_display_backend = saved.backend;
        config::video.virtual_display_device_id = saved.device_id;
      }
    } restore;

    config::apply_virtual_display_settings(config::parse_config(
      "virtual_display_enabled = enabled\n"
      "virtual_display_mode = 2\n"
      "virtual_display_backend = external\n"
      "virtual_display_device_id = {ext-hot-1}\n"
    ));
    auto current {config::virtual_display_settings()};
    EXPECT_TRUE(current.enabled);
    EXPECT_EQ(current.mode, 2);
    EXPECT_EQ(current.backend, config::video_t::virtual_display_backend_e::external);
    EXPECT_EQ(current.device_id, "{ext-hot-1}");

    // Switching back to defaults omits keys from sunshine.conf; hot-apply must reset them.
    config::apply_virtual_display_settings(config::parse_config(
      "virtual_display_device_id = {ext-hot-1}\n"
    ));
    current = config::virtual_display_settings();
    EXPECT_FALSE(current.enabled);
    EXPECT_EQ(current.mode, 1);
    EXPECT_EQ(current.backend, config::video_t::virtual_display_backend_e::sudovda);
    EXPECT_EQ(current.device_id, "{ext-hot-1}");
  }

  /** @brief Verify the default remote-play setting on each platform. */
  TEST(ConfigDefaults, TailcatRemotePlayDefaultsToEnabledOnWindows) {
#ifdef _WIN32
    EXPECT_TRUE(config::sunshine.tailcat_remote_play);
#else
    EXPECT_FALSE(config::sunshine.tailcat_remote_play);
#endif
  }

  /** @brief Verify persisted legacy values override the platform defaults. */
  TEST(ConfigDefaults, ReadsRemotePlaySettingsForNextStart) {
    const auto defaults = config::read_remote_play_settings("");
    EXPECT_EQ(defaults.enabled, config::sunshine_t {}.tailcat_remote_play);
    EXPECT_TRUE(defaults.derp_map.empty());
    const auto saved = config::read_remote_play_settings("tailcat_remote_play = Off\ntailcat_derp_map = https://example.test/derpmap.json\n");
    EXPECT_FALSE(saved.enabled);
    EXPECT_EQ(saved.derp_map, "https://example.test/derpmap.json");
  }

  /** @brief Verify selective settings writes preserve comments and multiline options. */
  TEST(ConfigDefaults, UpdatesOnlyRemotePlaySettings) {
    const std::string unrelated = "# Original comment\r\nupnp = enabled\r\nglobal_prep_cmd = [\r\n  {\"do\": \"keep this command\"}\r\n]\r\n";
    const auto content = unrelated + "tailcat_remote_play = yes\r\ntailcat_derp_map = https://example.test/old.json\r\n"
                                     "\r\n   tailcat_remote_play = true\r\n";
    const auto disabled = config::update_remote_play_settings(content, {false, {}});
    EXPECT_EQ(disabled, unrelated + "\r\ntailcat_remote_play = disabled\n");
    EXPECT_EQ(config::update_remote_play_settings(disabled, {false, {}}), disabled);
    EXPECT_FALSE(config::read_remote_play_settings(disabled).enabled);
    EXPECT_TRUE(config::read_remote_play_settings(disabled).derp_map.empty());
    const auto enabled = config::update_remote_play_settings("# Existing comment", {true, "http://relay.test/map.json"});
    EXPECT_EQ(enabled, "# Existing comment\ntailcat_remote_play = enabled\ntailcat_derp_map = http://relay.test/map.json\n");
  }

  /** @brief The File Transfer page preserves existing settings and explicit opt-outs. */
  TEST(ConfigDefaults, ReadsAndUpdatesFileTransferSettings) {
    EXPECT_EQ(config::read_file_transfer_settings("").enabled, config::sunshine_t {}.file_transfer_enabled);
    EXPECT_TRUE(config::decode_file_transfer_paths(R"(["D:\\valid",1])").empty());
    EXPECT_TRUE(config::decode_file_transfer_paths("invalid").empty());
    const std::string other = "# Keep this comment\r\nupnp = enabled\r\n";
    const auto existing = other + "file_transfer_enabled = false\r\nfile_transfer_paths = [\"\", \"D:\\\\Old\"]\r\n";
    EXPECT_FALSE(config::read_file_transfer_settings(existing).enabled);
    EXPECT_EQ(config::read_file_transfer_settings(existing).paths, (std::vector<std::string> {"", "D:\\Old"}));

    const config::file_transfer_settings_t settings {true, {"D:\\接收[#]", "E:\\快捷目录"}};
    const auto updated = config::update_file_transfer_settings(existing, settings);
    EXPECT_TRUE(updated.starts_with(other));
    EXPECT_EQ(config::update_file_transfer_settings(updated, settings), updated);
    EXPECT_TRUE(config::read_file_transfer_settings(updated).enabled);
    EXPECT_EQ(config::read_file_transfer_settings(updated).paths, settings.paths);
  }

  TEST(ConfigDefaults, InputFeaturesMatchDocumentedDefaults) {
    EXPECT_TRUE(config::input.keyboard);
    EXPECT_FALSE(config::input.key_rightalt_to_key_win);
    EXPECT_TRUE(config::input.mouse);
    EXPECT_TRUE(config::input.controller);
    EXPECT_TRUE(config::input.always_send_scancodes);
    EXPECT_TRUE(config::input.high_resolution_scrolling);
    EXPECT_TRUE(config::input.native_pen_touch);
    EXPECT_FALSE(config::input.ds5_back_as_touchpad_click);
  }
}  // namespace
