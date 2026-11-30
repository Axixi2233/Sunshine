/**
 * @file src/confighttp.cpp
 * @brief Definitions for the Web UI Config HTTP server.
 *
 * @todo Authentication, better handling of routes common to nvhttp, cleanup
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string_view>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>
#include <Simple-Web-Server/crypto.hpp>
#include <Simple-Web-Server/server_https.hpp>

#ifdef _WIN32
  #include "file_transfer.h"
  #include "platform/windows/misc.h"

  #include <vector>
  #include <Windows.h>
#endif

// local includes
#include "config.h"
#include "confighttp.h"
#include "crypto.h"
#include "display_device.h"
#include "file_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "platform/mic_uplink.h"
#include "process.h"
#include "remote_play.h"
#include "qr_pairing.h"
#include "remote_play_settings.h"
#include "rtsp.h"
#include "usbip.h"
#include "utility.h"
#include "uuid.h"
#include "web_sessions.h"

using namespace std::literals;

namespace confighttp {
  namespace fs = std::filesystem;

  /**
   * @brief HTTPS server type used for Sunshine's configuration UI.
   */
  using https_server_t = SimpleWeb::Server<SimpleWeb::HTTPS>;

  /**
   * @brief Case-insensitive map used for HTTP headers and query parameters.
   */
  using args_t = SimpleWeb::CaseInsensitiveMultimap;
  /**
   * @brief Shared HTTPS response object passed to configuration handlers.
   */
  using resp_https_t = std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Response>;
  /**
   * @brief Shared HTTPS request object received by configuration handlers.
   */
  using req_https_t = std::shared_ptr<SimpleWeb::ServerBase<SimpleWeb::HTTPS>::Request>;
  /**
   * @brief Handler signature for configuration UI HTTPS routes.
   */
  using https_handler_t = std::function<void(resp_https_t, req_https_t)>;

  /**
   * @brief Client certificate operations accepted by the configuration API.
   */
  enum class op_e {
    ADD,  ///< Add client
    REMOVE  ///< Remove client
  };

  // CSRF token management
  /**
   * @brief CSRF token value and its expiration deadline.
   */
  struct csrf_token_t {
    std::string token;  ///< Random token value that must be echoed by the client.
    std::chrono::steady_clock::time_point expiration;  ///< Monotonic deadline after which the token is rejected.
  };

  std::map<std::string, csrf_token_t, std::less<>> csrf_tokens;  ///< CSRF tokens by client identifier. NOSONAR(cpp:S5421) - intentionally mutable global
  std::mutex csrf_tokens_mutex;  ///< Mutex protecting CSRF token storage. NOSONAR(cpp:S5421) - intentionally mutable global

  web_sessions::store browser_sessions;  ///< Process-local authenticated browser sessions.
  static std::mutex web_credentials_mutex;  ///< Protects active credentials and serialized credential changes.
  static std::mutex web_config_mutex;  ///< Serializes configuration reads and writes from both Web UI pages.

  /**
   * @brief Check whether a Web UI account has been set up.
   * @return True when there is an active username.
   */
  bool has_web_username() {
    const std::lock_guard lock(web_credentials_mutex);
    return !config::sunshine.username.empty();
  }

  /**
   * @brief Save and activate credentials while the caller holds the credentials mutex.
   * @param username New account name.
   * @param password New password.
   * @return True if the credentials have been updated.
   */
  bool replace_web_credentials(const std::string &username, const std::string &password) {
    if (http::save_user_creds(config::sunshine.credentials_file, username, password) != 0 ||
        http::reload_user_creds(config::sunshine.credentials_file) != 0) {
      return false;
    }
    browser_sessions.clear();
    return true;
  }

  bool reset_web_credentials(const std::string &username, const std::string &password) {
    if (username.empty() || username.find(':') != std::string::npos || password.empty()) {
      return false;
    }
    const std::lock_guard lock(web_credentials_mutex);
    return replace_web_credentials(username, password);
  }

  /**
   * @brief Extract a single session cookie from a request.
   * @param request HTTPS request.
   * @return Cookie token, or empty when missing or ambiguous.
   */
  std::string session_token(const req_https_t &request) {
    const auto range = request->header.equal_range("Cookie");
    std::string cookies;
    for (auto it = range.first; it != range.second; ++it) {
      cookies += it->second + ";";
    }
    return web_sessions::cookie_token(cookies);
  }

  /**
   * @brief Validate a browser session while the caller holds the credentials mutex.
   * @param request HTTPS request.
   * @return Whether the request has an active browser session.
   */
  bool authenticated_session(const req_https_t &request) {
    return browser_sessions.valid(session_token(request), config::sunshine.username + ":" + config::sunshine.password + ":" + config::sunshine.salt, std::chrono::steady_clock::now());
  }

  // CSRF token configuration
  /**
   * @brief Number of random bytes used when generating a CSRF token.
   */
  constexpr auto CSRF_TOKEN_SIZE = 32;  // 32 bytes = 256 bits
  /**
   * @brief Amount of time a generated CSRF token remains valid.
   */
  constexpr auto CSRF_TOKEN_LIFETIME = std::chrono::hours(1);  // Tokens valid for 1 hour

  /**
   * @brief Log the request details.
   * @param request The HTTP request object.
   */
  void print_req(const req_https_t &request) {
    BOOST_LOG(debug) << "METHOD :: "sv << request->method;
    BOOST_LOG(debug) << "DESTINATION :: "sv << request->path;

    for (auto &[name, val] : request->header) {
      BOOST_LOG(debug) << name << " -- " << (boost::iequals(name, "Authorization") || boost::iequals(name, "Cookie") ? "CREDENTIALS REDACTED" : val);
    }

    BOOST_LOG(debug) << " [--] "sv;

    for (auto &[name, val] : request->parse_query_string()) {
      BOOST_LOG(debug) << name << " -- " << val;
    }

    BOOST_LOG(debug) << " [--] "sv;
  }

  /**
   * @brief Send a response.
   * @param response The HTTP response object.
   * @param output_tree The JSON tree to send.
   */
  void send_response(const resp_https_t &response, const nlohmann::json &output_tree) {
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(output_tree.dump(), headers);
  }

  /**
   * @brief Send a 401 Unauthorized response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   */
  void send_unauthorized(const resp_https_t &response, const req_https_t &request) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
    BOOST_LOG(info) << "Web UI: ["sv << address << "] -- not authorized"sv;

    constexpr auto code = SimpleWeb::StatusCode::client_error_unauthorized;

    nlohmann::json tree;
    tree["status_code"] = code;
    tree["status"] = false;
    tree["error"] = "Unauthorized";

    const SimpleWeb::CaseInsensitiveMultimap headers {
      {"Content-Type", "application/json"},
      {"Cache-Control", "no-store"},
      {"X-Frame-Options", "DENY"},
      {"Content-Security-Policy", "frame-ancestors 'none';"}
    };

    response->write(code, tree.dump(), headers);
  }

  /**
   * @brief Send a redirect response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param path The path to redirect to.
   */
  void send_redirect(const resp_https_t &response, const req_https_t &request, const char *path) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
    BOOST_LOG(info) << "Web UI: ["sv << address << "] -- not authorized"sv;
    const SimpleWeb::CaseInsensitiveMultimap headers {
      {"Location", path},
      {"X-Frame-Options", "DENY"},
      {"Content-Security-Policy", "frame-ancestors 'none';"}
    };
    response->write(SimpleWeb::StatusCode::redirection_temporary_redirect, headers);
  }

  /**
   * @brief Authenticate the user.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param redirect_to_login Redirect unauthenticated page requests to the login form.
   * @return True if the user is authenticated, false otherwise.
   */
  bool authenticate(const resp_https_t &response, const req_https_t &request, bool redirect_to_login) {
    auto address = net::addr_to_normalized_string(request->remote_endpoint().address());

    if (const auto ip_type = net::from_address(address); ip_type > http::origin_web_ui_allowed) {
      BOOST_LOG(info) << "Web UI: ["sv << address << "] -- denied"sv;
      response->write(SimpleWeb::StatusCode::client_error_forbidden);
      return false;
    }

    const std::lock_guard lock(web_credentials_mutex);
    // Redirect to the setup page while no credentials are configured.
    if (config::sunshine.username.empty()) {
      send_redirect(response, request, "/welcome");
      return false;
    }

    if (authenticated_session(request)) {
      return true;
    }

    auto fg = util::fail_guard([&]() {
      if (redirect_to_login) {
        const auto destination = "/login?next=" + request->path;
        send_redirect(response, request, destination.c_str());
      } else {
        send_unauthorized(response, request);
      }
    });

    // Browsers use sessions exclusively, including after logout with cached Basic credentials.
    const auto accept = request->header.find("Accept");
    if (request->header.contains("Sec-Fetch-Mode") || request->header.contains("Cookie") || (accept != request->header.end() && accept->second.find("text/html") != std::string::npos)) {
      return false;
    }

    const auto auth = request->header.find("authorization");
    if (auth == request->header.end()) {
      return false;
    }

    const auto &rawAuth = auth->second;
    if (!rawAuth.starts_with("Basic ")) {
      return false;
    }
    auto authData = SimpleWeb::Crypto::Base64::decode(rawAuth.substr("Basic "sv.length()));

    const auto index = authData.find(':');
    if (index == std::string::npos || index == 0 || index + 1 >= authData.size()) {
      return false;
    }

    const auto username = authData.substr(0, index);
    const auto password = authData.substr(index + 1);

    if (const auto hash = util::hex(crypto::hash(password + config::sunshine.salt)).to_string(); !boost::iequals(username, config::sunshine.username) || hash != config::sunshine.password) {
      return false;
    }

    fg.disable();
    return true;
  }

  /**
   * @brief Send a 404 Not Found response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param error_message The error message to include in the response.
   */
  void not_found(const resp_https_t &response, [[maybe_unused]] const req_https_t &request, const std::string &error_message) {
    constexpr auto code = SimpleWeb::StatusCode::client_error_not_found;

    nlohmann::json tree;
    tree["status_code"] = code;
    tree["error"] = error_message;

    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    response->write(code, tree.dump(), headers);
  }

  /**
   * @brief Send a 400 Bad Request response.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param error_message The error message to include in the response.
   */
  void bad_request(const resp_https_t &response, [[maybe_unused]] const req_https_t &request, const std::string &error_message) {
    constexpr auto code = SimpleWeb::StatusCode::client_error_bad_request;

    nlohmann::json tree;
    tree["status_code"] = code;
    tree["status"] = false;
    tree["error"] = error_message;

    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    response->write(code, tree.dump(), headers);
  }

  /**
   * @brief Validate the request content type and send a bad request when mismatched.
   */
  bool check_content_type(const resp_https_t &response, const req_https_t &request, const std::string_view &contentType) {
    const auto requestContentType = request->header.find("content-type");
    if (requestContentType == request->header.end()) {
      bad_request(response, request, "Content type not provided");
      return false;
    }
    // Extract the media type part before any parameters (e.g., charset)
    std::string actualContentType = requestContentType->second;
    if (const size_t semicolonPos = actualContentType.find(';'); semicolonPos != std::string::npos) {
      actualContentType = actualContentType.substr(0, semicolonPos);
    }

    // Trim whitespace and convert to lowercase for case-insensitive comparison
    boost::algorithm::trim(actualContentType);
    boost::algorithm::to_lower(actualContentType);

    std::string expectedContentType(contentType);
    boost::algorithm::to_lower(expectedContentType);

    if (actualContentType != expectedContentType) {
      bad_request(response, request, "Content type mismatch");
      return false;
    }
    return true;
  }

  /**
   * @brief Get a unique client identifier for CSRF token management.
   * @param request The HTTP request object.
   * @return A unique identifier based on username or IP address.
   */
  std::string get_client_id(const req_https_t &request) {
    const std::lock_guard lock(web_credentials_mutex);
    if (authenticated_session(request)) {
      return "session:" + session_token(request);
    }
    // Try to use the authenticated username as client ID
    if (const auto auth = request->header.find("authorization"); !config::sunshine.username.empty() && auth != request->header.end()) {
      if (const auto &rawAuth = auth->second; rawAuth.rfind("Basic "sv, 0) == 0) {
        auto authData = SimpleWeb::Crypto::Base64::decode(rawAuth.substr("Basic "sv.length()));
        if (const auto index = static_cast<int>(authData.find(':')); index < authData.size() - 1) {
          return authData.substr(0, index);  // Return username
        }
      }
    }

    // Fall back to IP address if no username
    return net::addr_to_normalized_string(request->remote_endpoint().address());
  }

  /**
   * @brief Generate a new CSRF token for a client.
   * @param client_id A unique identifier for the client (e.g., session ID or username).
   * @return The generated CSRF token.
   */
  std::string generate_csrf_token(const std::string &client_id) {
    // Generate a cryptographically secure random token
    std::string token = crypto::rand_alphabet(CSRF_TOKEN_SIZE);

    std::scoped_lock lock(csrf_tokens_mutex);

    // Clean up expired tokens first
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(csrf_tokens, [&now](const auto &entry) {
      return entry.second.expiration < now;
    });

    // Store the token with expiration
    csrf_tokens[client_id] = csrf_token_t {
      token,
      now + CSRF_TOKEN_LIFETIME
    };

    return token;
  }

  /**
   * @brief Validate a stored CSRF token for a client against a provided token string.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param client_id A unique identifier for the client.
   * @param provided_token The token string to validate.
   * @return True if the token is valid, false otherwise.
   */
  bool validate_stored_csrf_token(const resp_https_t &response, const req_https_t &request, const std::string_view client_id, const std::string_view provided_token) {
    std::scoped_lock lock(csrf_tokens_mutex);
    const auto token_it = csrf_tokens.find(client_id);

    if (token_it == csrf_tokens.end()) {
      auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF token validation failed: no token found for client"sv;
      bad_request(response, request, "Invalid CSRF token");
      return false;
    }

    if (const auto now = std::chrono::steady_clock::now(); token_it->second.expiration < now) {
      csrf_tokens.erase(token_it);
      auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF token validation failed: token expired"sv;
      bad_request(response, request, "CSRF token expired");
      return false;
    }

    if (token_it->second.token != provided_token) {
      auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
      BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF token validation failed: token mismatch"sv;
      bad_request(response, request, "Invalid CSRF token");
      return false;
    }

    return true;
  }

  /**
   * @brief Validate CSRF token.
   */
  bool validate_csrf_token(const resp_https_t &response, const req_https_t &request, const std::string &client_id) {
    // Helper function to check if a URL starts with any allowed origin
    auto is_allowed_origin = [](const std::string_view url) {
      return std::ranges::any_of(config::sunshine.csrf_allowed_origins, [&url](const std::string &allowed_origin) {
        // Ensure exact prefix match (with ":" or "/" after to prevent malicious.com matching allowed.com)
        if (url.rfind(allowed_origin, 0) != 0) {  // rfind with pos=0 checks if the url starts with allowed_origin
          return false;
        }
        // Check that it's followed by ":" (port) or "/" (path) or is an exact match
        const size_t len = allowed_origin.length();
        return url.length() == len || url[len] == ':' || url[len] == '/';
      });
    };

    // Check if the request is from the same origin (Origin or Referer header matches configured allowed origins)
    const auto origin_it = request->header.find("Origin");
    if (origin_it != request->header.end() && is_allowed_origin(origin_it->second)) {
      // Same origin request - allow without CSRF token
      return true;
    }

    // If we have a Referer header, check if it's same-origin
    const auto referer_it = request->header.find("Referer");
    if (referer_it != request->header.end() && is_allowed_origin(referer_it->second)) {
      // Same origin request - allow without CSRF token
      return true;
    }

    // If neither Origin nor Referer is present, this cannot be a browser-initiated CSRF attack.
    // Non-browser clients (e.g. curl, scripts) never send these headers, and a malicious web page
    // cannot cause a non-browser client to make requests on a user's behalf.
    if (origin_it == request->header.end() && referer_it == request->header.end()) {
      return true;
    }

    // A browser-like request arrived with an Origin/Referer that doesn't match an allowed origin.
    // Require a CSRF token.
    const std::string_view blocked_origin = (origin_it != request->header.end()) ? origin_it->second : referer_it->second;
    // Extract token from X-CSRF-Token header
    const auto header_it = request->header.find("X-CSRF-Token");
    if (header_it == request->header.end()) {
      // Also check query parameters as fallback
      auto query_params = request->parse_query_string();
      const auto query_it = query_params.find("csrf_token");
      if (query_it == query_params.end()) {
        auto address = net::addr_to_normalized_string(request->remote_endpoint().address());
        BOOST_LOG(error) << "Web UI: ["sv << address << "] -- CSRF protection blocked request from origin: "sv << blocked_origin;
        BOOST_LOG(error) << "Web UI: To allow this origin, add it to the 'csrf_allowed_origins' option in your Sunshine configuration"sv;
        bad_request(response, request, "Missing CSRF token");
        return false;
      }

      return validate_stored_csrf_token(response, request, client_id, query_it->second);
    }

    // Validate token from header
    return validate_stored_csrf_token(response, request, client_id, header_it->second);
  }

  /**
   * @brief Validates the application index and sends an error response if invalid.
   */
  bool check_app_index(const resp_https_t &response, const req_https_t &request, int index) {
    std::string file = file_handler::read_file(config::stream.file_apps.c_str());
    nlohmann::json file_tree = nlohmann::json::parse(file);
    if (const auto &apps = file_tree["apps"]; index < 0 || index >= static_cast<int>(apps.size())) {
      std::string error;
      if (const int max_index = static_cast<int>(apps.size()) - 1; max_index < 0) {
        error = "No applications found";
      } else {
        error = std::format("'index' {} out of range, max index is {}", index, max_index);
      }
      bad_request(response, request, error);
      return false;
    }
    return true;
  }

  /**
   * @brief Validate session-changing requests using JSON and exact browser origin checks.
   * @param response HTTPS response.
   * @param request HTTPS request.
   * @return Whether the request may change authentication state.
   */
  bool check_session_request(const resp_https_t &response, const req_https_t &request) {
    if (net::from_address(net::addr_to_normalized_string(request->remote_endpoint().address())) > http::origin_web_ui_allowed) {
      response->write(SimpleWeb::StatusCode::client_error_forbidden);
      return false;
    }
    if (!check_content_type(response, request, "application/json")) {
      return false;
    }
    const auto origin = request->header.find("Origin");
    const auto host = request->header.find("Host");
    const auto site = request->header.find("Sec-Fetch-Site");
    if ((site != request->header.end() && site->second == "cross-site") || (origin != request->header.end() && (host == request->header.end() || origin->second != "https://" + host->second))) {
      response->write(SimpleWeb::StatusCode::client_error_forbidden);
      return false;
    }
    return true;
  }

  void login(const resp_https_t &response, const req_https_t &request) {
    if (!check_session_request(response, request)) {
      return;
    }
    try {
      const auto input = nlohmann::json::parse(request->content.string());
      const auto username = input.value("username", std::string {});
      const auto password = input.value("password", std::string {});
      const std::lock_guard lock(web_credentials_mutex);
      const auto hash = util::hex(crypto::hash(password + config::sunshine.salt)).to_string();
      if (config::sunshine.username.empty() || password.empty() || !boost::iequals(username, config::sunshine.username) || hash != config::sunshine.password) {
        send_unauthorized(response, request);
        return;
      }
      std::array<unsigned char, 32> random_bytes {};
      if (RAND_bytes(random_bytes.data(), static_cast<int>(random_bytes.size())) != 1) {
        response->write(SimpleWeb::StatusCode::server_error_internal_server_error);
        return;
      }
      const auto token = util::hex(random_bytes).to_string();
      browser_sessions.remove(session_token(request));
      browser_sessions.add(token, config::sunshine.username + ":" + config::sunshine.password + ":" + config::sunshine.salt, std::chrono::steady_clock::now());
      response->write(R"({"status":true})", args_t {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}, {"Set-Cookie", "sunshine_session=" + token + "; Path=/; Secure; HttpOnly; SameSite=Strict"}});
    } catch (const nlohmann::json::exception &) {
      bad_request(response, request, "Invalid login request");
    }
  }

  void logout(const resp_https_t &response, const req_https_t &request) {
    if (!check_session_request(response, request)) {
      return;
    }
    browser_sessions.remove(session_token(request));
    response->write(R"({"status":true})", args_t {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}, {"Set-Cookie", "sunshine_session=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Strict"}});
  }

  /**
   * @brief Get an HTML page.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param html_file The HTML file to serve (relative to WEB_DIR).
   * @param require_auth Whether to require authentication (default: true).
   * @param redirect_if_username If true, redirect to "/" when the username is set (for welcome page).
   */
  void getPage(const resp_https_t &response, const req_https_t &request, const char *html_file, const bool require_auth, const bool redirect_if_username) {
    // Special handling for welcome page: redirect if the username is already set
    if (redirect_if_username && has_web_username()) {
      send_redirect(response, request, "/");
      return;
    }

    if (std::string_view(html_file) == "login.html" && !has_web_username()) {
      send_redirect(response, request, "/welcome");
      return;
    }

    if (require_auth && !authenticate(response, request, true)) {
      return;
    }

    print_req(request);

    const std::string content = file_handler::read_file((std::string(WEB_DIR) + html_file).c_str());
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "text/html; charset=utf-8");
    headers.emplace("Cache-Control", "no-store");

    // prevent click jacking
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

    response->write(content, headers);
  }

  /**
   * @brief Get the favicon image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @todo combine function with getSunshineLogoImage and possibly getNodeModules
   * @todo use mime_types map
   */
  void getFaviconImage(const resp_https_t &response, const req_https_t &request) {
    print_req(request);

    std::ifstream in(WEB_DIR "images/sunshine.ico", std::ios::binary);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/x-icon");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
  }

  /**
   * @brief Get the Sunshine logo image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @todo combine function with getFaviconImage and possibly getNodeModules
   * @todo use mime_types map
   */
  void getSunshineLogoImage(const resp_https_t &response, const req_https_t &request) {
    print_req(request);

    std::ifstream in(WEB_DIR "images/logo-sunshine-45.png", std::ios::binary);
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "image/png");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
  }

  /**
   * @brief Check if a path is a child of another path.
   * @param base The base path.
   * @param query The path to check.
   * @return True if the path is a child of the base path, false otherwise.
   */
  bool isChildPath(fs::path const &base, fs::path const &query) {
    auto relPath = fs::relative(base, query);
    return *(relPath.begin()) != fs::path("..");
  }

  /**
   * @brief Get an asset.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   */
  void getAsset(const resp_https_t &response, const req_https_t &request) {
    print_req(request);
    fs::path webDirPath(WEB_DIR);
    fs::path nodeModulesPath(webDirPath / "assets");

    // .relative_path is needed to shed any leading slash that might exist in the request path
    auto filePath = fs::weakly_canonical(webDirPath / fs::path(request->path).relative_path());

    // Don't do anything if the file does not exist or is outside the assets directory
    if (!isChildPath(filePath, nodeModulesPath)) {
      BOOST_LOG(warning) << "Someone requested a path " << filePath << " that is outside the assets folder";
      bad_request(response, request);
      return;
    }
    if (!fs::exists(filePath)) {
      not_found(response, request);
      return;
    }

    auto relPath = fs::relative(filePath, webDirPath);
    // get the mime type from the file extension mime_types map
    // remove the leading period from the extension
    auto mimeType = mime_types.find(relPath.extension().string().substr(1));
    // check if the extension is in the map at the x position
    if (mimeType == mime_types.end()) {
      bad_request(response, request);
      return;
    }

    // if it is, set the content type to the mime type
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", mimeType->second);
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    std::ifstream in(filePath.string(), std::ios::binary);
    response->write(SimpleWeb::StatusCode::success_ok, in, headers);
  }

  /**
   * @brief Get a CSRF token for the authenticated user.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/csrf-token| GET| null}
   */
  void getCSRFToken(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    std::string client_id = get_client_id(request);
    std::string token = generate_csrf_token(client_id);

    nlohmann::json output_tree;
    output_tree["csrf_token"] = token;
    send_response(response, output_tree);
  }

  /**
   * @brief Get the list of available applications.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/apps| GET| null}
   */
  void getApps(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    try {
      std::string content = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(content);

      // Legacy versions of Sunshine used strings for boolean and integers, let's convert them
      // List of keys to convert to boolean
      const std::vector<std::string> boolean_keys = {
        "exclude-global-prep-cmd",
        "elevated",
        "auto-detach",
        "wait-all"
      };

      // List of keys to convert to integers
      std::vector<std::string> integer_keys = {
        "exit-timeout"
      };

      // Walk fileTree and convert true/false strings to boolean or integer values
      for (auto &app : file_tree["apps"]) {
        for (const auto &key : boolean_keys) {
          if (app.contains(key) && app[key].is_string()) {
            app[key] = app[key] == "true";
          }
        }
        for (const auto &key : integer_keys) {
          if (app.contains(key) && app[key].is_string()) {
            app[key] = std::stoi(app[key].get<std::string>());
          }
        }
        if (app.contains("prep-cmd")) {
          for (auto &prep : app["prep-cmd"]) {
            if (prep.contains("elevated") && prep["elevated"].is_string()) {
              prep["elevated"] = prep["elevated"] == "true";
            }
          }
        }
      }

      send_response(response, file_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "GetApps: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Save an application. To save a new application, the index must be `-1`. To update an existing application, you must provide the current index of the application.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "name": "Application Name",
   *   "output": "Log Output Path",
   *   "cmd": "Command to run the application",
   *   "index": -1,
   *   "exclude-global-prep-cmd": false,
   *   "elevated": false,
   *   "auto-detach": true,
   *   "wait-all": true,
   *   "exit-timeout": 5,
   *   "prep-cmd": [
   *     {
   *       "do": "Command to prepare",
   *       "undo": "Command to undo preparation",
   *       "elevated": false
   *     }
   *   ],
   *   "detached": [
   *     "Detached command"
   *   ],
   *   "image-path": "Full path to the application image. Must be a png file."
   * }
   * @endcode
   *
   * @api_examples{/api/apps| POST| {"name":"Hello, World!","index":-1}}
   */
  void saveApp(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      // TODO: Input Validation
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      std::string file = file_handler::read_file(config::stream.file_apps.c_str());
      BOOST_LOG(info) << file;
      nlohmann::json file_tree = nlohmann::json::parse(file);

      if (input_tree["prep-cmd"].empty()) {
        input_tree.erase("prep-cmd");
      }

      if (input_tree["detached"].empty()) {
        input_tree.erase("detached");
      }

      auto &apps_node = file_tree["apps"];
      int index = input_tree["index"].get<int>();  // this will intentionally cause an exception if the provided value is the wrong type

      input_tree.erase("index");

      if (index == -1) {
        apps_node.push_back(input_tree);
      } else {
        nlohmann::json newApps = nlohmann::json::array();
        for (size_t i = 0; i < apps_node.size(); ++i) {
          if (i == index) {
            newApps.push_back(input_tree);
          } else {
            newApps.push_back(apps_node[i]);
          }
        }
        file_tree["apps"] = newApps;
      }

      // Sort the apps array by name
      std::sort(apps_node.begin(), apps_node.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
        return a["name"].get<std::string>() < b["name"].get<std::string>();
      });

      file_handler::write_file(config::stream.file_apps.c_str(), file_tree.dump(4));
      proc::refresh(config::stream.file_apps);

      output_tree["status"] = true;
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SaveApp: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Close the currently running application.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/apps/close| POST| null}
   */
  void closeApp(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    proc::proc.terminate();

    nlohmann::json output_tree;
    output_tree["status"] = true;
    send_response(response, output_tree);
  }

  /**
   * @brief Delete an application.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/apps/9999| DELETE| null}
   */
  void deleteApp(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    try {
      nlohmann::json output_tree;
      nlohmann::json new_apps = nlohmann::json::array();
      const int index = std::stoi(request->path_match[1]);

      if (!check_app_index(response, request, index)) {
        return;
      }

      std::string file = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(file);
      auto &apps = file_tree["apps"];

      for (size_t i = 0; i < apps.size(); ++i) {
        if (i != index) {
          new_apps.push_back(apps[i]);
        }
      }
      file_tree["apps"] = new_apps;

      file_handler::write_file(config::stream.file_apps.c_str(), file_tree.dump(4));
      proc::refresh(config::stream.file_apps);

      output_tree["status"] = true;
      output_tree["result"] = std::format("application {} deleted", index);
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "DeleteApp: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Get the list of paired clients.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/clients/list| GET| null}
   */
  void getClients(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    const nlohmann::json named_certs = nvhttp::get_all_clients();

    nlohmann::json output_tree;
    output_tree["named_certs"] = named_certs;
    output_tree["status"] = true;
    send_response(response, output_tree);
  }

  /**
   * @brief Manage Tailcat invites and device authorizations from the authenticated Web UI.
   * @param response HTTPS response.
   * @param request HTTPS management request with a CSRF token.
   */
  void manageRemotePlay(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json") ||
        !authenticate(response, request) ||
        !validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }
    if (!config::sunshine.tailcat_remote_play) {
      send_response(response, {{"status", false}, {"error", "disabled"}});
      return;
    }
    const auto raw = request->content.string();
    const auto body = raw.size() <= 4096 ? nlohmann::json::parse(raw, nullptr, false) : nlohmann::json {};
    if (!body.is_object() || !body.contains("action") || !body["action"].is_string() ||
        (body.contains("peer") && !body["peer"].is_string())) {
      bad_request(response, request);
      return;
    }
    const auto action = body["action"].get<std::string>();
    if (action != "invite" && action != "list" && action != "revoke") {
      bad_request(response, request);
      return;
    }
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "application/json");
    headers.emplace("Cache-Control", "no-store");
    const auto result = remote_play::manage(action, body.value("peer", std::string {}));
    const auto success = result.value("status", false);
    if (action != "list" || !success) {
      remote_play::log_event(action.c_str(), success ? "ok" : "failed");
    }
    response->write(result.dump(), headers);
  }

  /**
   * @brief Enable or disable a client.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the POST request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "uuid": "<uuid>",
   *   "enabled": true
   * }
   * @endcode
   *
   * @api_examples{/api/clients/update| POST| {"uuid":"<uuid>","enabled":true}}
   */
  void updateClient(resp_https_t response, req_https_t request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }
    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      nlohmann::json input_tree = nlohmann::json::parse(ss.str());
      nlohmann::json output_tree;
      std::string uuid = input_tree.value("uuid", "");
      bool enabled = input_tree.value("enabled", true);
      output_tree["status"] = nvhttp::set_client_enabled(uuid, enabled);

      if (!enabled && output_tree["status"]) {
        auto cert = nvhttp::get_cert_by_uuid(uuid);
        if (!cert.empty()) {
          rtsp_stream::terminate_sessions_by_cert(cert);
        }

        if (rtsp_stream::session_count() == 0 && proc::proc.running() > 0) {
          proc::proc.terminate();
        }
      }

      send_response(response, output_tree);
    } catch (nlohmann::json::exception &e) {
      BOOST_LOG(warning) << "Update Client: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Unpair a client.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the POST request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *  "uuid": "<uuid>"
   * }
   * @endcode
   *
   * @api_examples{/api/unpair| POST| {"uuid":"1234"}}
   */
  void unpair(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();

    try {
      // TODO: Input Validation
      nlohmann::json output_tree;
      const nlohmann::json input_tree = nlohmann::json::parse(ss);
      const std::string uuid = input_tree.value("uuid", "");
      const bool removed = nvhttp::unpair_client(uuid);
      output_tree["status"] = removed;

      if (removed && nvhttp::get_all_clients().empty()) {
        proc::proc.terminate();
      }

      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "Unpair: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Unpair all clients.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/clients/unpair-all| POST| null}
   */
  void unpairAll(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    nvhttp::erase_all_clients();
    proc::proc.terminate();

    nlohmann::json output_tree;
    output_tree["status"] = true;
    send_response(response, output_tree);
  }

  /**
   * @brief Get the configuration settings.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/config| GET| null}
   */
  void getConfig(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["platform"] = SUNSHINE_PLATFORM;
    output_tree["version"] = PROJECT_VERSION;

    std::lock_guard lock {web_config_mutex};
    auto vars = config::parse_config(file_handler::read_file(config::sunshine.config_file.c_str()));

    for (auto &[name, value] : vars) {
      output_tree[name] = std::move(value);
    }

    send_response(response, output_tree);
  }

  /**
   * @brief Replace the active configuration file after its complete contents have been written.
   * @param contents Configuration file contents.
   * @return True if the replacement succeeded.
   */
  static bool replace_web_config(std::string_view contents) {
    const fs::path path {config::sunshine.config_file};
    auto temporary = path;
    temporary += ".webui.tmp";
    std::error_code error;
    auto cleanup = util::fail_guard([&] {
      std::error_code ignored;
      fs::remove(temporary, ignored);
    });
    std::ofstream output {temporary};
    output.write(contents.data(), contents.size());
    output.close();
    if (!output) {
      return false;
    }
    fs::rename(temporary, path, error);
    return !error;
  }

  /**
   * @brief Return the saved and active values for the dedicated Remote Play settings page.
   * @param response HTTPS response.
   * @param request Authenticated HTTPS request.
   */
  void getRemotePlaySettings(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }
    std::lock_guard lock {web_config_mutex};
    const auto saved = config::read_remote_play_settings(file_handler::read_file(config::sunshine.config_file.c_str()));
    send_response(response, {
      {"status", true},
      {"supported", SUNSHINE_PLATFORM == "windows"sv},
      {"enabled", saved.enabled},
      {"derp_map", saved.derp_map},
      {"active_enabled", config::sunshine.tailcat_remote_play},
      {"active_derp_map", config::sunshine.tailcat_derp_map}
    });
  }

  /**
   * @brief Check that a relay map URL can be written as a single configuration value.
   * @param url Relay map URL, or an empty string for the default map.
   * @return True for an empty value or an HTTP(S) URL with an authority.
   */
  static bool valid_derp_map_url(std::string_view url) {
    if (url.empty()) {
      return true;
    }
    if (std::ranges::any_of(url, [](unsigned char c) {
          return c <= ' ' || c == 0x7f || c == '#' || c == '\\';
        })) {
      return false;
    }
    if (!boost::istarts_with(url, "https://") && !boost::istarts_with(url, "http://")) {
      return false;
    }
    const auto host_path = url.substr(url.find("://") + 3);
    const auto authority = host_path.substr(0, host_path.find_first_of("/?"));
    return !authority.empty() && authority.front() != ':' && authority.find('@') == std::string_view::npos;
  }

  /**
   * @brief Validate a custom URL using the same DERP map loader as the running host.
   * @param url Proposed URL, or empty for the default map.
   * @return Validation status and a stable error code.
   */
  static nlohmann::json validate_derp_map(const std::string &url) {
    if (url.empty()) {
      remote_play::log_event("derp_check", "default");
      return {{"status", true}};
    }
    if (!valid_derp_map_url(url)) {
      remote_play::log_event("derp_check", "invalid_url");
      return {{"status", false}, {"error", "invalid_url"}};
    }
    const auto result = remote_play::check_derp_map(url);
    if (result.value("status", false)) {
      remote_play::log_event("derp_check", "ok");
    } else {
      const auto reason = result.value("error", "unavailable");
      remote_play::log_event("derp_check", reason.c_str());
    }
    return result;
  }

  /**
   * @brief Check a proposed DERP map on the StarCore host without changing settings.
   * @param response HTTPS response.
   * @param request Authenticated, CSRF-checked request with the map URL.
   */
  void checkRemotePlayDerpMap(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json") ||
        !authenticate(response, request) ||
        !validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }
    const auto raw = request->content.string();
    const auto body = raw.size() <= 4096 ? nlohmann::json::parse(raw, nullptr, false) : nlohmann::json {};
    if (!body.is_object() || body.size() != 1 || !body.contains("derp_map") || !body["derp_map"].is_string()) {
      bad_request(response, request, "Invalid DERP map request");
      return;
    }
    send_response(response, validate_derp_map(body["derp_map"].get_ref<const std::string &>()));
  }

  /**
   * @brief Save only the Remote Play settings for the next host start.
   * @param response HTTPS response.
   * @param request Authenticated, CSRF-checked request with an enabled flag and DERP map URL.
   */
  void saveRemotePlaySettings(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json") ||
        !authenticate(response, request) ||
        !validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }
    const auto raw = request->content.string();
    const auto body = raw.size() <= 4096 ? nlohmann::json::parse(raw, nullptr, false) : nlohmann::json {};
    if (!body.is_object() || body.size() != 2 || !body.contains("enabled") || !body["enabled"].is_boolean() ||
        !body.contains("derp_map") || !body["derp_map"].is_string()) {
      bad_request(response, request, "Invalid Remote Play settings");
      return;
    }
    const config::remote_play_settings_t saved {body["enabled"].get<bool>(), body["derp_map"].get<std::string>()};
    {
      std::lock_guard lock {web_config_mutex};
      const auto contents = file_handler::read_file(config::sunshine.config_file.c_str());
      if (saved.derp_map.empty() || saved.derp_map == config::read_remote_play_settings(contents).derp_map) {
        send_response(response, {{"status", replace_web_config(config::update_remote_play_settings(contents, saved))}});
        return;
      }
    }
    // Probe outside the config lock so other pages can still read and save settings.
    if (!valid_derp_map_url(saved.derp_map)) {
      remote_play::log_event("derp_check", "invalid_url");
      bad_request(response, request, "Invalid Remote Play settings");
      return;
    }
    const auto validation = validate_derp_map(saved.derp_map);
    if (!validation.value("status", false)) {
      send_response(response, {{"status", false}, {"derp_check_error", validation.value("error", "unavailable")}});
      return;
    }
    std::lock_guard lock {web_config_mutex};
    const auto contents = file_handler::read_file(config::sunshine.config_file.c_str());
    send_response(response, {{"status", replace_web_config(config::update_remote_play_settings(contents, saved))}});
  }

  /**
   * @brief Return saved and active file transfer settings for the Web UI.
   * @param response HTTPS response.
   * @param request Authenticated settings request.
   */
  void getFileTransferSettings(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }
