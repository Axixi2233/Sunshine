/**
 * @file src/display_device.cpp
 * @brief Definitions for display device handling.
 */
// header include
#include "display_device.h"

// standard includes
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <optional>
#include <regex>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <display_device/audio_context_interface.h>
#include <display_device/file_settings_persistence.h>
#include <display_device/json.h>
#include <display_device/retry_scheduler.h>
#include <display_device/settings_manager_interface.h>

// local includes
#include "audio.h"
#include "platform/common.h"
#include "rtsp.h"

// platform-specific includes
#ifdef _WIN32
  #include "platform/windows/misc.h"
  #include <display_device/windows/json.h>
  #include <display_device/windows/settings_manager.h>
  #include <display_device/windows/win_api_layer.h>
  #include <display_device/windows/win_display_device.h>
#endif

#ifdef __APPLE__
  #include <display_device/macos/display_power.h>
  #include <display_device/macos/mac_api_layer.h>
  #include <display_device/macos/mac_display_device.h>
  #include <display_device/macos/settings_manager.h>
#endif

namespace display_device {
  namespace {
    constexpr std::chrono::milliseconds DEFAULT_RETRY_INTERVAL {5000};
    constexpr std::chrono::milliseconds VIRTUAL_DISPLAY_SETTLE_DELAY {200};
    constexpr std::chrono::milliseconds VIRTUAL_DISPLAY_API_RETRY_DELAY {200};
    constexpr int MAX_VIRTUAL_DISPLAY_LAYOUT_ATTEMPTS {3};
    constexpr int MAX_VIRTUAL_DISPLAY_API_UNAVAILABLE_RETRIES {20};

    /**
     * @brief Persistence wrapper that remembers whether a settings record is still stored.
     *
     * `revertSettings()` returns success both when the original layout is fully restored and when an
     * unplugged display's settings are intentionally kept. The kept record is the library's signal that
     * another revert is still required: a store leaves the record in place, and a clear removes it.
     */
    class watched_settings_persistence_t: public SettingsPersistenceInterface {
    public:
      /**
       * @brief Wrap a persistence implementation and adopt its current contents.
       * @param inner Persistence implementation that reads and writes the record.
       */
      explicit watched_settings_persistence_t(std::shared_ptr<SettingsPersistenceInterface> inner):
          inner {std::move(inner)} {
        if (const auto loaded {this->inner->load()}; loaded && !loaded->empty()) {
          pending_restores = true;
        }
      }

      /**
       * @copydoc SettingsPersistenceInterface::store
       */
      [[nodiscard]] bool store(const std::vector<std::uint8_t> &data) override {
        if (!inner->store(data)) {
          return false;
        }

        pending_restores = !data.empty();
        return true;
      }

      /**
       * @copydoc SettingsPersistenceInterface::load
       */
      [[nodiscard]] std::optional<std::vector<std::uint8_t>> load() const override {
        return inner->load();
      }

      /**
       * @copydoc SettingsPersistenceInterface::clear
       */
      [[nodiscard]] bool clear() override {
        if (!inner->clear()) {
          return false;
        }

        pending_restores = false;
        return true;
      }

      /**
       * @brief Report whether a settings record is still stored.
       * @return True when a previous store has not been cleared.
       */
      [[nodiscard]] bool has_pending_restores() const {
        return pending_restores;
      }

    private:
      std::shared_ptr<SettingsPersistenceInterface> inner;  ///< Persistence implementation that owns the stored bytes.
      bool pending_restores {false};  ///< True while a non-empty settings record is stored.
    };

    /**
     * @brief A global for the settings manager interface and other settings whose lifetime is managed by `display_device::init(...)`.
     */
    struct {
      std::mutex mutex {};
      std::chrono::milliseconds config_revert_delay {0};
      std::unique_ptr<RetryScheduler<SettingsManagerInterface>> sm_instance {nullptr};
      std::shared_ptr<watched_settings_persistence_t> persistence_watch {};  ///< Observes whether revert left settings stored.
#ifdef SUNSHINE_TESTS
      std::optional<std::chrono::milliseconds> test_retry_interval {};  ///< Override for the revert retry delay.
#endif
    } DD_DATA;

    /**
     * @brief Helper class for capturing audio context when the API demands it.
     *
     * The capture is needed to be done in case some of the displays are going
     * to be deactivated before the stream starts. In this case the audio context
     * will be captured for this display and can be restored once it is turned back.
     */
    class sunshine_audio_context_t: public AudioContextInterface {
    public:
      [[nodiscard]] bool capture() override {
        return context_scheduler.execute([](auto &audio_context) {
          // Explicitly releasing the context first in case it was not release yet so that it can be potentially cleaned up.
          audio_context = boost::none;
          audio_context = audio_context_t {};

          // Always say that we have captured it successfully as otherwise the settings change procedure will be aborted.
          return true;
        });
      }

      [[nodiscard]] bool isCaptured() const override {
        return context_scheduler.execute([](const auto &audio_context) {
          if (audio_context) {
            // In case we still have context we need to check whether it was released or not.
            // If it was released we can pretend that we no longer have it as it will be immediately cleaned up in `capture` method before we acquire new context.
            return !audio_context->released;
          }

          return false;
        });
      }

      void release() override {
        context_scheduler.schedule([](auto &audio_context, auto &stop_token) {
          if (audio_context) {
            audio_context->released = true;

            const auto *audio_ctx_ptr = audio_context->audio_ctx_ref.get();
            if (audio_ctx_ptr && !audio::is_audio_ctx_sink_available(*audio_ctx_ptr) && audio_context->retry_counter > 0) {
              // It is possible that the audio sink is not immediately available after the display is turned on.
              // Therefore, we will hold on to the audio context a little longer, until it is either available
              // or we time out.
              --audio_context->retry_counter;
              return;
            }
          }

          audio_context = boost::none;
          stop_token.requestStop();
        },
                                   SchedulerOptions {.m_sleep_durations = {2s}});
      }

    private:
      struct audio_context_t {
        /**
         * @brief A reference to the audio context that will automatically extend the audio session.
         * @note It is auto-initialized here for convenience.
         */
        decltype(audio::get_audio_ctx_ref()) audio_ctx_ref {audio::get_audio_ctx_ref()};

        /**
         * @brief Will be set to true if the capture was released, but we still have to keep the context around, because the device is not available.
         */
        bool released {false};

        /**
         * @brief How many times to check if the audio sink is available before giving up.
         */
        int retry_counter {15};
      };

      RetryScheduler<boost::optional<audio_context_t>> context_scheduler {std::make_unique<boost::optional<audio_context_t>>(boost::none)};
    };

    /**
     * @brief Convert string to unsigned int.
     * @note For random reason there is std::stoi, but not std::stou...
     * @param value String to be converted
     * @return Parsed unsigned integer.
     */
    unsigned int stou(const std::string &value) {
      unsigned long result {std::stoul(value)};
      if (result > std::numeric_limits<unsigned int>::max()) {
        throw std::out_of_range("stou");
      }
      return (int) result;
    }

#ifdef __APPLE__
    bool is_unsigned_integer(std::string_view value) {
      return !value.empty() && std::ranges::all_of(value, [](unsigned char character) {
        return std::isdigit(character);
      });
    }
#endif

