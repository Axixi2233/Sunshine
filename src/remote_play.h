/**
 * @file src/remote_play.h
 * @brief Local configuration interface to the optional Tailcat runtime.
 */
#pragma once

#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

#include "logging.h"

#ifdef _WIN32
  #include <Windows.h>
#endif

namespace remote_play {
  inline std::mutex mutex;  ///< Serializes publication of the GameStream host identity.
  inline nlohmann::json configuration;  ///< Stable runtime settings for this Sunshine process.

  /**
   * @brief Write a sanitized remote-play event to StarCore's exportable log.
   * @param stage Fixed diagnostic event name.
   * @param result Fixed operation outcome from the host or bundled runtime.
   */
  inline void log_event(const char *stage, const char *result) noexcept {
    try {
      BOOST_LOG(info) << "[REMOTE_PLAY] stage=" << stage << " result=" << result;
    } catch (...) {
      // The optional diagnostics callback must never propagate failures across the DLL boundary.
    }
  }

  /**
   * @brief Make the GameStream identity available to the remote-play bridge.
   * @param state Path to the private remote binding state file.
   * @param host Unique GameStream host identifier.
   * @param port Configured GameStream base port.
   * @param derp_map Optional custom DERP map URL.
   */
  inline void configure(const std::string &state, const std::string &host, unsigned port, const std::string &derp_map) {
    std::lock_guard lock {mutex};
    configuration = {{"state_path", state}, {"host_id", host}, {"base", port}, {"derp_map", derp_map}};
  }

  /**
   * @brief Call Windows' bundled Tailcat runtime without searching user-controlled paths.
   * @param request JSON request for the bundled bridge.
   * @return JSON returned by the bridge or its availability status.
   */
  inline nlohmann::json call_runtime([[maybe_unused]] const nlohmann::json &request) {
#ifdef _WIN32
    static const auto runtime = [] {
      std::wstring path(32768, L'\0');
      const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
      if (size == 0 || size >= path.size()) {
        return static_cast<HMODULE>(nullptr);
      }
      path.resize(size);
      const auto library = std::filesystem::path(path).parent_path() / L"libtailcat.dll";
      const auto handle = LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (handle) {
        using set_diagnostics_fn = void (*)(void (*)(const char *, const char *) noexcept);
        if (const auto set_diagnostics = reinterpret_cast<set_diagnostics_fn>(GetProcAddress(handle, "tc_set_sunshine_diagnostics"))) {
          set_diagnostics(log_event);
        }
      }
      return handle;
    }();
    using manage_fn = char *(*) (const char *);
    using free_fn = void (*)(void *);
    static const auto call = runtime ? reinterpret_cast<manage_fn>(GetProcAddress(runtime, "tc_manage_sunshine")) : nullptr;
    static const auto free_result = runtime ? reinterpret_cast<free_fn>(GetProcAddress(runtime, "tc_free")) : nullptr;
    if (call && free_result) {
      const auto text = request.dump();
      auto result = call(text.c_str());
      if (result) {
        auto parsed = nlohmann::json::parse(result, nullptr, false);
        free_result(result);
        if (!parsed.is_discarded()) {
          return parsed;
        }
      }
    }
#endif
    return {{"status", false}, {"error", "unavailable"}};
  }

  /**
   * @brief Manage the active remote-play host using its published settings.
   * @param action Local management action.
   * @param peer Device identifier for revocation.
   * @return Bridge result or its availability status.
   */
  inline nlohmann::json manage(const std::string &action, const std::string &peer = {}) {
    nlohmann::json request;
    {
      std::lock_guard lock {mutex};
      request = configuration;
    }
    if (request.is_null()) {
      return {{"status", false}, {"error", "unavailable"}};
    }
    request["action"] = action;
    request["peer"] = peer;
    return call_runtime(request);
  }

  /**
   * @brief Check a proposed DERP map without depending on the running host or its settings.
   * @param url Address of the map JSON document.
   * @return Bridge result with a short failure code when the check fails.
   */
  inline nlohmann::json check_derp_map(const std::string &url) {
    return call_runtime({{"action", "check_derp_map"}, {"derp_map", url}});
  }
}  // namespace remote_play