#ifdef _WIN32
    std::lock_guard lock {web_config_mutex};
    const auto saved = config::read_file_transfer_settings(file_handler::read_file(config::sunshine.config_file.c_str()));
    const auto active_paths = config::decode_file_transfer_paths(config::sunshine.file_transfer_paths);
    std::string default_path;
    try {
      platf::with_desktop_user([&] {
        const auto path = file_transfer::default_inbox().u8string();
        default_path.assign(path.begin(), path.end());
      });
    } catch (const std::exception &) {
      // Leave the generic Downloads hint available if no desktop is logged in.
    }
    send_response(response, {{"status", true}, {"supported", true}, {"enabled", saved.enabled}, {"paths", saved.paths}, {"active_enabled", config::sunshine.file_transfer_enabled}, {"active_paths", active_paths}, {"default_path", default_path}});
#else
    send_response(response, {{"status", true}, {"supported", false}});
#endif
  }

#ifdef _WIN32
  /**
   * @brief Save only the transfer switch and Windows paths for the next start.
   * @param response HTTPS response.
   * @param request Authenticated and CSRF-checked settings request.
   */
  void saveFileTransferSettings(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json") ||
        !authenticate(response, request) ||
        !validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }
    const auto raw = request->content.string();
    const auto body = raw.size() <= 256 * 1024 ? nlohmann::json::parse(raw, nullptr, false) : nlohmann::json {};
    if (!body.is_object() || body.size() != 2 || !body.contains("enabled") || !body["enabled"].is_boolean() ||
        !body.contains("paths") || !body["paths"].is_array() || body["paths"].size() > 65) {
      return bad_request(response, request, "Invalid file transfer settings");
    }
    const auto &paths = body["paths"];
    for (const auto &value : paths) {
      if (!value.is_string()) {
        return bad_request(response, request, "Invalid file transfer path");
      }
      const auto &path = value.get_ref<const std::string &>();
      if (path.size() > 8192 || std::ranges::any_of(path, [](unsigned char ch) {
            return ch < 32;
          }) ||
          (!path.empty() && !fs::path(std::u8string(path.begin(), path.end())).is_absolute())) {
        return bad_request(response, request, "File transfer paths must be absolute");
      }
    }
    const config::file_transfer_settings_t saved {body["enabled"].get<bool>(), paths.get<std::vector<std::string>>()};
    std::lock_guard lock {web_config_mutex};
    const auto contents = file_handler::read_file(config::sunshine.config_file.c_str());
    send_response(response, {{"status", replace_web_config(config::update_file_transfer_settings(contents, saved))}});
  }