    std::string_view apply_result_name(SettingsManagerInterface::ApplyResult result) {
      using enum SettingsManagerInterface::ApplyResult;

      switch (result) {
        case Ok:
          return "Ok";
        case ApiTemporarilyUnavailable:
          return "ApiTemporarilyUnavailable";
        case DevicePrepFailed:
          return "DevicePrepFailed";
        case PrimaryDevicePrepFailed:
          return "PrimaryDevicePrepFailed";
        case DisplayModePrepFailed:
          return "DisplayModePrepFailed";
        case HdrStatePrepFailed:
          return "HdrStatePrepFailed";
        case PersistenceSaveFailed:
          return "PersistenceSaveFailed";
      }

      return "Unknown";
    }

    /**
     * @brief Parse resolution value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<Resolution> resolution;
     * if (parse_resolution_string("1920x1080", resolution)) {
     *   if (resolution) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_resolution_string(const std::string &input, std::optional<Resolution> &output) {
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex resolution_regex {R"(^(\d+)x(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, resolution_regex)) {
        try {
          output = Resolution {
            stou(match[1].str()),
            stou(match[2].str())
          };
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse resolution string " << trimmed_input << R"(. It must match a "1920x1080" pattern!)";
      }

      return false;
    }

    /**
     * @brief Parse refresh rate value from the string.
     * @param input String to be parsed.
     * @param output Reference to output variable to fill in.
     * @param allow_decimal_point Specify whether the decimal point is allowed or not.
     * @returns True on successful parsing (empty string allowed), false otherwise.
     *
     * @examples
     * std::optional<FloatingPoint> refresh_rate;
     * if (parse_refresh_rate_string("59.95", refresh_rate)) {
     *   if (refresh_rate) {
     *     BOOST_LOG(info) << "Value was specified";
     *   }
     *   else {
     *     BOOST_LOG(info) << "Value was empty";
     *   }
     * }
     * @examples_end
     */
    bool parse_refresh_rate_string(const std::string &input, std::optional<FloatingPoint> &output, const bool allow_decimal_point = true) {
      static const auto is_zero {[](const auto &character) {
        return character == '0';
      }};
      const std::string trimmed_input {boost::algorithm::trim_copy(input)};
      const std::regex refresh_rate_regex {allow_decimal_point ? R"(^(\d+)(?:\.(\d+))?$)" : R"(^(\d+)$)"};

      if (std::smatch match; std::regex_match(trimmed_input, match, refresh_rate_regex)) {
        try {
          // Here we are trimming zeros from the string to possibly reduce out of bounds case
          std::string trimmed_match_1 {boost::algorithm::trim_left_copy_if(match[1].str(), is_zero)};
          if (trimmed_match_1.empty()) {
            trimmed_match_1 = "0"s;  // Just in case ALL the string is full of zeros, we want to leave one
          }

          std::string trimmed_match_2;
          if (allow_decimal_point && match[2].matched) {
            trimmed_match_2 = boost::algorithm::trim_right_copy_if(match[2].str(), is_zero);
          }

          if (!trimmed_match_2.empty()) {
            // We have a decimal point and will have to split it into numerator and denominator.
            // For example:
            //   59.995:
            //     numerator = 59995
            //     denominator = 1000

            // We are essentially removing the decimal point here: 59.995 -> 59995
            const std::string numerator_str {trimmed_match_1 + trimmed_match_2};
            const auto numerator {stou(numerator_str)};

            // Here we are counting decimal places and calculating denominator: 10^decimal_places
            const auto denominator {static_cast<unsigned int>(std::pow(10, trimmed_match_2.size()))};

            output = Rational {numerator, denominator};
          } else {
            // We do not have a decimal point, just a valid number.
            // For example:
            //   60:
            //     numerator = 60
            //     denominator = 1
            output = Rational {stou(trimmed_match_1), 1};
          }
          return true;
        } catch (const std::out_of_range &) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << " (number out of range).";
        } catch (const std::exception &err) {
          BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ":\n"
                           << err.what();
        }
      } else {
        if (trimmed_input.empty()) {
          output = std::nullopt;
          return true;
        }

        BOOST_LOG(error) << "Failed to parse refresh rate string " << trimmed_input << ". Must have a pattern of " << (allow_decimal_point ? R"("123" or "123.456")" : R"("123")") << "!";
      }

      return false;
    }

