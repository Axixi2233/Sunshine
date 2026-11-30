/**
 * @file src/system_tray.cpp
 * @brief Definitions for the system tray icon and notification system.
 */
// macros
#if defined SUNSHINE_TRAY && SUNSHINE_TRAY >= 1

  /**
   * @def TRAY_ICON
   * @brief Path to the default system tray icon.
   */
  #define TRAY_ICON WEB_DIR "images/logo-sunshine.svg"
  /**
   * @def TRAY_ICON_PLAYING
   * @brief Path to the system tray icon used while streaming.
   */
  #define TRAY_ICON_PLAYING WEB_DIR "images/sunshine-playing.svg"
  /**
   * @def TRAY_ICON_PAUSING
   * @brief Path to the system tray icon used while streaming is paused.
   */
  #define TRAY_ICON_PAUSING WEB_DIR "images/sunshine-pausing.svg"
  /**
   * @def TRAY_ICON_LOCKED
   * @brief Path to the system tray icon used for pairing requests.
   */
  #define TRAY_ICON_LOCKED WEB_DIR "images/sunshine-locked.svg"

  #if defined(_WIN32)
    /**
     * @def WIN32_LEAN_AND_MEAN
     * @brief Macro for WIN32 LEAN AND MEAN.
     */
    #define WIN32_LEAN_AND_MEAN
    #include <accctrl.h>
    #include <aclapi.h>
    #include <Windows.h>
    #include <wincred.h>
  #elif defined(__APPLE__) || defined(__MACH__)
    #include <CoreFoundation/CoreFoundation.h>
    #include <dispatch/dispatch.h>
    #include <unordered_map>
  #endif

  // standard includes
  #include <array>
  #include <atomic>
  #include <chrono>
  #include <csignal>
  #include <format>
  #include <optional>
  #include <stdexcept>
  #include <string>
  #include <system_error>
  #include <thread>

  // lib includes
  #include <boost/filesystem.hpp>
  #include <boost/process/v1/environment.hpp>
  #include <tray.h>

  // local includes
  #include "branding.h"
  #include "config.h"
  #include "confighttp.h"
  #include "display_device.h"
  #include "logging.h"
  #include "platform/common.h"
  #include "process.h"
  #include "src/entry_handler.h"
  #ifdef _WIN32
    #include "file_transfer.h"
    #include "platform/windows/misc.h"
    #include "platform/windows/utf_utils.h"
  #endif

using namespace std::literals;

// system_tray namespace
namespace system_tray {
  static std::atomic tray_initialized = false;

  #ifdef _WIN32
  /**
   * @brief Toggle the installed Windows service's boot startup setting.
   * @param item The checkable tray menu action.
   */
  static void tray_autostart_cb(struct tray_menu *item);
  #endif