#endif

  /**
   * @brief Get the locale setting. This endpoint does not require authentication.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/configLocale| GET| null}
   */
  void getLocale(const resp_https_t &response, const req_https_t &request) {
    // we need to return the locale whether authenticated or not

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["locale"] = config::sunshine.locale;
    send_response(response, output_tree);
  }

  /**
   * @brief Save the configuration settings.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the POST request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "key": "value"
   * }
   * @endcode
   *
   * @attention{It is recommended to ONLY save the config settings that differ from the default behavior.}
   *
   * @api_examples{/api/config| POST| {"key":"value"}}
   */
  void saveConfig(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      // TODO: Input Validation
      std::stringstream config_stream;
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      std::lock_guard lock {web_config_mutex};
      const auto existing = config::parse_config(file_handler::read_file(config::sunshine.config_file.c_str()));
      input_tree.erase("tailcat_derp_map");
      for (const auto *key : {"tailcat_remote_play", "tailcat_derp_map", "file_transfer_enabled", "file_transfer_paths"}) {
        if (!input_tree.contains(key) && existing.contains(key)) {
          input_tree[key] = existing.at(key);
        }
      }
      for (const auto &[k, v] : input_tree.items()) {
        if (v.is_null() || (v.is_string() && v.get<std::string>().empty())) {
          continue;
        }

        // v.dump() will dump valid json, which we do not want for strings in the config, right now
        // we should migrate the config file to straight JSON and get rid of all this nonsense
        config_stream << k << " = " << (v.is_string() ? v.get<std::string>() : v.dump()) << std::endl;
      }
      output_tree["status"] = replace_web_config(config_stream.str());
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SaveConfig: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Get an application's image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @note{The index in the url path is the application index.}
   *
   * @api_examples{/api/covers/9999 | GET| null}
   */
  void getCover(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    try {
      const int index = std::stoi(request->path_match[1]);
      if (!check_app_index(response, request, index)) {
        return;
      }

      std::string file = file_handler::read_file(config::stream.file_apps.c_str());
      nlohmann::json file_tree = nlohmann::json::parse(file);
      auto &apps = file_tree["apps"];

      auto &app = apps[index];

      // Get the image path from the app configuration
      std::string app_image_path;
      if (app.contains("image-path") && !app["image-path"].is_null()) {
        app_image_path = app["image-path"];
      }

      // Use validate_app_image_path to resolve and validate the path
      // This handles extension validation, PNG signature validation, and path resolution
      std::string validated_path = proc::validate_app_image_path(app_image_path);

      // Check if we got the default image path (means validation failed or no image configured)
      if (validated_path == DEFAULT_APP_IMAGE_PATH) {
        BOOST_LOG(debug) << "Application at index " << index << " does not have a valid cover image";
        not_found(response, request, "Cover image not found");
        return;
      }

      // Open and stream the validated file
      std::ifstream in(validated_path, std::ios::binary);
      if (!in) {
        BOOST_LOG(warning) << "Unable to read cover image file: " << validated_path;
        bad_request(response, request, "Unable to read cover image file");
        return;
      }

      SimpleWeb::CaseInsensitiveMultimap headers;
      headers.emplace("Content-Type", "image/png");
      headers.emplace("X-Frame-Options", "DENY");
      headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");

      response->write(SimpleWeb::StatusCode::success_ok, in, headers);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "GetCover: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Upload a cover image.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "key": "igdb_<game_id>",
   *   "url": "https://images.igdb.com/igdb/image/upload/t_cover_big_2x/<slug>.png"
   * }
   * @endcode
   *
   * @api_examples{/api/covers/upload| POST| {"key":"igdb_1234","url":"https://images.igdb.com/igdb/image/upload/t_cover_big_2x/abc123.png"}}
   */
  void uploadCover(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);

      std::string key = input_tree.value("key", "");
      if (key.empty()) {
        bad_request(response, request, "Cover key is required");
        return;
      }
      std::string url = input_tree.value("url", "");

      const std::string coverdir = platf::appdata().string() + "/covers/";
      file_handler::make_directory(coverdir);

      std::basic_string path = coverdir + http::url_escape(key) + ".png";
      if (!url.empty()) {
        if (http::url_get_host(url) != "images.igdb.com") {
          bad_request(response, request, "Only images.igdb.com is allowed");
          return;
        }
        if (!http::download_file(url, path)) {
          bad_request(response, request, "Failed to download cover");
          return;
        }
      } else {
        auto data = SimpleWeb::Crypto::Base64::decode(input_tree.value("data", ""));

        std::ofstream imgfile(path);
        imgfile.write(data.data(), static_cast<int>(data.size()));
      }
      output_tree["status"] = true;
      output_tree["path"] = path;
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "UploadCover: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Get the logs from the log file.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/logs| GET| null}
   */
  void getLogs(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    std::string content = file_handler::read_file(config::sunshine.log_file.c_str());
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", "text/plain");
    headers.emplace("X-Frame-Options", "DENY");
    headers.emplace("Content-Security-Policy", "frame-ancestors 'none';");
    response->write(SimpleWeb::StatusCode::success_ok, content, headers);
  }

  /**
   * @brief Update existing credentials.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "currentUsername": "Current Username",
   *   "currentPassword": "Current Password",
   *   "newUsername": "New Username",
   *   "newPassword": "New Password",
   *   "confirmNewPassword": "Confirm New Password"
   * }
   * @endcode
   *
   * @api_examples{/api/password| POST| {"currentUsername":"admin","currentPassword":"admin","newUsername":"admin","newPassword":"admin","confirmNewPassword":"admin"}}
   */
  void savePassword(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (has_web_username() && !authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::vector<std::string> errors = {};
    std::stringstream ss;
    std::stringstream config_stream;
    ss << request->content.rdbuf();
    try {
      // TODO: Input Validation
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      std::string username = input_tree.value("currentUsername", "");
      std::string newUsername = input_tree.value("newUsername", "");
      std::string password = input_tree.value("currentPassword", "");
      std::string newPassword = input_tree.value("newPassword", "");
      std::string confirmPassword = input_tree.value("confirmNewPassword", "");
      if (newUsername.empty()) {
        newUsername = username;
      }
      const std::lock_guard lock(web_credentials_mutex);
      if (newUsername.empty()) {
        errors.emplace_back("Invalid Username");
      } else {
        auto hash = util::hex(crypto::hash(password + config::sunshine.salt)).to_string();
        if (config::sunshine.username.empty() || (boost::iequals(username, config::sunshine.username) && hash == config::sunshine.password)) {
          if (newPassword.empty() || newPassword != confirmPassword) {
            errors.emplace_back("Password Mismatch");
          } else if (replace_web_credentials(newUsername, newPassword)) {
            output_tree["status"] = true;
          } else {
            errors.emplace_back("Could not save the new credentials");
          }
        } else {
          errors.emplace_back("Invalid Current Credentials");
        }
      }

      if (!errors.empty()) {
        // join the errors array
        std::string error = std::accumulate(errors.begin(), errors.end(), std::string(), [](const std::string &a, const std::string &b) {
          return a.empty() ? b : a + ", " + b;
        });
        bad_request(response, request, error);
        return;
      }

      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SavePassword: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Send a pin code to the host. The pin is generated from the Moonlight client during the pairing process.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * The body for the post request should be JSON serialized in the following format:
   * @code{.json}
   * {
   *   "pin": "<pin>",
   *   "name": "Friendly Client Name"
   * }
   * @endcode
   *
   * @api_examples{/api/pin| POST| {"pin":"1234","name":"My PC"}}
   */
  void savePin(const resp_https_t &response, const req_https_t &request) {
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    std::stringstream ss;
    ss << request->content.rdbuf();
    try {
      nlohmann::json output_tree;
      nlohmann::json input_tree = nlohmann::json::parse(ss);
      const std::string name = input_tree.value("name", "");
      const std::string pin = input_tree.value("pin", "");

      int _pin = 0;
      _pin = std::stoi(pin);
      if (_pin < 0 || _pin > 9999) {
        bad_request(response, request, "PIN must be between 0000 and 9999");
      }

      output_tree["status"] = nvhttp::pin(pin, name);
      send_response(response, output_tree);
    } catch (std::exception &e) {
      BOOST_LOG(warning) << "SavePin: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

#ifdef _WIN32
  static qr_pairing::invitation local_pairing_invite;  ///< The current code displayed in the administrator's pairing page.

  /**
   * @brief Reply to a QR pairing request without caching the invitation or its result.
   * @param response HTTPS response.
   * @param body Pairing protocol result.
   * @param code HTTP status.
   */
  static void qr_pairing_reply(const resp_https_t &response, const nlohmann::json &body,
                               SimpleWeb::StatusCode code = SimpleWeb::StatusCode::success_ok) {
    response->write(code, body.dump(), {{"Content-Type", "application/json"}, {"Cache-Control", "no-store"}});
  }

  /**
   * @brief Get the numeric local addresses on which a phone can redeem an invitation.
   * @param request Administrator's HTTPS request.
   * @return Available addresses, preferring the administrator's current LAN route.
   */
  static std::vector<std::string> pairing_addresses(const req_https_t &request) {
    if (http::origin_web_ui_allowed < net::LAN) {
      return {};
    }
    const auto family = net::get_effective_address_family(net::af_from_enum_string(config::sunshine.address_family));
    const auto bound = boost::asio::ip::make_address(net::get_bind_address(family));
    auto candidates = platf::local_adapter_addresses();
    candidates.insert(candidates.begin(), net::addr_to_normalized_string(request->local_endpoint().address()));
    std::vector<std::string> result;
    for (const auto &candidate : candidates) {
      boost::system::error_code error;
      const auto address = boost::asio::ip::make_address(candidate, error);
      if (error || net::from_address(candidate) != net::LAN ||
          (family == net::IPV4 && !address.is_v4()) ||
          (address.is_v6() && address.to_v6().is_link_local()) ||
          (!bound.is_unspecified() && address != bound) ||
          std::ranges::find(result, candidate) != result.end()) {
        continue;
      }
      result.push_back(candidate);
    }
    return result;
  }

  /**
   * @brief List possible local addresses for the authenticated pairing page.
   * @param response HTTPS response.
   * @param request Authenticated administrator request.
   */
  static void getPairingQrAddresses(const resp_https_t &response, const req_https_t &request) {
    if (authenticate(response, request)) {
      qr_pairing_reply(response, {{"addresses", pairing_addresses(request)}});
    }
  }

  /**
   * @brief Generate a new QR invitation from the authenticated administrator's pairing page.
   * @param response HTTPS response.
   * @param request Authenticated, CSRF-checked request selecting a host address.
   */
  static void createPairingQr(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request) || !check_content_type(response, request, "application/json") ||
        !validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }
    const auto body = request->content.size() <= 512 ? nlohmann::json::parse(request->content.string(), nullptr, false) : nlohmann::json {};
    const auto host = body.is_object() && body.contains("host") && body["host"].is_string() ? body["host"].get<std::string>() : std::string {};
    const auto addresses = pairing_addresses(request);
    if (std::ranges::find(addresses, host) == addresses.end()) {
      return qr_pairing_reply(response, {{"status", false}, {"error", "no_address"}});
    }
    auto certificate = crypto::x509(file_handler::read_file(config::nvhttp.cert.c_str()));
    std::array<unsigned char, SHA256_DIGEST_LENGTH> fingerprint {};
    std::array<unsigned char, 32> random {};
    unsigned int length = 0;
    if (!certificate || X509_digest(certificate.get(), EVP_sha256(), fingerprint.data(), &length) != 1 ||
        length != fingerprint.size() || RAND_bytes(random.data(), static_cast<int>(random.size())) != 1) {
      return qr_pairing_reply(response, {{"status", false}, {"error", "unavailable"}});
    }
    auto token = util::hex_vec(random);
    const nlohmann::json invitation {
      {"host", host}, {"port", config::sunshine.port}, {"fingerprint", util::hex_vec(fingerprint, true)}, {"token", token}
    };
    auto result = remote_play::call_runtime({{"action", "encode_qr"}, {"text", "scpair1:" + invitation.dump()}});
    if (result.is_object() && result.contains("qr") && result["qr"].is_string() && !result["qr"].get_ref<const std::string &>().empty()) {
      local_pairing_invite.issue(std::move(token));
      result["expires_in"] = std::chrono::duration_cast<std::chrono::seconds>(qr_pairing::lifetime).count();
      result["machine"] = config::nvhttp.sunshine_name;
    }
    qr_pairing_reply(response, result);
  }

  /**
   * @brief Redeem one local invitation over TLS after validating possession of the client's private key.
   * @param response HTTPS response.
   * @param request LAN pairing request with the invitation and signed proof.
   */
  static void redeemPairingQr(const resp_https_t &response, const req_https_t &request) {
    using status = SimpleWeb::StatusCode;
    const auto source = net::from_address(net::addr_to_normalized_string(request->remote_endpoint().address()));
    if (source > net::LAN || source > http::origin_web_ui_allowed) {
      return qr_pairing_reply(response, {{"status", false}, {"error", "local_only"}}, status::client_error_forbidden);
    }
    if (!check_content_type(response, request, "application/json")) {
      return;
    }
    const auto body = request->content.size() <= 8192 ? nlohmann::json::parse(request->content.string(), nullptr, false) : nlohmann::json {};
    if (!body.is_object() || body.size() != 4 ||
        !std::ranges::all_of(std::array {"token", "certificate", "proof", "name"}, [&](const char *key) {
          return body.contains(key) && body[key].is_string();
        })) {
      return qr_pairing_reply(response, {{"status", false}, {"error", "invalid_request"}}, status::client_error_bad_request);
    }
    const auto &token = body["token"].get_ref<const std::string &>();
    const auto &pem = body["certificate"].get_ref<const std::string &>();
    const auto &proof = body["proof"].get_ref<const std::string &>();
    const auto &name = body["name"].get_ref<const std::string &>();
    if (token.size() != 64 || pem.size() > 4096 || proof.empty() || proof.size() > 1024 || proof.size() % 2 != 0 ||
        name.empty() || name.size() > 128 || std::ranges::any_of(name, [](unsigned char ch) { return ch < 32; }) ||
        !std::ranges::all_of(proof, [](unsigned char ch) { return std::isxdigit(ch); })) {
      return qr_pairing_reply(response, {{"status", false}, {"error", "invalid_request"}}, status::client_error_bad_request);
    }
    bool verified = false;
    const bool paired = local_pairing_invite.redeem(token, [&] {
      auto cert = crypto::x509(pem);
      verified = cert && crypto::verify256(cert, "StarCore QR pairing v1\n" + token, util::from_hex_vec(proof, true));
      return verified && nvhttp::register_qr_client(name, std::move(cert));
    });
    BOOST_LOG(info) << "[QR_PAIRING] result="sv << (paired ? "ok" : "rejected");
    if (!paired) {
      return qr_pairing_reply(response, {{"status", false}, {"error", verified ? "registration_failed" : "invalid_invite"}}, status::client_error_forbidden);
    }
    qr_pairing_reply(response, {{"status", true}});
  }
#endif

  /**
   * @brief Reset the display device persistence.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/reset-display-device-persistence| POST| null}
   */
  void resetDisplayDevicePersistence(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = display_device::reset_persistence();
    send_response(response, output_tree);
  }

  /**
   * @brief Authenticate a Web UI request and restart the Sunshine process.
   *
   * @param response HTTP response used for authentication or CSRF failures.
   * @param request HTTP request carrying the client identity and CSRF token.
   *
   * @api_examples{/api/restart| POST| null}
   */
  void restart(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    // We may not return from this call
    platf::restart();
  }

  /**
   * @brief Get ViGEmBus driver version and installation status.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/vigembus/status| GET| null}
   */
  void getViGEmBusStatus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;

#ifdef _WIN32
    std::string version_str;
    bool installed = false;
    bool version_compatible = false;

    // Check if ViGEmBus driver exists
    std::filesystem::path driver_path = std::filesystem::path(std::getenv("SystemRoot") ? std::getenv("SystemRoot") : "C:\\Windows") / "System32" / "drivers" / "ViGEmBus.sys";

    if (std::filesystem::exists(driver_path)) {
      installed = platf::getFileVersionInfo(driver_path, version_str);
      if (installed) {
        // Parse version string to check compatibility (>= 1.17.0.0)
        std::vector<std::string> version_parts;
        std::stringstream ss(version_str);
        std::string part;
        while (std::getline(ss, part, '.')) {
          version_parts.push_back(part);
        }

        if (version_parts.size() >= 2) {
          int major = std::stoi(version_parts[0]);
          int minor = std::stoi(version_parts[1]);
          version_compatible = (major > 1) || (major == 1 && minor >= 17);
        }
      }
    }

    output_tree["installed"] = installed;
    output_tree["version"] = version_str;
    output_tree["version_compatible"] = version_compatible;
    output_tree["packaged_version"] = VIGEMBUS_PACKAGED_VERSION;
#else
    output_tree["error"] = "ViGEmBus is only available on Windows";
    output_tree["installed"] = false;
    output_tree["version"] = "";
    output_tree["version_compatible"] = false;
    output_tree["packaged_version"] = "";
#endif

    send_response(response, output_tree);
  }

  /**
   * @brief Inspect USB/IP driver health without modifying any devices.
   * @param response HTTP response.
   * @param request Authenticated Web UI request.
   */
  void getUsbIpDriverStatus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }
    auto result = usbip::driver_status();
    result["streaming"] = rtsp_stream::session_count() != 0;
    send_response(response, result);
  }

  /**
   * @brief Start a fixed-purpose driver repair only on an idle, authenticated host.
   * @param response HTTP response.
   * @param request CSRF-protected Web UI request; no device IDs or commands are accepted.
   */
  void repairUsbIpDriver(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request) || !validate_csrf_token(response, request, get_client_id(request))) {
      return;
    }
    if (rtsp_stream::session_count() != 0) {
      send_response(response, {{"status", false}, {"error", "streaming"}});
      return;
    }
    send_response(response, usbip::repair_driver());
  }

  /**
   * @brief Install ViGEmBus driver with elevated permissions.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/vigembus/install| POST| null}
   */
  void installViGEmBus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    std::string client_id = get_client_id(request);
    if (!validate_csrf_token(response, request, client_id)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;

#ifdef _WIN32
    // Get the path to the packaged ViGEmBus installer.
    const std::filesystem::path installer_path = platf::appdata().parent_path() / "third-party" / "vigembus_installer.exe";

    if (!std::filesystem::exists(installer_path)) {
      output_tree["status"] = false;
      output_tree["error"] = "ViGEmBus installer not found";
      send_response(response, output_tree);
      return;
    }

    // Run the installer with elevated permissions
    std::error_code ec;
    boost::filesystem::path working_dir = boost::filesystem::path(installer_path.string()).parent_path();
    boost::process::v1::environment env = boost::this_process::environment();

    // Run with elevated permissions, non-interactive
    const std::string install_cmd = std::format("{} /quiet", installer_path.string());
    auto child = platf::run_command(true, false, install_cmd, working_dir, env, nullptr, ec, nullptr);

    if (ec) {
      output_tree["status"] = false;
      output_tree["error"] = "Failed to start installer: " + ec.message();
      send_response(response, output_tree);
      return;
    }

    // Wait for the installer to complete
    child.wait(ec);

    if (ec) {
      output_tree["status"] = false;
      output_tree["error"] = "Installer failed: " + ec.message();
    } else {
      int exit_code = child.exit_code();
      output_tree["status"] = (exit_code == 0);
      output_tree["exit_code"] = exit_code;
      if (exit_code != 0) {
        output_tree["error"] = std::format("Installer exited with code {}", exit_code);
      }
    }
#else
    output_tree["status"] = false;
    output_tree["error"] = "ViGEmBus installation is only available on Windows";
#endif

    send_response(response, output_tree);
  }

  /**
   * @brief Get VB-CABLE availability for client microphone uplink.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/mic-uplink/status| GET| null}
   */
  void getMicUplinkStatus(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["enabled"] = config::audio.mic_uplink;
    output_tree["device"] = config::audio.mic_uplink_device;
    output_tree["download_url"] = "https://download.vb-audio.com/Download_CABLE/VBCABLE_Driver_Pack45.zip";
    output_tree["official_url"] = "https://vb-audio.com/Cable/";

#ifdef _WIN32
    output_tree["available"] = platf::mic_uplink::available(config::audio.mic_uplink_device);
#else
    output_tree["available"] = false;
    output_tree["error"] = "Client microphone uplink is only available on Windows";
#endif

    send_response(response, output_tree);
  }

  /**
   * @brief Get the currently available display devices.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   *
   * @api_examples{/api/display-devices| GET| null}
   */
  void getDisplayDevices(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }

    print_req(request);

    nlohmann::json output_tree;
    output_tree["status"] = true;
    output_tree["devices"] = nlohmann::json::array();

    for (const auto &device : display_device::enumerate_devices()) {
      nlohmann::json device_tree;
      device_tree["device_id"] = device.m_device_id;
      device_tree["display_name"] = device.m_display_name;
      device_tree["friendly_name"] = device.m_friendly_name;
      device_tree["active"] = device.m_info.has_value();
      device_tree["primary"] = device.m_info ? device.m_info->m_primary : false;
      output_tree["devices"].push_back(std::move(device_tree));
    }

    send_response(response, output_tree);
  }

  /**
   * @brief Checks whether a directory entry qualifies as an executable file.
   * @param entry The directory entry to check.
   * @param status The cached file status for the entry.
   * @return True if the file should be included in an executable-type listing.
   */
  bool is_browsable_executable([[maybe_unused]] const fs::directory_entry &entry, [[maybe_unused]] const fs::file_status &status) {
#ifdef _WIN32
    auto ext = entry.path().extension().string();
    boost::algorithm::to_lower(ext);
    return ext == ".exe" || ext == ".bat" || ext == ".cmd" || ext == ".com" || ext == ".ps1";
#else
    const auto perms = status.permissions();
    return (perms & fs::perms::owner_exec) != fs::perms::none ||
           (perms & fs::perms::group_exec) != fs::perms::none ||
           (perms & fs::perms::others_exec) != fs::perms::none;
#endif
  }

  /**
   * @brief Encode a native filesystem path as UTF-8 for the Web UI.
   * @param path Filesystem path.
   * @return UTF-8 path.
   */
  static std::string browse_path_utf8(const fs::path &path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
  }

