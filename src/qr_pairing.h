/**
 * @file src/qr_pairing.h
 * @brief Expiring, single-use StarCore pairing invitations and address selection helpers.
 */
#pragma once

// standard includes
#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// lib includes
#include <boost/asio/ip/address.hpp>
#include <openssl/crypto.h>

// local includes
#include "network.h"

namespace qr_pairing {
  using clock = std::chrono::steady_clock;  ///< Monotonic timer for invitation expiry.
  inline constexpr auto lifetime = std::chrono::minutes(2);  ///< Validity of a displayed code.

  /**
   * @brief Network policy options controlling which host addresses can be advertised in QR codes.
   */
  struct address_filter_options_t {
    net::net_e web_ui_allowed {net::LAN};  ///< Configured `origin_web_ui_allowed` policy.
    net::af_e address_family {net::IPV4};  ///< Effective listening address family.
    std::string bind_address;  ///< Effective listening bind address, or wildcard/empty.
  };

  /**
   * @brief Check whether an IPv6 address is a routable unicast address suitable for QR pairing.
   *
   * Rejects unspecified (`::`), loopback (`::1`), link-local (`fe80::/10`), multicast (`ff00::/8`),
   * and IPv4-mapped IPv6 addresses.
   *
   * @param addr IPv6 address to validate.
   * @return True for ULA and global unicast IPv6 addresses.
   */
  [[nodiscard]] inline bool is_usable_ipv6_unicast(const boost::asio::ip::address_v6 &addr) {
    return !addr.is_unspecified() &&
           !addr.is_loopback() &&
           !addr.is_link_local() &&
           !addr.is_multicast() &&
           !addr.is_v4_mapped();
  }

  /**
   * @brief Check whether two usable IPv6 unicast addresses belong to the same `/64` LAN subnet.
   *
   * @param a First IPv6 address.
   * @param b Second IPv6 address.
   * @return True when both addresses are usable unicast IPv6 and share the same `/64` prefix.
   */
  [[nodiscard]] inline bool is_same_ipv6_lan_prefix(const boost::asio::ip::address_v6 &a, const boost::asio::ip::address_v6 &b) {
    if (!is_usable_ipv6_unicast(a) || !is_usable_ipv6_unicast(b)) {
      return false;
    }
    const auto a_bytes = a.to_bytes();
    const auto b_bytes = b.to_bytes();
    return std::equal(a_bytes.begin(), a_bytes.begin() + 8, b_bytes.begin());
  }

  /**
   * @brief Filter and normalize candidate host addresses for QR pairing.
   *
   * IPv4 addresses are filtered against `web_ui_allowed`. When `address_family` is `net::BOTH`,
   * usable unicast IPv6 addresses (both ULA and global unicast) are included so dual-stack hosts
   * without ULA can pair over IPv6.
   *
   * @param candidates Raw candidate IP strings, ordered by preference.
   * @param options Active Web UI access, address family, and bind address policy.
   * @return Deduplicated, normalized host addresses eligible for QR pairing.
   */
  [[nodiscard]] inline std::vector<std::string> filter_pairing_addresses(
    const std::vector<std::string> &candidates,
    const address_filter_options_t &options
  ) {
    if (options.web_ui_allowed < net::LAN) {
      return {};
    }

    boost::system::error_code bound_err;
    boost::asio::ip::address bound;
    if (!options.bind_address.empty()) {
      const auto parsed = boost::asio::ip::make_address(options.bind_address, bound_err);
      if (!bound_err) {
        bound = net::normalize_address(parsed);
      }
    }

    std::vector<std::string> ipv4_result;
    std::vector<std::string> ula_ipv6_result;
    std::vector<std::string> global_ipv6_result;
    for (const auto &candidate : candidates) {
      boost::system::error_code error;
      const auto parsed = boost::asio::ip::make_address(candidate, error);
      if (error) {
        continue;
      }

      const auto normalized = net::normalize_address(parsed);
      if (normalized.is_unspecified() || normalized.is_loopback() || normalized.is_multicast()) {
        continue;
      }
      if (!bound.is_unspecified() && normalized != bound) {
        continue;
      }

      const auto text = normalized.to_string();
      if (normalized.is_v4()) {
        const auto scope = net::from_address(text);
        if (scope == net::PC || scope > options.web_ui_allowed) {
          continue;
        }
        if (std::ranges::find(ipv4_result, text) == ipv4_result.end()) {
          ipv4_result.push_back(text);
        }
      } else {
        if (options.address_family == net::IPV4 || !is_usable_ipv6_unicast(normalized.to_v6())) {
          continue;
        }
        auto &bucket = net::from_address(text) == net::LAN ? ula_ipv6_result : global_ipv6_result;
        if (std::ranges::find(bucket, text) == bucket.end()) {
          bucket.push_back(text);
        }
      }
    }

    std::vector<std::string> result;
    result.reserve(ipv4_result.size() + ula_ipv6_result.size() + global_ipv6_result.size());
    result.insert(result.end(), std::make_move_iterator(ipv4_result.begin()), std::make_move_iterator(ipv4_result.end()));
    result.insert(result.end(), std::make_move_iterator(ula_ipv6_result.begin()), std::make_move_iterator(ula_ipv6_result.end()));
    result.insert(result.end(), std::make_move_iterator(global_ipv6_result.begin()), std::make_move_iterator(global_ipv6_result.end()));
    return result;
  }