    /**
     * @brief Parse device preparation option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @returns Parsed device preparation value we need to use.
     *          Empty optional if no preparation nor configuration shall take place.
     *
     * @examples
     * const config::video_t &video_config { config::video };
     * const auto device_prep_option = parse_device_prep_option(video_config);
     * @examples_end
     */
    std::optional<SingleDisplayConfiguration::DevicePreparation> parse_device_prep_option(const config::video_t &video_config) {
      using enum config::video_t::dd_t::config_option_e;
      using enum SingleDisplayConfiguration::DevicePreparation;

      switch (video_config.dd.configuration_option) {
        case verify_only:
          return VerifyOnly;
        case ensure_active:
          return EnsureActive;
        case ensure_primary:
          return EnsurePrimary;
        case ensure_only_display:
          return EnsureOnlyDisplay;
        case disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Parse resolution option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a display config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_resolution_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_resolution_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using resolution_option_e = config::video_t::dd_t::resolution_option_e;

      switch (video_config.dd.resolution_option) {
        case resolution_option_e::automatic:
          {
            if (!session.enable_sops) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution automatically, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else if (session.width >= 0 && session.height >= 0) {
              config.m_resolution = Resolution {
                static_cast<unsigned int>(session.width),
                static_cast<unsigned int>(session.height)
              };
            } else {
              BOOST_LOG(error) << "Resolution provided by client session config is invalid: " << session.width << "x" << session.height;
              return false;
            }
            break;
          }
        case resolution_option_e::manual:
          {
            if (!session.enable_sops) {
              BOOST_LOG(warning) << R"(Sunshine is configured to change resolution manually, but the "Optimize game settings" is not set in the client! Resolution will not be changed.)";
            } else {
              if (!parse_resolution_string(video_config.dd.manual_resolution, config.m_resolution)) {
                BOOST_LOG(error) << "Failed to parse manual resolution string!";
                return false;
              }

              if (!config.m_resolution) {
                BOOST_LOG(error) << "Manual resolution must be specified!";
                return false;
              }
            }
            break;
          }
        case resolution_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse refresh rate option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True on successful parsing, false otherwise.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = parse_refresh_rate_option(video_config, *launch_session, config);
     * @examples_end
     */
    bool parse_refresh_rate_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      using refresh_rate_option_e = config::video_t::dd_t::refresh_rate_option_e;

      switch (video_config.dd.refresh_rate_option) {
        case refresh_rate_option_e::automatic:
          {
            if (session.fps >= 0) {
              config.m_refresh_rate = Rational {static_cast<unsigned int>(session.fps), 1};
            } else {
              BOOST_LOG(error) << "FPS value provided by client session config is invalid: " << session.fps;
              return false;
            }
            break;
          }
        case refresh_rate_option_e::manual:
          {
            if (!parse_refresh_rate_string(video_config.dd.manual_refresh_rate, config.m_refresh_rate)) {
              BOOST_LOG(error) << "Failed to parse manual refresh rate string!";
              return false;
            }

            if (!config.m_refresh_rate) {
              BOOST_LOG(error) << "Manual refresh rate must be specified!";
              return false;
            }
            break;
          }
        case refresh_rate_option_e::disabled:
          break;
      }

      return true;
    }

    /**
     * @brief Parse HDR option from the user configuration and the session information.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @returns Parsed HDR state value we need to switch to.
     *          Empty optional if no action is required.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     * const auto hdr_option = parse_hdr_option(video_config, *launch_session);
     * @examples_end
     */
    std::optional<HdrState> parse_hdr_option(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
      using hdr_option_e = config::video_t::dd_t::hdr_option_e;

      switch (video_config.dd.hdr_option) {
        case hdr_option_e::automatic:
          return session.enable_hdr ? HdrState::Enabled : HdrState::Disabled;
        case hdr_option_e::disabled:
          break;
      }

      return std::nullopt;
    }

    /**
     * @brief Indicates which remapping fields and config structure shall be used.
     */
    enum class remapping_type_e {
      mixed,  ///! Both reseolution and refresh rate may be remapped
      resolution_only,  ///! Only resolution will be remapped
      refresh_rate_only  ///! Only refresh rate will be remapped
    };

    /**
     * @brief Determine the ramapping type from the user config.
     * @param video_config User's video related configuration.
     * @returns Enum value if remapping can be performed, null optional if remapping shall be skipped.
     */
    std::optional<remapping_type_e> determine_remapping_type(const config::video_t &video_config) {
      using dd_t = config::video_t::dd_t;
      const bool auto_resolution {video_config.dd.resolution_option == dd_t::resolution_option_e::automatic};
      const bool auto_refresh_rate {video_config.dd.refresh_rate_option == dd_t::refresh_rate_option_e::automatic};

      if (auto_resolution && auto_refresh_rate) {
        return remapping_type_e::mixed;
      }

      if (auto_resolution) {
        return remapping_type_e::resolution_only;
      }

      if (auto_refresh_rate) {
        return remapping_type_e::refresh_rate_only;
      }

      return std::nullopt;
    }

    /**
     * @brief Enumerates supported contains remapping data parsed from the string options.
     */
    struct parsed_remapping_entry_t {
      std::optional<Resolution> requested_resolution;
      std::optional<FloatingPoint> requested_fps;
      std::optional<Resolution> final_resolution;
      std::optional<FloatingPoint> final_refresh_rate;
    };

    /**
     * @brief Check if resolution is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if resolution is to be mapped, false otherwise.
     */
    bool is_resolution_mapped(const remapping_type_e type) {
      return type == remapping_type_e::resolution_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Check if FPS is to be mapped based on remmaping type.
     * @param type Remapping type to check.
     * @returns True if FPS is to be mapped, false otherwise.
     */
    bool is_fps_mapped(const remapping_type_e type) {
      return type == remapping_type_e::refresh_rate_only || type == remapping_type_e::mixed;
    }

    /**
     * @brief Parse the remapping entry from the config into an internal structure.
     * @param entry Entry to parse.
     * @param type Specify which entry fields should be parsed.
     * @returns Parsed structure or null optional if a necessary field could not be parsed.
     */
    std::optional<parsed_remapping_entry_t> parse_remapping_entry(const config::video_t::dd_t::mode_remapping_entry_t &entry, const remapping_type_e type) {
      parsed_remapping_entry_t result {};

      if (is_resolution_mapped(type) && (!parse_resolution_string(entry.requested_resolution, result.requested_resolution) || !parse_resolution_string(entry.final_resolution, result.final_resolution))) {
        return std::nullopt;
      }

      if (is_fps_mapped(type) && (!parse_refresh_rate_string(entry.requested_fps, result.requested_fps, false) || !parse_refresh_rate_string(entry.final_refresh_rate, result.final_refresh_rate))) {
        return std::nullopt;
      }

      return result;
    }

    /**
     * @brief Remap the the requested display mode based on the config.
     * @param video_config User's video related configuration.
     * @param session Session information.
     * @param config A reference to a config object that will be modified on success.
     * @returns True if the remapping was performed or skipped, false if remapping has failed due to invalid config.
     *
     * @examples
     * const std::shared_ptr<rtsp_stream::launch_session_t> launch_session;
     * const config::video_t &video_config { config::video };
     *
     * SingleDisplayConfiguration config;
     * const bool success = remap_display_mode_if_needed(video_config, *launch_session, config);
     * @examples_end
     */
    bool remap_display_mode_if_needed(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, SingleDisplayConfiguration &config) {
      const auto remapping_type {determine_remapping_type(video_config)};
      if (!remapping_type) {
        return true;
      }

      const auto &remapping_list {[&]() {
        using enum remapping_type_e;

        switch (*remapping_type) {
          case resolution_only:
            return video_config.dd.mode_remapping.resolution_only;
          case refresh_rate_only:
            return video_config.dd.mode_remapping.refresh_rate_only;
          case mixed:
          default:
            return video_config.dd.mode_remapping.mixed;
        }
      }()};

      if (remapping_list.empty()) {
        BOOST_LOG(debug) << "No values are available for display mode remapping.";
        return true;
      }
      BOOST_LOG(debug) << "Trying to remap display modes...";

      const auto entry_to_string {[type = *remapping_type](const config::video_t::dd_t::mode_remapping_entry_t &entry) {
        const bool mapping_resolution {is_resolution_mapped(type)};
        const bool mapping_fps {is_fps_mapped(type)};

        // clang-format off
        return (mapping_resolution ? "  - requested resolution: "s + entry.requested_resolution + "\n" : "") +
               (mapping_fps ?        "  - requested FPS: "s + entry.requested_fps + "\n" : "") +
               (mapping_resolution ? "  - final resolution: "s + entry.final_resolution + "\n" : "") +
               (mapping_fps ?        "  - final refresh rate: "s + entry.final_refresh_rate : "");
        // clang-format on
      }};

      for (const auto &entry : remapping_list) {
        const auto parsed_entry {parse_remapping_entry(entry, *remapping_type)};
        if (!parsed_entry) {
          BOOST_LOG(error) << "Failed to parse remapping entry from:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!parsed_entry->final_resolution && !parsed_entry->final_refresh_rate) {
          BOOST_LOG(error) << "At least one final value must be set for remapping display modes! Entry:\n"
                           << entry_to_string(entry);
          return false;
        }

        if (!session.enable_sops && (parsed_entry->requested_resolution || parsed_entry->final_resolution)) {
          BOOST_LOG(warning) << R"(Skipping remapping entry, because the "Optimize game settings" is not set in the client! Entry:\n)"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed resolution set.
        if (parsed_entry->requested_resolution && parsed_entry->requested_resolution != config.m_resolution) {
          BOOST_LOG(verbose) << "Skipping remapping because requested resolutions do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        // Note: at this point config should already have parsed refresh rate set.
        if (parsed_entry->requested_fps && parsed_entry->requested_fps != config.m_refresh_rate) {
          BOOST_LOG(verbose) << "Skipping remapping because requested FPS do not match! Entry:\n"
                             << entry_to_string(entry);
          continue;
        }

        BOOST_LOG(info) << "Remapping requested display mode. Entry:\n"
                        << entry_to_string(entry);
        if (parsed_entry->final_resolution) {
          config.m_resolution = parsed_entry->final_resolution;
        }
        if (parsed_entry->final_refresh_rate) {
          config.m_refresh_rate = parsed_entry->final_refresh_rate;
        }
        break;
      }

      return true;
    }

#if defined(_WIN32) || defined(__APPLE__)
    /**
     * @brief Create the persistence object shared by the settings manager and the revert loop.
     * @param persistence_filepath File location for saving persistent state.
     * @return Persistence wrapper that reports whether a settings record remains stored.
     */
    std::shared_ptr<watched_settings_persistence_t> make_persistence_watch(const std::filesystem::path &persistence_filepath) {
      auto watch {std::make_shared<watched_settings_persistence_t>(std::make_shared<FileSettingsPersistence>(persistence_filepath))};
      DD_DATA.persistence_watch = watch;
      return watch;
    }
#endif

#if defined(_WIN32) || defined(SUNSHINE_TESTS)
    /**
     * @brief Settings manager wrapper that runs desktop-sensitive Windows display APIs on the active input desktop.
     *
     * When Sunshine runs as a `SYSTEM` service while Windows shows `WinSta0\Winlogon` (login/lock screen)
     * or a UAC secure desktop, `SetDisplayConfig` and `EnumDisplayMonitors` fail from `WinSta0\Default`.
     * Delegating those calls through `runner` ensures they execute on the active input desktop.
     */
    class desktop_synced_settings_manager_t final: public SettingsManagerInterface {
    public:
      using runner_fn_t = std::function<void(const std::function<void()> &)>;  ///< Wrapper that executes synchronous display work on the active input desktop.

      /**
       * @brief Construct a desktop-synchronized wrapper around an existing settings manager.
       *
       * @param inner Underlying settings manager performing display operations.
       * @param runner Execution wrapper that binds desktop-sensitive calls to the active input desktop.
       */
      desktop_synced_settings_manager_t(std::unique_ptr<SettingsManagerInterface> inner, runner_fn_t runner):
          inner {std::move(inner)},
          runner {std::move(runner)} {}

      /**
       * @copydoc SettingsManagerInterface::enumAvailableDevices
       */
      [[nodiscard]] EnumeratedDeviceList enumAvailableDevices() const override {
        return run([this]() {
          return inner->enumAvailableDevices();
        });
      }

      /**
       * @copydoc SettingsManagerInterface::getDisplayName
       */
      [[nodiscard]] std::string getDisplayName(const std::string &device_id) const override {
        return inner->getDisplayName(device_id);
      }

      /**
       * @copydoc SettingsManagerInterface::applySettings
       */
      [[nodiscard]] ApplyResult applySettings(const SingleDisplayConfiguration &config) override {
        return run([this, &config]() {
          return inner->applySettings(config);
        });
      }

      /**
       * @copydoc SettingsManagerInterface::revertSettings
       */
      [[nodiscard]] RevertResult revertSettings() override {
        return run([this]() {
          return inner->revertSettings();
        });
      }

      /**
       * @copydoc SettingsManagerInterface::resetPersistence
       */
      [[nodiscard]] bool resetPersistence() override {
        return inner->resetPersistence();
      }

    private:
      /**
       * @brief Execute a callable through the configured desktop runner, or inline when unset.
       *
       * @tparam Fn Zero-argument callable type.
       * @param fn Operation to invoke.
       * @return Value returned by `fn`.
       */
      template<typename Fn>
      [[nodiscard]] auto run(Fn &&fn) const -> std::decay_t<decltype(fn())> {
        if (!runner) {
          return fn();
        }

        std::optional<std::decay_t<decltype(fn())>> result;
        runner([&]() {
          result.emplace(fn());
        });
        return std::move(*result);
      }

      std::unique_ptr<SettingsManagerInterface> inner;  ///< Wrapped settings manager instance.
      runner_fn_t runner;  ///< Active input desktop execution wrapper.
    };
#endif

    /**
     * @brief Construct a settings manager interface to manage display device settings.
     * @param persistence_filepath File location for saving persistent state.
     * @param video_config User's video related configuration.
     * @return An interface or nullptr if the OS does not support the interface.
     */
    std::unique_ptr<SettingsManagerInterface> make_settings_manager([[maybe_unused]] const std::filesystem::path &persistence_filepath, [[maybe_unused]] const config::video_t &video_config) {
      DD_DATA.persistence_watch.reset();
#ifdef _WIN32
      auto manager {std::make_unique<SettingsManager>(
        std::make_shared<WinDisplayDevice>(std::make_shared<WinApiLayer>(), false),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<PersistentState>(make_persistence_watch(persistence_filepath)),
        WinWorkarounds {
          .m_hdr_blank_delay = video_config.dd.wa.hdr_toggle_delay != std::chrono::milliseconds::zero() ? std::make_optional(video_config.dd.wa.hdr_toggle_delay) : std::nullopt
        }
      )};
      return std::make_unique<desktop_synced_settings_manager_t>(std::move(manager), platf::run_on_input_desktop);
#elif defined(__APPLE__)
      return std::make_unique<MacSettingsManager>(
        std::make_shared<MacDisplayDevice>(std::make_shared<MacApiLayer>()),
        std::make_shared<sunshine_audio_context_t>(),
        std::make_unique<MacPersistentState>(make_persistence_watch(persistence_filepath)),
        MacWorkarounds {}
      );
#else
      return nullptr;
#endif
    }

    std::unique_ptr<DisplayPowerInterface> make_display_power() {
#ifdef __APPLE__
      return std::make_unique<MacDisplayPower>(std::make_shared<MacApiLayer>());
#else
      return nullptr;
#endif
    }

    /**
     * @brief Defines the "revert config" algorithms.
     */
    enum class revert_option_e {
      try_once,  ///< Try reverting once and then abort.
      try_indefinitely,  ///< Keep trying to revert indefinitely.
      try_indefinitely_with_delay  ///< Keep trying to revert indefinitely, but delay the first try by some amount of time.
    };

#ifdef _WIN32
    /**
     * @brief Parse the persisted Windows initial topology device IDs when available.
     *
     * @param persistence_watch Persistence wrapper storing the serialized state bytes.
     * @return Flattened initial topology IDs, or std::nullopt when no valid state is stored.
     */
    [[nodiscard]] std::optional<StringSet> load_persisted_initial_ids(const std::shared_ptr<watched_settings_persistence_t> &persistence_watch) {
      if (!persistence_watch) {
        return std::nullopt;
      }

      const auto persisted_bytes {persistence_watch->load()};
      if (!persisted_bytes || persisted_bytes->empty()) {
        return std::nullopt;
      }

      SingleDisplayConfigState state {};
      if (!fromJson({persisted_bytes->begin(), persisted_bytes->end()}, state)) {
        return std::nullopt;
      }

      StringSet ids;
      for (const auto &group : state.m_initial.m_topology) {
        for (const auto &id : group) {
          if (!id.empty()) {
            ids.insert(id);
          }
        }
      }

      if (ids.empty()) {
        return std::nullopt;
      }

      return ids;
    }

    /**
     * @brief Check whether none of the persisted initial devices exist in the enumerated device list.
     *
     * @param initial_ids Flattened device IDs from the persisted initial topology.
     * @param devices Currently enumerated display devices.
     * @return True when initial_ids is non-empty and shares no device ID with devices.
     */
    [[nodiscard]] bool initial_devices_all_missing(const StringSet &initial_ids, const EnumeratedDeviceList &devices) {
      if (initial_ids.empty()) {
        return false;
      }

      return std::ranges::none_of(devices, [&initial_ids](const auto &device) {
        return initial_ids.contains(device.m_device_id);
      });
    }

    /**
     * @brief Check whether an enumerated device matches a SudoVDA virtual monitor EDID.
     *
     * @param device Enumerated display device.
     * @return True when the EDID manufacturer and product code match SudoVDA.
     */
    [[nodiscard]] bool is_sudovda_device(const EnumeratedDevice &device) {
      return device.m_edid &&
             device.m_edid->m_manufacturer_id == "SMK" &&
             device.m_edid->m_product_code == "D1CE";
    }

    /**
     * @brief Check whether every device ID in a persisted initial topology refers only to an ephemeral virtual display.
     *
     * @param initial_ids Flattened device IDs from the persisted initial topology.
     * @param active_virtual_device_id Device ID of the currently prepared ephemeral virtual display.
     * @param devices Currently enumerated display devices.
     * @return True when initial_ids is non-empty and every entry is either active_virtual_device_id or a SudoVDA device.
     */
    [[nodiscard]] bool all_ephemeral_virtual_displays(
      const StringSet &initial_ids,
      const std::string &active_virtual_device_id,
      const EnumeratedDeviceList &devices
    ) {
      if (initial_ids.empty()) {
        return false;
      }

      return std::ranges::all_of(initial_ids, [&active_virtual_device_id, &devices](const auto &id) {
        if (!active_virtual_device_id.empty() && id == active_virtual_device_id) {
          return true;
        }
        const auto it {std::ranges::find(devices, id, &EnumeratedDevice::m_device_id)};
        return it != devices.end() && is_sudovda_device(*it);
      });
    }

    /**
     * @brief Discard stale persistence that cannot be recovered and would otherwise force-extend all displays.
     *
     * When all persisted initial devices are gone, no internal display exists for laptop redock recovery,
     * and the system already has an active display layout, calling `revertSettings()` is guaranteed to
     * fail and execute `libdisplaydevice`'s full-extended fallback. Clearing the dead state instead
     * preserves the user's current monitor configuration and breaks boot-time revert loops.
     *
     * @param devices Currently enumerated display devices.
     * @param persistence_watch Persistence wrapper storing the serialized state bytes.
     * @param settings_iface Settings manager used to reset persistence.
     * @return True when unrecoverable stale persistence was detected and cleared.
     */
    [[nodiscard]] bool discard_unrecoverable_stale_persistence(
      const EnumeratedDeviceList &devices,
      const std::shared_ptr<watched_settings_persistence_t> &persistence_watch,
      SettingsManagerInterface &settings_iface
    ) {
      if (devices.empty()) {
        return false;
      }

      const bool has_active_physical_display {std::ranges::any_of(devices, [](const auto &device) {
        return device.m_info.has_value() && !is_sudovda_device(device);
      })};
      const bool has_internal_display {std::ranges::any_of(devices, [](const auto &device) {
        return device.m_is_internal;
      })};
      if (!has_active_physical_display || has_internal_display) {
        return false;
      }

      const auto initial_ids {load_persisted_initial_ids(persistence_watch)};
      if (!initial_ids || !initial_devices_all_missing(*initial_ids, devices)) {
        return false;
      }

      BOOST_LOG(warning) << "Discarding stale display persistence because none of the saved initial devices are available while an active display layout is already present: "
                         << toJson(*initial_ids, JSON_COMPACT);
      if (!settings_iface.resetPersistence()) {
        BOOST_LOG(warning) << "Failed to reset stale display persistence.";
        return false;
      }

      return true;
    }
#endif

    /**
     * @brief Attempt one scheduled revert, stopping when the saved layout is fully restored.
     * @param try_once Stop after a single revert regardless of the result.
     * @param tried_out_devices Device snapshot from the previous attempt. Updated when another try must wait for a device change.
     * @param persistence_watch Observes whether a settings record is still stored.
     * @param settings_iface Settings manager that performs the revert.
     * @param stop_token Token used to stop the scheduler once the revert is complete.
     */
    void try_revert_settings(const bool try_once, StringSet &tried_out_devices, const std::shared_ptr<watched_settings_persistence_t> &persistence_watch, SettingsManagerInterface &settings_iface, SchedulerStopToken &stop_token) {
      if (try_once) {
#ifdef _WIN32
        if (persistence_watch && persistence_watch->has_pending_restores()) {
          if (const auto devices {settings_iface.enumAvailableDevices()};
              discard_unrecoverable_stale_persistence(devices, persistence_watch, settings_iface)) {
            stop_token.requestStop();
            return;
          }
        }
#endif
        std::ignore = settings_iface.revertSettings();
        stop_token.requestStop();
        return;
      }

      const auto devices {settings_iface.enumAvailableDevices()};
#ifdef _WIN32
      if (persistence_watch && persistence_watch->has_pending_restores() &&
          discard_unrecoverable_stale_persistence(devices, persistence_watch, settings_iface)) {
        stop_token.requestStop();
        return;
      }
#endif

      StringSet available_devices;
      std::transform(
        std::begin(devices),
        std::end(devices),
        std::inserter(available_devices, std::end(available_devices)),
        [](const auto &device) {
          return device.m_device_id + " - " + device.m_friendly_name;
        }
      );
      if (available_devices == tried_out_devices) {
        BOOST_LOG(debug) << "Skipping reverting configuration, because no newly added/removed devices were detected since last check. Currently available devices:\n"
                         << toJson(available_devices);
        return;
      }

      using enum SettingsManagerInterface::RevertResult;
      const auto result {settings_iface.revertSettings()};
      // A saved record after success means an unplugged display still has HDR, mode, or primary settings to restore.
      const bool restores_pending {persistence_watch && persistence_watch->has_pending_restores()};
      if (result == Ok && !restores_pending) {
        stop_token.requestStop();
        return;
      }
      if (result == ApiTemporarilyUnavailable) {
        // Do nothing and retry next time
        return;
      }

      // Try again only after a device is added or removed. That includes redocking a display whose settings are still saved.
      if (result == Ok) {
        BOOST_LOG(info) << "Recovered the available display layout, but settings for an unavailable display are still pending. Will retry once devices are added or removed. Currently available devices:\n"
                        << toJson(available_devices);
      } else {
        BOOST_LOG(warning) << "Failed to revert display device configuration (will retry once devices are added or removed). Enabling all of the available devices:\n"
                           << toJson(available_devices);
      }
      tried_out_devices.swap(available_devices);
    }

    /**
     * @brief Reverts the configuration based on the provided option.
     * @note This is function does not lock mutex.
     */
    void revert_configuration_unlocked(const revert_option_e option) {
      if (!DD_DATA.sm_instance) {
        // Platform is not supported, nothing to do.
        return;
      }

      // Note: by default the executor function is immediately executed in the calling thread. With delay, we want to avoid that.
#ifdef SUNSHINE_TESTS
      const auto retry_interval {DD_DATA.test_retry_interval.value_or(DEFAULT_RETRY_INTERVAL)};
#else
      const auto retry_interval {DEFAULT_RETRY_INTERVAL};
#endif
      SchedulerOptions scheduler_option {.m_sleep_durations = {retry_interval}};
      if (option == revert_option_e::try_indefinitely_with_delay && DD_DATA.config_revert_delay > std::chrono::milliseconds::zero()) {
        scheduler_option.m_sleep_durations = {DD_DATA.config_revert_delay, retry_interval};
        scheduler_option.m_execution = SchedulerOptions::Execution::ScheduledOnly;
      }

      const auto persistence_watch {DD_DATA.persistence_watch};
      DD_DATA.sm_instance->schedule([try_once = (option == revert_option_e::try_once), tried_out_devices = StringSet {}, persistence_watch](auto &settings_iface, auto &stop_token) mutable {
        try_revert_settings(try_once, tried_out_devices, persistence_watch, settings_iface, stop_token);
      },
                                    scheduler_option);
    }
  }  // namespace

  std::unique_ptr<platf::deinit_t> init(const std::filesystem::path &persistence_filepath, const config::video_t &video_config) {
    std::lock_guard lock {DD_DATA.mutex};
    // We can support re-init without any issues, however we should make sure to clean up first!
    revert_configuration_unlocked(revert_option_e::try_once);
    DD_DATA.config_revert_delay = video_config.dd.config_revert_delay;
    DD_DATA.sm_instance = nullptr;

    // If we fail to create settings manager, this means platform is not supported, and
    // we will need to provided error-free pass-trough in other methods
    if (auto settings_manager {make_settings_manager(persistence_filepath, video_config)}) {
      DD_DATA.sm_instance = std::make_unique<RetryScheduler<SettingsManagerInterface>>(std::move(settings_manager));

      const auto available_devices {DD_DATA.sm_instance->execute([](auto &settings_iface) {
        return settings_iface.enumAvailableDevices();
      })};
      BOOST_LOG(info) << "Currently available display devices:\n"
                      << toJson(available_devices);

      // In case we have failed to revert configuration before shutting down, we should
      // do it now.
      revert_configuration_unlocked(revert_option_e::try_indefinitely);
    }

    class deinit_t: public platf::deinit_t {
    public:
      ~deinit_t() override {
        std::lock_guard lock {DD_DATA.mutex};
        try {
          // This may throw if used incorrectly. At the moment this will not happen, however
          // in case some unforeseen changes are made that could raise an exception,
          // we definitely don't want this to happen in destructor. Especially in the
          // deinit_t where the outcome does not really matter.
          revert_configuration_unlocked(revert_option_e::try_once);
        } catch (std::exception &err) {
          BOOST_LOG(fatal) << err.what();
        }

        DD_DATA.sm_instance = nullptr;
      }
    };

    return std::make_unique<deinit_t>();
  }

  bool wake_display(const std::string &display_name, std::chrono::milliseconds timeout) {
    const auto display_power {make_display_power()};
    if (!display_power) {
      return false;
    }

    return display_power->wakeDisplay(display_name, timeout);
  }

  std::unique_ptr<DisplayPowerGuardInterface> keep_display_awake(const std::string &reason) {
    const auto display_power {make_display_power()};
    if (!display_power) {
      return nullptr;
    }

    return display_power->keepDisplayAwake(reason);
  }

  std::string map_output_name(const std::string &output_name) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Fallback to giving back the output name if the platform is not supported.
      return output_name;
    }

    const auto mapped_name {DD_DATA.sm_instance->execute([&output_name](auto &settings_iface) {
      return settings_iface.getDisplayName(output_name);
    })};

#ifdef __APPLE__
    if (mapped_name.empty() && is_unsigned_integer(output_name)) {
      return output_name;
    }
#endif

    return mapped_name;
  }

  std::string map_display_name(const std::string &display_name) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      return {};
    }

    const auto devices {DD_DATA.sm_instance->execute([](auto &settings_iface) {
      return settings_iface.enumAvailableDevices();
    })};

    for (const auto &device : devices) {
      if (device.m_display_name == display_name) {
        return device.m_device_id;
      }
    }

    return {};
  }