#ifdef _WIN32
  /**
   * @brief Builds a JSON array of available Windows drive letters.
   * @return JSON array of drive-letter entries.
   */
  nlohmann::json get_windows_drives() {
    nlohmann::json entries = nlohmann::json::array();
    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
      if (drives & (1 << i)) {
        const auto drive_letter = static_cast<char>('A' + i);
        const auto drive_path = std::string(1, drive_letter) + ":\\";
        nlohmann::json entry;
        entry["name"] = drive_path;
        entry["type"] = "directory";
        entry["path"] = drive_path;
        entries.push_back(entry);
      }
    }
    return entries;
  }
#endif

  /**
   * @brief Lists, filters, and sorts the entries of a directory for the browse API.
   * @param dir_path The directory to list.
   * @param type_str Filter type: "directory", "executable", "file", or "any".
   * @return Sorted JSON array of entry objects with name/type/path fields.
   */
  nlohmann::json build_browse_entries(const fs::path &dir_path, const std::string &type_str) {
    nlohmann::json entries = nlohmann::json::array();

    std::error_code iter_ec;
    for (auto it = fs::directory_iterator(dir_path, fs::directory_options::skip_permission_denied, iter_ec);
         !iter_ec && it != fs::directory_iterator();
         it.increment(iter_ec)) {
      try {
        const auto status = it->status();
        const bool is_dir = fs::is_directory(status);

        if (const bool is_regular = fs::is_regular_file(status); !is_dir && !is_regular) {
          continue;
        }

        // Apply type filter (directories are always included for navigation)
        if (type_str == "directory" && !is_dir) {
          continue;
        }

        if (type_str == "executable" && !is_dir && !is_browsable_executable(*it, status)) {
          continue;
        }

        nlohmann::json file_entry;
        file_entry["name"] = browse_path_utf8(it->path().filename());
        file_entry["path"] = browse_path_utf8(it->path());
        file_entry["type"] = is_dir ? "directory" : "file";
        entries.push_back(file_entry);
      } catch (const fs::filesystem_error &e) {
        BOOST_LOG(debug) << "BrowseDirectory: skipping entry due to error: "sv << e.what();
      }
    }

    if (iter_ec) {
      BOOST_LOG(debug) << "BrowseDirectory: directory iteration error: "sv << iter_ec.message();
    }

    // Sort: directories first, then files; both case-insensitively alphabetical
    std::sort(entries.begin(), entries.end(), [](const nlohmann::json &a, const nlohmann::json &b) {
      const bool a_dir = (a["type"] == "directory");
      if (const bool b_dir = (b["type"] == "directory"); a_dir != b_dir) {
        return a_dir && !b_dir;
      }
      auto a_name = a["name"].get<std::string>();
      auto b_name = b["name"].get<std::string>();
      boost::algorithm::to_lower(a_name);
      boost::algorithm::to_lower(b_name);
      return a_name < b_name;
    });

    return entries;
  }

  /**
   * @brief Browse the server filesystem, optionally restricting the result to directories.
   * @param response The HTTP response object.
   * @param request The HTTP request object.
   * @param directories_only Force the directory filter for the File Transfer picker.
   * @note On Windows, an empty or root path returns the list of available drive letters.
   * @note On non-Windows, an empty path defaults to the filesystem root ("/").
   *
   * @api_examples{/api/browse?path=/home/user&type=directory| GET| null}
   */
  static void browse_paths(const resp_https_t &response, const req_https_t &request, bool directories_only) {
    try {
      const auto query_params = request->parse_query_string();

      std::string path_str;
      if (const auto path_it = query_params.find("path"); path_it != query_params.end()) {
        path_str = path_it->second;
      }

      std::string type_str = "any";
      if (directories_only) {
        type_str = "directory";
      } else if (const auto type_it = query_params.find("type"); type_it != query_params.end() && !type_it->second.empty()) {
        type_str = type_it->second;
      }

      nlohmann::json output_tree;

#ifdef _WIN32
      // On Windows with an empty or root path, return the list of available drive letters
      if (path_str.empty() || path_str == "/" || path_str == "\\") {
        output_tree["path"] = "";
        output_tree["parent"] = "";
        output_tree["entries"] = get_windows_drives();
        send_response(response, output_tree);
        return;
      }
#else
      // On non-Windows, default an empty path to the filesystem root
      if (path_str.empty()) {
        path_str = "/";
      }
#endif

      // Normalize the path
      fs::path dir_path = fs::weakly_canonical(fs::path(std::u8string(path_str.begin(), path_str.end())));

      // If the path points to a file, use its parent directory
      std::error_code ec;
      if (fs::is_regular_file(dir_path, ec)) {
        dir_path = dir_path.parent_path();
      }

      // If the path doesn't exist, try the parent
      if (!fs::exists(dir_path, ec)) {
        dir_path = dir_path.parent_path();
      }

      if (!fs::is_directory(dir_path, ec)) {
        bad_request(response, request, "Path is not a directory");
        return;
      }

      output_tree["path"] = browse_path_utf8(dir_path);

      // Determine the parent path for the "Up" navigation
      const fs::path parent = dir_path.parent_path();
#ifdef _WIN32
      // At a drive root (e.g., C:\) the parent equals itself; signal the drive list with an empty string
      output_tree["parent"] = (parent == dir_path) ? "" : browse_path_utf8(parent);
#else
      output_tree["parent"] = browse_path_utf8(parent);
#endif

      output_tree["entries"] = build_browse_entries(dir_path, type_str);
      send_response(response, output_tree);
    } catch (const fs::filesystem_error &e) {
      BOOST_LOG(warning) << "BrowseDirectory: "sv << e.what();
      bad_request(response, request, e.what());
    }
  }

  /**
   * @brief Browse files for authenticated Web UI application settings.
   * @param response HTTPS response.
   * @param request Authenticated browse request.
   */
  void browseDirectory(const resp_https_t &response, const req_https_t &request) {
    if (authenticate(response, request)) {
      print_req(request);
      browse_paths(response, request, false);
    }
  }