  /**
   * @brief Determine whether a client endpoint is allowed to redeem a QR pairing invitation.
   *
   * When `web_ui_allowed` is `net::LAN`, allows standard LAN addresses as well as global IPv6
   * peers that share a `/64` prefix with one of the host's local IPv6 addresses. When
   * `web_ui_allowed` is `net::WAN`, allows public IPv4 and IPv6 peers as well.
   *
   * @param remote_ip Remote client IP string.
   * @param web_ui_allowed Configured `origin_web_ui_allowed` policy.
   * @param local_addresses Host adapter IP strings used to match `/64` IPv6 LAN prefixes.
   * @return True when the source endpoint is permitted to redeem an invitation.
   */
  [[nodiscard]] inline bool is_pairing_source_allowed(
    const std::string_view remote_ip,
    const net::net_e web_ui_allowed,
    const std::vector<std::string> &local_addresses
  ) {
    if (web_ui_allowed < net::LAN) {
      return false;
    }

    boost::system::error_code error;
    const auto parsed = boost::asio::ip::make_address(remote_ip, error);
    if (error) {
      return false;
    }

    const auto normalized = net::normalize_address(parsed);
    if (normalized.is_unspecified() || normalized.is_multicast()) {
      return false;
    }

    const auto scope = net::from_address(normalized.to_string());
    if (scope <= web_ui_allowed) {
      return true;
    }

    if (web_ui_allowed == net::LAN && normalized.is_v6() && is_usable_ipv6_unicast(normalized.to_v6())) {
      const auto remote_v6 = normalized.to_v6();
      for (const auto &local_str : local_addresses) {
        boost::system::error_code local_err;
        const auto local_parsed = boost::asio::ip::make_address(local_str, local_err);
        if (local_err) {
          continue;
        }
        const auto local_norm = net::normalize_address(local_parsed);
        if (local_norm.is_v6() && is_same_ipv6_lan_prefix(remote_v6, local_norm.to_v6())) {
          return true;
        }
      }
    }

    return false;
  }

  /** @brief Serialize invitation replacement and successful redemption. */
  class invitation {
  public:
    /**
     * @brief Replace the current invitation.
     * @param token Cryptographically random token encoded as hexadecimal.
     * @param now Time at which the new code is issued.
     */
    void issue(std::string token, clock::time_point now = clock::now()) {
      const std::lock_guard lock(mutex);
      secret = std::move(token);
      expires = now + lifetime;
    }

    /**
     * @brief Validate and consume an invitation only after device registration succeeds.
     * @param token Invitation supplied by the client.
     * @param authorize Operation that persists the authenticated client, returning success.
     * @param now Override for the time checked under the lock.
     * @return True when the code authorized a device.
     */
    bool redeem(std::string_view token, auto &&authorize, std::optional<clock::time_point> now = std::nullopt) {
      const std::lock_guard lock(mutex);
      if (secret.empty() || token.size() != secret.size() || now.value_or(clock::now()) >= expires ||
          CRYPTO_memcmp(token.data(), secret.data(), secret.size()) != 0 || !authorize()) {
        return false;
      }
      secret.clear();
      return true;
    }

  private:
    std::mutex mutex;  ///< Protects the token, expiry, and consumption.
    std::string secret;  ///< Current token, present only until redemption or replacement.
    clock::time_point expires;  ///< Expiry of the current token.
  };
}  // namespace qr_pairing