  bool snapshot_initial_configuration() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      return false;
    }

    const auto persistence_watch {DD_DATA.persistence_watch};
    return DD_DATA.sm_instance->execute([&persistence_watch](auto &settings_iface, auto &stop_token) {
      const auto devices {settings_iface.enumAvailableDevices()};
      if (persistence_watch && persistence_watch->has_pending_restores()) {
#ifdef _WIN32
        if (!devices.empty()) {
          if (const auto initial_ids {load_persisted_initial_ids(persistence_watch)};
              initial_ids && initial_devices_all_missing(*initial_ids, devices)) {
            BOOST_LOG(warning) << "Discarding stale display persistence before virtual display setup because none of the saved initial devices exist anymore: "
                               << toJson(*initial_ids, JSON_COMPACT);
            stop_token.requestStop();
            if (!settings_iface.resetPersistence()) {
              BOOST_LOG(warning) << "Failed to reset stale display persistence before virtual display setup.";
              return false;
            }
          } else {
            return false;
          }
        } else {
          return false;
        }
#else
        return false;
#endif
      }

      const bool has_physical_primary {std::ranges::any_of(devices, [](const auto &device) {
        if (!device.m_info || !device.m_info->m_primary) {
          return false;
        }
#ifdef _WIN32
        return !is_sudovda_device(device);
#else
        return true;
#endif
      })};
      if (!has_physical_primary) {
        return false;
      }

      stop_token.requestStop();
      const SingleDisplayConfiguration verify_config {
        {},
        SingleDisplayConfiguration::DevicePreparation::VerifyOnly,
        std::nullopt,
        std::nullopt,
        std::nullopt
      };
      const auto result {settings_iface.applySettings(verify_config)};
      if (result == SettingsManagerInterface::ApplyResult::Ok) {
        BOOST_LOG(info) << "Captured initial physical display topology before creating virtual display.";
        return true;
      }

      BOOST_LOG(warning) << "Could not capture initial physical display topology before creating virtual display: " << apply_result_name(result);
      return false;
    });
  }

  bool ensure_device_active(const std::string &device_id, bool exclusive) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance || device_id.empty()) {
      return false;
    }

    const SingleDisplayConfiguration config {
      device_id,
      exclusive ? SingleDisplayConfiguration::DevicePreparation::EnsureOnlyDisplay : SingleDisplayConfiguration::DevicePreparation::EnsureActive,
      std::nullopt,
      std::nullopt,
      std::nullopt
    };

    return DD_DATA.sm_instance->execute([&config](auto &settings_iface, auto &stop_token) {
      using ApplyResult = SettingsManagerInterface::ApplyResult;

      stop_token.requestStop();
      return settings_iface.applySettings(config) == ApplyResult::Ok;
    });
  }

  void configure_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    const auto result {parse_configuration(video_config, session)};
    if (const auto *parsed_config {std::get_if<SingleDisplayConfiguration>(&result)}; parsed_config) {
      configure_display(*parsed_config);
      return;
    }

    if (const auto *disabled {std::get_if<configuration_disabled_tag_t>(&result)}; disabled) {
      BOOST_LOG(info) << "Display device configuration is disabled. Reverting any active display device configuration.";
      revert_configuration();
      return;
    }

    BOOST_LOG(error) << "Failed to parse display device configuration. Display settings will not be changed.";
    // Error details should already be logged for failed_to_parse_tag_t case, and we also don't
    // want to revert active configuration in case we have any
  }

  void configure_display(const SingleDisplayConfiguration &config) {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, nothing to do.
      return;
    }

    BOOST_LOG(info) << "Scheduling display device configuration:\n"
                    << toJson(config);

    DD_DATA.sm_instance->schedule([config = config](auto &settings_iface, auto &stop_token) mutable {
      using enum SettingsManagerInterface::ApplyResult;

      // We only want to keep retrying in case of a transient errors.
      // In other cases, when we either fail or succeed we just want to stop...
      auto result {settings_iface.applySettings(config)};
      if (result == DisplayModePrepFailed && (config.m_resolution || config.m_refresh_rate)) {
        BOOST_LOG(warning) << "Display device rejected the requested resolution or refresh rate. Retrying with the monitor's current mode.";
        config.m_resolution.reset();
        config.m_refresh_rate.reset();
        result = settings_iface.applySettings(config);
      }
      if (result == Ok) {
        BOOST_LOG(info) << "Display device configuration applied successfully.";
      } else if (result == ApiTemporarilyUnavailable) {
        BOOST_LOG(warning) << "Display device configuration API is temporarily unavailable. Will retry.";
      } else {
        BOOST_LOG(error) << "Display device configuration failed with result: " << apply_result_name(result);
      }

      if (result != ApiTemporarilyUnavailable) {
        stop_token.requestStop();
      }
    },
                                  {.m_sleep_durations = {DEFAULT_RETRY_INTERVAL}});
  }

  namespace {
    /**
     * @brief Match the requested display against the full set of active paths in an enumeration.
     * @param devices Available displays, including inactive devices.
     * @param device_id Expected active device ID.
     * @return True when exactly one active device is present and has the expected ID.
     */
    bool is_exclusive_layout(const EnumeratedDeviceList &devices, const std::string &device_id) {
      const auto active = std::ranges::find_if(devices, [](const auto &device) {
        return device.m_info.has_value();
      });
      return active != devices.end() && active->m_device_id == device_id &&
             std::none_of(std::next(active), devices.end(), [](const auto &device) {
               return device.m_info.has_value();
             });
    }
  }  // namespace

  bool is_only_active_display(const std::string &device_id) {
    return !device_id.empty() && is_exclusive_layout(enumerate_devices(), device_id);
  }

  namespace {
    /** @brief Convert a CCD rational or a decimal refresh rate to Hz for comparison. */
    double refresh_hz(const FloatingPoint &rate) {
      if (const auto rational = std::get_if<Rational>(&rate)) {
        return rational->m_denominator ? static_cast<double>(rational->m_numerator) / rational->m_denominator : 0.0;
      }
      return std::get<double>(rate);
    }

    /** @brief Check the configured fields, allowing NTSC rounding and unsupported HDR. */
    bool matches_virtual_mode(const SingleDisplayConfiguration &config, const EnumeratedDevice::Info &actual) {
      return (!config.m_resolution || *config.m_resolution == actual.m_resolution) &&
             (!config.m_refresh_rate || std::abs(refresh_hz(*config.m_refresh_rate) - refresh_hz(actual.m_refresh_rate)) < 0.5) &&
             (!config.m_hdr_state || !actual.m_hdr_state || config.m_hdr_state == actual.m_hdr_state);
    }
  }  // namespace

  bool configure_virtual_display(const config::video_t &video_config, const rtsp_stream::launch_session_t &session, const bool ephemeral_display) {
    using Prep = SingleDisplayConfiguration::DevicePreparation;
    auto parsed {parse_configuration(video_config, session)};
    auto *config {std::get_if<SingleDisplayConfiguration>(&parsed)};
    if (!config || config->m_device_id.empty() || (config->m_device_prep != Prep::EnsureOnlyDisplay && config->m_device_prep != Prep::EnsureActive)) {
      BOOST_LOG(error) << "Invalid virtual display configuration.";
      return false;
    }

    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      return false;
    }

    // Apply the parsed settings first. Only repair a lost temporary launch mode after observing drift.
    auto expected = *config;
    if (!expected.m_resolution && session.width > 0 && session.height > 0) {
      expected.m_resolution = Resolution {static_cast<unsigned>(session.width), static_cast<unsigned>(session.height)};
    }
    if (!expected.m_refresh_rate && session.fps > 0) {
      expected.m_refresh_rate = Rational {static_cast<unsigned>(session.fps), session.fps >= 1000 ? 1000U : 1U};
    }
    const auto persistence_watch {DD_DATA.persistence_watch};