#ifdef _WIN32
  /**
   * @brief Select a host folder using the desktop user's permissions.
   * @param response HTTPS response.
   * @param request Authenticated browse request.
   */
  void browseFileTransferDirectory(const resp_https_t &response, const req_https_t &request) {
    if (!authenticate(response, request)) {
      return;
    }
    try {
      platf::with_desktop_user([&] {
        browse_paths(response, request, true);
      });
    } catch (const std::exception &) {
      bad_request(response, request, "Unable to browse folders for the desktop user");
    }
  }
#endif

  /**
   * @brief Start the HTTPS configuration server.
   */
  void start() {
    platf::set_thread_name("confighttp");
    const auto shutdown_event = mail::man->event<bool>(mail::shutdown);

    const auto port_https = net::map_port(PORT_HTTPS);
    const auto address_family = net::af_from_enum_string(config::sunshine.address_family);

    https_server_t server {config::nvhttp.cert, config::nvhttp.pkey};

    // Helper to create page handler lambdas without repeating the signature
    auto page_handler = [](const char *file, bool require_auth = true, bool redirect_if_username = false) {
      return [file, require_auth, redirect_if_username](const resp_https_t &response, const req_https_t &request) {
        getPage(response, request, file, require_auth, redirect_if_username);
      };
    };

    // Default resource handlers
    const https_handler_t bad_request_handler = [](const resp_https_t &response, const req_https_t &request) {
      bad_request(response, request);
    };
    const https_handler_t not_found_handler = [](const resp_https_t &response, const req_https_t &request) {
      not_found(response, request);
    };

    // error by default
    server.default_resource["DELETE"] = bad_request_handler;
    server.default_resource["PATCH"] = bad_request_handler;
    server.default_resource["POST"] = bad_request_handler;
    server.default_resource["PUT"] = bad_request_handler;
    server.default_resource["GET"] = not_found_handler;

    // web pages
    server.resource["^/$"]["GET"] = page_handler("index.html");
    server.resource["^/apps/?$"]["GET"] = page_handler("apps.html");
    server.resource["^/clients/?$"]["GET"] = page_handler("clients.html");
    server.resource["^/config/?$"]["GET"] = page_handler("config.html");
    server.resource["^/featured/?$"]["GET"] = page_handler("featured.html");
    server.resource["^/logout/?$"]["GET"] = page_handler("logout.html", false);
    server.resource["^/login/?$"]["GET"] = page_handler("login.html", false);
    server.resource["^/password/?$"]["GET"] = page_handler("password.html");
    server.resource["^/pin/?$"]["GET"] = page_handler("pin.html");
    server.resource["^/remote-play$"]["GET"] = page_handler("remote-play.html");
    server.resource["^/file-transfer$"]["GET"] = page_handler("file-transfer.html");
    server.resource["^/troubleshooting/?$"]["GET"] = page_handler("troubleshooting.html");
    server.resource["^/welcome/?$"]["GET"] = page_handler("welcome.html", false, true);

    // rest api
    server.resource["^/api/browse$"]["GET"] = browseDirectory;
    server.resource["^/api/login$"]["POST"] = login;
    server.resource["^/api/logout$"]["POST"] = logout;
    server.resource["^/api/apps$"]["GET"] = getApps;
    server.resource["^/api/apps$"]["POST"] = saveApp;
    server.resource["^/api/apps/([0-9]+)$"]["DELETE"] = deleteApp;
    server.resource["^/api/apps/close$"]["POST"] = closeApp;
    server.resource["^/api/clients/list$"]["GET"] = getClients;
    server.resource["^/api/clients/unpair$"]["POST"] = unpair;
    server.resource["^/api/clients/unpair-all$"]["POST"] = unpairAll;
    server.resource["^/api/clients/update$"]["POST"] = updateClient;
    server.resource["^/api/remote-play$"]["POST"] = manageRemotePlay;
    server.resource["^/api/remote-play/settings$"]["GET"] = getRemotePlaySettings;
    server.resource["^/api/remote-play/settings$"]["POST"] = saveRemotePlaySettings;
    server.resource["^/api/remote-play/derp-check$"]["POST"] = checkRemotePlayDerpMap;
    server.resource["^/api/file-transfer/settings$"]["GET"] = getFileTransferSettings;
#ifdef _WIN32
    server.resource["^/api/file-transfer/settings$"]["POST"] = saveFileTransferSettings;
    server.resource["^/api/file-transfer/browse$"]["GET"] = browseFileTransferDirectory;
#endif
    server.resource["^/api/config$"]["GET"] = getConfig;
    server.resource["^/api/config$"]["POST"] = saveConfig;
    server.resource["^/api/configLocale$"]["GET"] = getLocale;
    server.resource["^/api/covers/([0-9]+)$"]["GET"] = getCover;
    server.resource["^/api/covers/upload$"]["POST"] = uploadCover;
    server.resource["^/api/csrf-token$"]["GET"] = getCSRFToken;
    server.resource["^/api/password$"]["POST"] = savePassword;
    server.resource["^/api/pin$"]["POST"] = savePin;
#ifdef _WIN32
    server.resource["^/api/pairing/qr/addresses$"]["GET"] = getPairingQrAddresses;
    server.resource["^/api/pairing/qr$"]["POST"] = createPairingQr;
    server.resource["^/api/pairing/qr/redeem$"]["POST"] = redeemPairingQr;
#endif
    server.resource["^/api/logs$"]["GET"] = getLogs;
    server.resource["^/api/reset-display-device-persistence$"]["POST"] = resetDisplayDevicePersistence;
    server.resource["^/api/restart$"]["POST"] = restart;
    server.resource["^/api/vigembus/status$"]["GET"] = getViGEmBusStatus;
    server.resource["^/api/usbip/driver/status$"]["GET"] = getUsbIpDriverStatus;
    server.resource["^/api/usbip/driver/repair$"]["POST"] = repairUsbIpDriver;
    server.resource["^/api/vigembus/install$"]["POST"] = installViGEmBus;
    server.resource["^/api/mic-uplink/status$"]["GET"] = getMicUplinkStatus;
    server.resource["^/api/display-devices$"]["GET"] = getDisplayDevices;

    // static/dynamic resources
    server.resource["^/images/sunshine.ico$"]["GET"] = getFaviconImage;
    server.resource["^/images/logo-sunshine-45.png$"]["GET"] = getSunshineLogoImage;
    server.resource["^/assets\\/.+$"]["GET"] = getAsset;

    server.config.reuse_address = true;
    server.config.address = net::get_bind_address(address_family);
    server.config.port = port_https;

    const auto display_addr = net::get_bind_address_url_host();

    auto accept_and_run = [&](auto *server) {
      try {
        platf::set_thread_name("confighttp::tcp");
        server->start([&display_addr](const unsigned short port) {
          BOOST_LOG(info) << "Configuration UI available at [https://"sv << display_addr << ":" << port << "]";
        });
      } catch (boost::system::system_error &err) {
        // It's possible the exception gets thrown after calling server->stop() from a different thread
        if (shutdown_event->peek()) {
          return;
        }

        BOOST_LOG(fatal) << "Couldn't start Configuration HTTPS server on port ["sv << port_https << "]: "sv << err.what();
        shutdown_event->raise(true);
        return;
      }
    };
    std::jthread tcp {accept_and_run, &server};

    // Wait for any event
    shutdown_event->view();

    server.stop();

    tcp.join();
    browser_sessions.clear();
  }
}  // namespace confighttp
