/**
 * @file src/remote_play.h
 * @brief Local configuration interface to the optional Tailcat runtime.
 */
#pragma once

#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>

#ifdef _WIN32
  #include <Windows.h>
#endif

namespace remote_play {
  inline std::mutex mutex;  ///< Serializes publication of the GameStream host identity.
  inline nlohmann::json configuration;  ///< Stable runtime settings for this Sunshine process.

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
   * @param action Local management action.
   * @param peer Device identifier for revocation.
   * @return JSON returned by the bridge or its availability status.
   */
  inline nlohmann::json manage(const std::string &action, const std::string &peer = {}) {
#ifdef _WIN32
    static const auto runtime = [] {
      std::wstring path(32768, L'\0');
      const auto size = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
      if (size == 0 || size >= path.size()) {
        return static_cast<HMODULE>(nullptr);
      }
      path.resize(size);
      const auto library = std::filesystem::path(path).parent_path() / L"libtailcat.dll";
      return LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    }();
    using manage_fn = char *(*) (const char *);
    using free_fn = void (*)(void *);
    static const auto call = runtime ? reinterpret_cast<manage_fn>(GetProcAddress(runtime, "tc_manage_sunshine")) : nullptr;
    static const auto free_result = runtime ? reinterpret_cast<free_fn>(GetProcAddress(runtime, "tc_free")) : nullptr;
    if (call && free_result) {
      nlohmann::json request;
      {
        std::lock_guard lock {mutex};
        request = configuration;
      }
      if (!request.is_null()) {
        request["action"] = action;
        request["peer"] = peer;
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
    }
#endif
    return {{"status", false}, {"error", "unavailable"}};
  }
}  // namespace remote_play
