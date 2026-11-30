/**
 * @file tests/unit/test_qr_pairing.cpp
 * @brief Tests for single-use QR pairing invitations.
 */
#include "src/qr_pairing.h"

#include <atomic>
#include <gtest/gtest.h>
#include <thread>

/** @brief A new invitation replaces the old one and expires at the advertised deadline. */
TEST(QrPairing, ReplacesAndExpiresInvitations) {
  qr_pairing::invitation invite;
  const qr_pairing::clock::time_point start {};
  invite.issue("old", start);
  invite.issue("new", start);
  EXPECT_FALSE(invite.redeem("old", [] {
    return true;
  },
                             start));
  EXPECT_FALSE(invite.redeem("new", [] {
    return true;
  },
                             start + qr_pairing::lifetime));
}

/** @brief Invalid proofs and persistence errors leave the current invitation usable. */
TEST(QrPairing, ConsumesOnlyAfterAuthorization) {
  qr_pairing::invitation invite;
  const qr_pairing::clock::time_point now {};
  invite.issue("secret", now);
  EXPECT_FALSE(invite.redeem("bad", [] {
    ADD_FAILURE() << "Invalid token reached authorization";
    return true;
  },
                             now));
  EXPECT_FALSE(invite.redeem("secret", [] {
    return false;
  },
                             now));
  EXPECT_TRUE(invite.redeem("secret", [] {
    return true;
  },
                            now));
  EXPECT_FALSE(invite.redeem("secret", [] {
    return true;
  },
                             now));
}

/** @brief Only one of two simultaneous redemption attempts may register a device. */
TEST(QrPairing, AllowsOneConcurrentRedemption) {
  qr_pairing::invitation invite;
  invite.issue("secret");
  std::atomic<int> authorizations {};
  const auto redeem = [&] {
    invite.redeem("secret", [&] {
      ++authorizations;
      return true;
    });
  };
  {
    const std::jthread first(redeem);
    const std::jthread second(redeem);
  }
  EXPECT_EQ(authorizations.load(), 1);
}