  void tray_open_ui_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Opening UI from system tray"sv;
    launch_ui();
  }

  void tray_credits_cb([[maybe_unused]] struct tray_menu *item) {
    platf::open_url("https://www.axixi.top/credits.html");
  }

  /**
   * @brief Forwards Qt log messages to Sunshine's BOOST_LOG logger.
   * @param level Log level: 0=debug, 1=info, 2=warning, 3=error.
   * @param msg The message string from Qt.
   */
  static void qt_log_to_boost(int level, const char *msg) {
    if (msg == nullptr) {
      return;
    }
    switch (level) {
      case 0:
        BOOST_LOG(debug) << "Qt: " << msg;
        break;
      case 1:
        BOOST_LOG(info) << "Qt: " << msg;
        break;
      case 2:
        BOOST_LOG(warning) << "Qt: " << msg;
        break;
      default:
        BOOST_LOG(error) << "Qt: " << msg;
        break;
    }
  }

  void tray_reset_display_device_config_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Resetting display device config from system tray"sv;

    std::ignore = display_device::reset_persistence();
  }

  #ifdef _WIN32
  /**
   * @brief Open the configured file transfer receiving directory in the desktop user's Explorer.
   * @param item Tray action that was invoked.
   */
  void tray_open_receiving_directory_cb([[maybe_unused]] struct tray_menu *item) {
    const bool chinese = config::sunshine.locale == "zh";
    try {
      std::filesystem::path inbox;
      platf::with_desktop_user([&] {
        inbox = file_transfer::receiving_directory(config::decode_file_transfer_paths(config::sunshine.file_transfer_paths));
        std::filesystem::create_directories(inbox);
        inbox = std::filesystem::canonical(inbox);
      });
      std::array<wchar_t, MAX_PATH> windows_path {};
      const auto length = GetSystemWindowsDirectoryW(windows_path.data(), windows_path.size());
      if (!length || length >= windows_path.size()) {
        throw std::runtime_error("Windows Explorer path unavailable");
      }
      auto explorer = std::filesystem::path(windows_path.data()) / L"explorer.exe";
      auto folder = inbox.native();
      if (folder.ends_with(L'\\')) {
        folder += L'\\';
      }
      auto command = std::format(L"\"{}\" \"{}\"", explorer.native(), folder);
      boost::filesystem::path working_directory;
      boost::process::v1::environment environment = boost::this_process::environment();
      std::error_code error;
      auto child = platf::run_command(false, true, utf_utils::to_utf8(command), working_directory, environment, nullptr, error, nullptr);
      if (error) {
        throw std::system_error(error);
      }
      child.detach();
    } catch (const std::exception &error) {
      BOOST_LOG(warning) << "Opening the file transfer receiving directory failed: "sv << error.what();
      MessageBoxW(nullptr, chinese ? L"无法打开接收文件夹。请检查文件传输设置中的保存路径。" : L"Could not open the receiving folder. Check the path in File Transfer settings.", chinese ? L"打开接收文件夹" : L"Open Receiving Folder", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
    }
  }

  /**
   * @brief Prompt on the Windows desktop to replace the Web UI account.
   * @param item Tray action that opened the prompt.
   */
  void tray_reset_web_credentials_cb([[maybe_unused]] struct tray_menu *item) {
    const bool chinese = config::sunshine.locale == "zh";
    const auto title = chinese ? L"重置后台账号" : L"Reset Web UI Account";
    CREDUI_INFOW prompt {};
    prompt.cbSize = sizeof(prompt);
    prompt.pszCaptionText = title;
    prompt.pszMessageText = chinese ?
      L"请设置 StarCore 星核后台的新账号和密码。确认后旧账号和已有网页登录会话将失效。" :
      L"Enter a new StarCore Web UI username and password. Confirming will invalidate the old login and sign out existing browser sessions.";

    std::wstring username(CREDUI_MAX_USERNAME_LENGTH + 1, L'\0');
    std::wstring password(CREDUI_MAX_PASSWORD_LENGTH + 1, L'\0');
    const auto clear_password = util::fail_guard([&] {
      SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
    });
    const auto result = CredUIPromptForCredentialsW(
      &prompt, L"StarCore Web UI", nullptr, 0, username.data(), static_cast<ULONG>(username.size()), password.data(), static_cast<ULONG>(password.size()), nullptr,
      CREDUI_FLAGS_GENERIC_CREDENTIALS | CREDUI_FLAGS_ALWAYS_SHOW_UI | CREDUI_FLAGS_DO_NOT_PERSIST
    );
    if (result == ERROR_CANCELLED) {
      return;
    }
    if (result != NO_ERROR) {
      BOOST_LOG(warning) << "Could not open the account reset prompt: "sv << result;
      MessageBoxW(nullptr, chinese ? L"无法打开重置账号窗口。" : L"Could not open the account reset window.", title, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
      return;
    }
    username.resize(username.find(L'\0'));
    password.resize(password.find(L'\0'));
    auto new_user = utf_utils::to_utf8(username);
    auto new_password = utf_utils::to_utf8(password);
    const auto clear_new_password = util::fail_guard([&] {
      SecureZeroMemory(new_password.data(), new_password.size());
    });
    const auto saved = confighttp::reset_web_credentials(new_user, new_password);
    if (!saved) {
      MessageBoxW(nullptr, chinese ? L"无法保存新账号。请填写账号和密码，账号中不能包含冒号。" : L"Could not save the new account. Enter a username and password. The username cannot contain a colon.", title, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
      return;
    }
    launch_ui("/login");
  }
  #endif

  void tray_restart_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Restarting from system tray"sv;

    platf::restart();
  }

  void tray_quit_cb([[maybe_unused]] struct tray_menu *item) {
    BOOST_LOG(info) << "Quitting from system tray"sv;

  #ifdef _WIN32
    // If we're running in a service, return a special status to
    // tell it to terminate too, otherwise it will just respawn us.
    if (GetConsoleWindow() == nullptr) {
      lifetime::exit_sunshine(ERROR_SHUTDOWN_IN_PROGRESS, true);
      return;
    }
  #endif

    lifetime::exit_sunshine(0, true);
  }

  /**
   * @brief Build the persistent tray menu in the configured language.
   * @param chinese Whether to use the Chinese labels.
   * @param autostart Windows service startup setting, if available.
   * @return Null-terminated tray menu entries in display order.
   */
  static auto tray_menu_items(bool chinese, [[maybe_unused]] std::optional<bool> autostart = std::nullopt) {
    return std::to_array<struct tray_menu>({{.text = chinese ? "打开 StarCore 星核" : branding::open_label, .cb = tray_open_ui_cb},
  #ifdef _WIN32
                                            {.text = chinese ? "打开接收文件夹" : "Open Receiving Folder", .cb = tray_open_receiving_directory_cb},
                                            {.text = chinese ? "开机自启动" : "Start with Windows",
                                             .disabled = !autostart.has_value(),
                                             .checked = autostart.value_or(false),
                                             .checkbox = 1,
                                             .cb = tray_autostart_cb},
  #endif
                                            {.text = "-"},
                                            {.text = chinese ? "支持项目" : "Donate", .cb = tray_credits_cb},
                                            {.text = "-"},
  #ifdef _WIN32
                                            {.text = chinese ? "重置后台账号" : "Reset Web UI Account", .cb = tray_reset_web_credentials_cb},
                                            {.text = chinese ? "重置显示设备设置" : "Reset Display Device Config", .cb = tray_reset_display_device_config_cb},
  #endif
                                            {.text = chinese ? "重启" : "Restart", .cb = tray_restart_cb},
                                            {.text = chinese ? "退出" : "Quit", .cb = tray_quit_cb},
                                            {.text = nullptr}});
  }

  static auto menu = tray_menu_items(false);  ///< Menu storage retained by the tray library.
  static struct tray tray = {
    .icon = TRAY_ICON,
    .tooltip = branding::display_name,
    .menu = menu.data(),
    .iconPathCount = 4,
    .allIconPaths = {TRAY_ICON, TRAY_ICON_LOCKED, TRAY_ICON_PLAYING, TRAY_ICON_PAUSING},
  };

  #ifdef _WIN32
  static void tray_autostart_cb(struct tray_menu *item) {
    const bool requested = !item->checked;
    const auto current = service_ctrl::autostart();
    if (current && (*current == requested || service_ctrl::set_autostart(requested))) {
      // Qt has already toggled the action's checkmark. Keep the backing state in sync.
      item->checked = requested;
      BOOST_LOG(info) << "Windows startup: "sv << (requested ? "automatic" : "manual");
      return;
    }

    item->disabled = !current.has_value();
    item->checked = current.value_or(false);
    tray_update(&tray);
    const bool chinese = config::sunshine.locale == "zh";
    MessageBoxW(nullptr, chinese ? L"无法更改开机自启动。请确认 StarCore 服务已安装，并使用管理员权限。" : L"Could not change startup. Verify that the StarCore service is installed and use administrator permissions.", chinese ? L"开机自启动" : L"Start with Windows", MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
  }
  #endif

  #ifdef SUNSHINE_TESTS
  const struct tray &tray_data_for_testing() {
    return tray;
  }

  bool tray_initialized_for_testing() {
    return tray_initialized;
  }

  void reset_tray_data_for_testing(std::optional<bool> autostart) {
    menu = tray_menu_items(config::sunshine.locale == "zh", autostart);
    tray.icon = tray.allIconPaths[0];
    tray.tooltip = branding::display_name;
    tray.notification_icon = nullptr;
    tray.notification_text = nullptr;
    tray.notification_title = nullptr;
    tray.notification_cb = nullptr;
  }
  #endif

  /**
   * @brief Get resource path.
   *
   * @param relativePath Relative path.
   * @return Absolute path to the resource file for the current platform bundle layout.
   */
  const char *GetResourcePath(const char *relativePath) {
  #ifdef __APPLE__
    if (!relativePath || !*relativePath) {
      return nullptr;
    }

    // Simple cache ensures our string pointers live forever
    static std::unordered_map<std::string, std::string> g_cache;
    auto search = g_cache.find(relativePath);
    if (search != g_cache.end()) {
      return search->second.c_str();
    }

    // If we're running from an .app bundle, get the internal Resources dir
    CFBundleRef bundle = CFBundleGetMainBundle();
    if (!bundle) {
      return relativePath;
    }

    CFURLRef resourcesURL = CFBundleCopyResourcesDirectoryURL(bundle);
    if (!resourcesURL) {
      return relativePath;
    }

    char resourcesPath[PATH_MAX];
    bool ok = CFURLGetFileSystemRepresentation(
      resourcesURL,
      true,
      reinterpret_cast<UInt8 *>(resourcesPath),
      sizeof(resourcesPath)
    );
    CFRelease(resourcesURL);
    if (!ok) {
      return relativePath;
    }

    std::string full;
    if (relativePath && relativePath[0] == '/') {
      full = relativePath;
    } else {
      full = std::string(resourcesPath) + "/" + relativePath;
    }

    BOOST_LOG(debug) << "System Tray: using " << full << " for icon path";

    auto [it, inserted] = g_cache.emplace(relativePath, std::move(full));
    return it->second.c_str();
  #else
    return relativePath;
  #endif
  }

  int init_tray() {
  #ifdef _WIN32
    // If we're running as SYSTEM, Explorer.exe will not have permission to open our thread handle
    // to monitor for thread termination. If Explorer fails to open our thread, our tray icon
    // will persist forever if we terminate unexpectedly. To avoid this, we will modify our thread
    // DACL to add an ACE that allows SYNCHRONIZE access to Everyone.
    {
      PACL old_dacl;
      PSECURITY_DESCRIPTOR sd;
      auto error = GetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old_dacl, nullptr, &sd);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "GetSecurityInfo() failed: "sv << error;
        return 1;
      }

      auto free_sd = util::fail_guard([sd]() {
        LocalFree(sd);
      });

      SID_IDENTIFIER_AUTHORITY sid_authority = SECURITY_WORLD_SID_AUTHORITY;
      PSID world_sid;
      if (!AllocateAndInitializeSid(&sid_authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &world_sid)) {
        error = GetLastError();
        BOOST_LOG(warning) << "AllocateAndInitializeSid() failed: "sv << error;
        return 1;
      }

      auto free_sid = util::fail_guard([world_sid]() {
        FreeSid(world_sid);
      });

      EXPLICIT_ACCESS ea {};
      ea.grfAccessPermissions = SYNCHRONIZE;
      ea.grfAccessMode = GRANT_ACCESS;
      ea.grfInheritance = NO_INHERITANCE;
      ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
      ea.Trustee.ptstrName = (LPSTR) world_sid;

      PACL new_dacl;
      error = SetEntriesInAcl(1, &ea, old_dacl, &new_dacl);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetEntriesInAcl() failed: "sv << error;
        return 1;
      }

      auto free_new_dacl = util::fail_guard([new_dacl]() {
        LocalFree(new_dacl);
      });

      error = SetSecurityInfo(GetCurrentThread(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, new_dacl, nullptr);
      if (error != ERROR_SUCCESS) {
        BOOST_LOG(warning) << "SetSecurityInfo() failed: "sv << error;
        return 1;
      }
    }

    // Wait for the shell to be initialized before registering the tray icon.
    // This ensures the tray icon works reliably after a logoff/logon cycle.
    while (GetShellWindow() == nullptr) {
      Sleep(1000);
    }
  #endif

  #ifdef __APPLE__
    // if these icon paths are relative, resolve to internal .app Resources path
    tray.allIconPaths[0] = GetResourcePath(TRAY_ICON);
    tray.allIconPaths[1] = GetResourcePath(TRAY_ICON_LOCKED);
    tray.allIconPaths[2] = GetResourcePath(TRAY_ICON_PLAYING);
    tray.allIconPaths[3] = GetResourcePath(TRAY_ICON_PAUSING);

    tray.icon = tray.allIconPaths[0];
  #endif

  #ifdef _WIN32
    menu = tray_menu_items(config::sunshine.locale == "zh", service_ctrl::autostart());
  #else
    menu = tray_menu_items(config::sunshine.locale == "zh");
  #endif
    tray_set_log_callback(qt_log_to_boost);

    tray_set_app_info(PROJECT_NAME, branding::display_name, PROJECT_FQDN);

    if (tray_init(&tray) < 0) {
      BOOST_LOG(warning) << "Failed to create system tray"sv;
      return 1;
    }

    BOOST_LOG(info) << "System tray created"sv;
    tray_initialized = true;
    return 0;
  }

  int process_tray_events() {
    if (!tray_initialized) {
      BOOST_LOG(error) << "System tray is not initialized"sv;
      return 1;
    }

    // Block until an event is processed or tray_quit() is called
    return tray_loop(1);
  }

  int end_tray() {
    if (tray_initialized) {
      tray_initialized = false;
      tray_exit();
    }
    return 0;
  }

  void update_tray_playing(std::string app_name) {
    if (!tray_initialized) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = TRAY_ICON_PLAYING;
    tray_update(&tray);
    tray.icon = TRAY_ICON_PLAYING;
    tray.notification_title = "Stream Started";

    static std::string msg = std::format("Streaming started for {}", app_name);
    tray.notification_text = msg.c_str();
    tray.tooltip = msg.c_str();
    tray.notification_icon = TRAY_ICON_PLAYING;
    tray_update(&tray);
  }

  void update_tray_pausing(std::string app_name) {
    if (!tray_initialized) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = TRAY_ICON_PAUSING;
    tray_update(&tray);

    static std::string msg = std::format("Streaming paused for {}", app_name);
    tray.icon = TRAY_ICON_PAUSING;
    tray.notification_title = "Stream Paused";
    tray.notification_text = msg.c_str();
    tray.tooltip = msg.c_str();
    tray.notification_icon = TRAY_ICON_PAUSING;
    tray_update(&tray);
  }

  void update_tray_stopped(std::string app_name) {
    if (!tray_initialized) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = TRAY_ICON;
    tray_update(&tray);

    static std::string msg = std::format("Application {} successfully stopped", app_name);
    tray.icon = TRAY_ICON;
    tray.notification_icon = TRAY_ICON;
    tray.notification_title = "Application Stopped";
    tray.notification_text = msg.c_str();
    tray.tooltip = branding::display_name;
    tray_update(&tray);
  }

  void update_tray_require_pin() {
    if (!tray_initialized) {
      return;
    }

    tray.notification_title = nullptr;
    tray.notification_text = nullptr;
    tray.notification_cb = nullptr;
    tray.notification_icon = nullptr;
    tray.icon = TRAY_ICON;
    tray_update(&tray);
    tray.icon = TRAY_ICON;
    tray.notification_title = "Incoming Pairing Request";
    tray.notification_text = "Click here to complete the pairing process";
    tray.notification_icon = TRAY_ICON_LOCKED;
    tray.tooltip = branding::display_name;
    tray.notification_cb = []() {
      launch_ui("/pin");
    };
    tray_update(&tray);
  }

  // Threading functions available on all platforms
  static void tray_thread_worker() {
    platf::set_thread_name("system_tray");
    BOOST_LOG(info) << "System tray thread started"sv;

    // Initialize the tray in this thread
    if (init_tray() != 0) {
      BOOST_LOG(error) << "Failed to initialize tray in thread"sv;
      return;
    }

    // Main tray event loop
    while (process_tray_events() == 0);

    BOOST_LOG(info) << "System tray thread ended"sv;
  }

  int init_tray_threaded() {
    try {
      auto tray_thread = std::jthread(tray_thread_worker);

      // The tray thread doesn't require strong lifetime management.
      // It will exit asynchronously when tray_exit() is called.
      tray_thread.detach();

      BOOST_LOG(info) << "System tray thread initialized successfully"sv;
      return 0;
    } catch (const std::exception &e) {
      BOOST_LOG(error) << "Failed to create tray thread: " << e.what();
      return 1;
    }
  }

}  // namespace system_tray
#endif
