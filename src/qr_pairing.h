/**
 * @file src/qr_pairing.h
 * @brief Expiring, single-use StarCore pairing invitations.
 */
#pragma once

#include <chrono>
#include <mutex>
#include <openssl/crypto.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace qr_pairing {
  using clock = std::chrono::steady_clock;  ///< Monotonic timer for invitation expiry.
  inline constexpr auto lifetime = std::chrono::minutes(2);  ///< Validity of a displayed code.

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