#ifdef SUNSHINE_TESTS
    const auto settle_delay {DD_DATA.test_retry_interval.value_or(VIRTUAL_DISPLAY_SETTLE_DELAY)};
    const auto api_retry_delay {DD_DATA.test_retry_interval.value_or(VIRTUAL_DISPLAY_API_RETRY_DELAY)};
#else
    const auto settle_delay {VIRTUAL_DISPLAY_SETTLE_DELAY};
    const auto api_retry_delay {VIRTUAL_DISPLAY_API_RETRY_DELAY};
#endif
    BOOST_LOG(info) << "Virtual display requested configuration " << toJson(expected);
    return DD_DATA.sm_instance->execute([config = *config, expected, ephemeral_display, persistence_watch, settle_delay, api_retry_delay](auto &settings_iface, auto &stop_token) {
      using enum SettingsManagerInterface::ApplyResult;
      stop_token.requestStop();
      const bool exclusive = config.m_device_prep == Prep::EnsureOnlyDisplay;
      bool corrected {};
      bool mode_fallback {};
      bool persistence_reset {};
      int api_unavailable_retries {};
      int layout_attempts {};
      while (layout_attempts < MAX_VIRTUAL_DISPLAY_LAYOUT_ATTEMPTS) {
        auto request = corrected ? expected : config;
        if (mode_fallback) {
          request.m_resolution.reset();
          request.m_refresh_rate.reset();
        }
        const auto result {settings_iface.applySettings(request)};
        if (result == Ok) {
          ++layout_attempts;
          const bool initial_ok = !exclusive || is_exclusive_layout(settings_iface.enumAvailableDevices(), config.m_device_id);
          std::this_thread::sleep_for(settle_delay);
          const auto devices = settings_iface.enumAvailableDevices();
          if (!initial_ok || (exclusive && !is_exclusive_layout(devices, config.m_device_id))) {
            continue;
          }
          const auto target = std::ranges::find(devices, config.m_device_id, &EnumeratedDevice::m_device_id);
          if (target == devices.end() || !target->m_info) {
            continue;
          }
          BOOST_LOG(info) << "Virtual display observed display " << toJson(*target);
          if (!mode_fallback && !matches_virtual_mode(expected, *target->m_info)) {
            if (!corrected && layout_attempts < MAX_VIRTUAL_DISPLAY_LAYOUT_ATTEMPTS) {
              corrected = true;
              BOOST_LOG(warning) << "Virtual display mode changed during setup. Reapplying requested configuration once.";
              continue;
            }
            BOOST_LOG(warning) << "Virtual display mode still differs from request. Continuing with the available mode.";
          }
#ifdef _WIN32
          if (ephemeral_display && persistence_watch) {
            if (const auto initial_ids {load_persisted_initial_ids(persistence_watch)};
                initial_ids && all_ephemeral_virtual_displays(*initial_ids, config.m_device_id, devices)) {
              BOOST_LOG(info) << "Clearing display persistence because initial topology only references the ephemeral virtual display: "
                              << toJson(*initial_ids, JSON_COMPACT);
              if (!settings_iface.resetPersistence()) {
                BOOST_LOG(warning) << "Failed to clear ephemeral virtual display persistence.";
              }
            }
          }
#endif
          if (exclusive) {
            BOOST_LOG(info) << "Verified exclusive virtual display layout for " << config.m_device_id;
          }
          return true;
        } else if (result == DisplayModePrepFailed && !mode_fallback && (request.m_resolution || request.m_refresh_rate)) {
          ++layout_attempts;
          mode_fallback = true;
          BOOST_LOG(warning) << "Virtual display rejected the requested resolution or refresh rate. Retrying with the monitor's current mode.";
        } else if (result == DevicePrepFailed && !persistence_reset) {
#ifdef _WIN32
          const auto devices {settings_iface.enumAvailableDevices()};
          if (const auto initial_ids {load_persisted_initial_ids(persistence_watch)};
              initial_ids && initial_devices_all_missing(*initial_ids, devices)) {
            persistence_reset = true;
            BOOST_LOG(warning) << "Persisted initial display topology references no currently available devices ("
                               << toJson(*initial_ids, JSON_COMPACT)
                               << "). Resetting stale display persistence and retrying virtual display setup.";
            if (settings_iface.resetPersistence()) {
              continue;
            }
            BOOST_LOG(error) << "Failed to reset stale display persistence during virtual display setup.";
          }
#endif
          BOOST_LOG(error) << "Failed to apply virtual display configuration: " << apply_result_name(result);
          return false;
        } else if (result == ApiTemporarilyUnavailable) {
          if (++api_unavailable_retries >= MAX_VIRTUAL_DISPLAY_API_UNAVAILABLE_RETRIES) {
            BOOST_LOG(error) << "Display configuration API remained temporarily unavailable after " << api_unavailable_retries
                             << " attempts (Windows may be on the lock screen, secure desktop/UAC, or switching display state).";
            return false;
          }
          if (api_unavailable_retries == 1) {
            BOOST_LOG(warning) << "Display configuration API is temporarily unavailable while setting up virtual display. Waiting and retrying.";
          }
          std::this_thread::sleep_for(api_retry_delay);
        } else {
          BOOST_LOG(error) << "Failed to apply virtual display configuration: " << apply_result_name(result);
          return false;
        }
      }

      BOOST_LOG(error) << "Virtual display layout did not settle for " << config.m_device_id;
      return false;
    });
  }

  void revert_configuration(bool immediate) {
    std::lock_guard lock {DD_DATA.mutex};
    revert_configuration_unlocked(immediate ? revert_option_e::try_indefinitely : revert_option_e::try_indefinitely_with_delay);
  }

  bool reset_persistence() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported, assume success.
      return true;
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface, auto &stop_token) {
      // Whatever the outcome is we want to stop interfering with the user,
      // so any schedulers need to be stopped.
      stop_token.requestStop();
      return settings_iface.resetPersistence();
    });
  }

  EnumeratedDeviceList enumerate_devices() {
    std::lock_guard lock {DD_DATA.mutex};
    if (!DD_DATA.sm_instance) {
      // Platform is not supported.
      return {};
    }

    return DD_DATA.sm_instance->execute([](auto &settings_iface) {
      return settings_iface.enumAvailableDevices();
    });
  }

  std::variant<failed_to_parse_tag_t, configuration_disabled_tag_t, SingleDisplayConfiguration> parse_configuration(const config::video_t &video_config, const rtsp_stream::launch_session_t &session) {
    const auto device_prep {parse_device_prep_option(video_config)};
    if (!device_prep) {
      return configuration_disabled_tag_t {};
    }

    SingleDisplayConfiguration config;
    config.m_device_id = video_config.output_name;
    config.m_device_prep = *device_prep;

    const auto hdr_state {parse_hdr_option(video_config, session)};
#ifdef __APPLE__
    if (hdr_state) {
      BOOST_LOG(info) << "Ignoring HDR display device request on macOS because macOS HDR changes are not supported by libdisplaydevice.";
    }
#else
    config.m_hdr_state = hdr_state;
#endif

#ifdef __APPLE__
    if (config.m_device_prep != SingleDisplayConfiguration::DevicePreparation::VerifyOnly) {
      BOOST_LOG(warning) << "macOS libdisplaydevice currently supports only VerifyOnly display preparation. The requested preparation mode will fail.";
    }
#endif

    if (!parse_resolution_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!parse_refresh_rate_option(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    if (!remap_display_mode_if_needed(video_config, session, config)) {
      // Error already logged
      return failed_to_parse_tag_t {};
    }

    return config;
  }

#ifdef SUNSHINE_TESTS
  namespace {
    /**
     * @brief In-memory persistence used by revert tests.
     */
    class memory_settings_persistence_t: public SettingsPersistenceInterface {
    public:
      /**
       * @copydoc SettingsPersistenceInterface::store
       */
      [[nodiscard]] bool store(const std::vector<std::uint8_t> &data) override {
        stored = data;
        return true;
      }

      /**
       * @copydoc SettingsPersistenceInterface::load
       */
      [[nodiscard]] std::optional<std::vector<std::uint8_t>> load() const override {
        return stored;
      }

      /**
       * @copydoc SettingsPersistenceInterface::clear
       */
      [[nodiscard]] bool clear() override {
        stored.clear();
        return true;
      }

    private:
      std::vector<std::uint8_t> stored;  ///< Last stored record, or empty after a clear.
    };
  }  // namespace

  std::shared_ptr<SettingsPersistenceInterface> test_make_watched_persistence() {
    return std::make_shared<watched_settings_persistence_t>(std::make_shared<memory_settings_persistence_t>());
  }

  void test_install_settings_manager(std::unique_ptr<SettingsManagerInterface> manager, const std::shared_ptr<SettingsPersistenceInterface> &persistence) {
    std::lock_guard lock {DD_DATA.mutex};
    DD_DATA.sm_instance.reset();
    DD_DATA.persistence_watch = std::dynamic_pointer_cast<watched_settings_persistence_t>(persistence);
    if (!manager || !DD_DATA.persistence_watch) {
      return;
    }

    DD_DATA.sm_instance = std::make_unique<RetryScheduler<SettingsManagerInterface>>(std::move(manager));
  }

  void test_set_retry_interval(const std::chrono::milliseconds interval) {
    std::lock_guard lock {DD_DATA.mutex};
    DD_DATA.test_retry_interval = interval;
  }

  bool test_revert_retry_is_scheduled() {
    std::lock_guard lock {DD_DATA.mutex};
    return DD_DATA.sm_instance && DD_DATA.sm_instance->isScheduled();
  }

  void test_reset_display_device() {
    std::lock_guard lock {DD_DATA.mutex};
    if (DD_DATA.sm_instance) {
      DD_DATA.sm_instance->stop();
    }
    DD_DATA.sm_instance.reset();
    DD_DATA.persistence_watch.reset();
    DD_DATA.test_retry_interval.reset();
  }

  std::unique_ptr<SettingsManagerInterface> test_wrap_with_desktop_runner(
    std::unique_ptr<SettingsManagerInterface> manager,
    std::function<void(const std::function<void()> &)> runner
  ) {
    if (!manager) {
      return nullptr;
    }
    return std::make_unique<desktop_synced_settings_manager_t>(std::move(manager), std::move(runner));
  }
#endif
}  // namespace display_device
