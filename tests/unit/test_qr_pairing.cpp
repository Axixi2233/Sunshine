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

/** @brief Verify QR pairing address filtering for IPv4-only, dual-stack IPv6 (ULA + GUA), and bind restrictions. */
TEST(QrPairing, FiltersIpv4AndIpv6PairingAddresses) {
  const std::vector<std::string> candidates {
    "127.0.0.1",
    "::1",
    "192.168.31.228",
    "::ffff:192.168.31.228",
    "fe80::1",
    "ff02::1",
    "fd12:3456:789a::1",
    "240e:390:1234:5678::10",
    "1.2.3.4",
    "not-an-ip",
  };

  // IPv4-only listening hides all IPv6 addresses and non-LAN IPv4 under LAN policy.
  const auto ipv4_only = qr_pairing::filter_pairing_addresses(candidates, {net::LAN, net::IPV4, "0.0.0.0"});
  EXPECT_EQ(ipv4_only, (std::vector<std::string> {"192.168.31.228"}));

  // Dual-stack listening includes LAN IPv4 plus ULA and global unicast IPv6, excluding loopback/link-local/multicast.
  const auto dual_lan = qr_pairing::filter_pairing_addresses(candidates, {net::LAN, net::BOTH, "::"});
  EXPECT_EQ(dual_lan, (std::vector<std::string> {"192.168.31.228", "fd12:3456:789a::1", "240e:390:1234:5678::10"}));

  // Explicit bind address narrows the list to that single matching address.
  const auto bound_v6 = qr_pairing::filter_pairing_addresses(candidates, {net::LAN, net::BOTH, "240e:390:1234:5678::10"});
  EXPECT_EQ(bound_v6, (std::vector<std::string> {"240e:390:1234:5678::10"}));

  // WAN policy also permits public IPv4 addresses when present on an adapter, ordered before IPv6.
  const auto dual_wan = qr_pairing::filter_pairing_addresses(candidates, {net::WAN, net::BOTH, "::"});
  EXPECT_EQ(dual_wan, (std::vector<std::string> {"192.168.31.228", "1.2.3.4", "fd12:3456:789a::1", "240e:390:1234:5678::10"}));

  // PC-only Web UI disables QR pairing addresses.
  EXPECT_TRUE(qr_pairing::filter_pairing_addresses(candidates, {net::PC, net::BOTH, "::"}).empty());

  // Even when IPv6 appears first in the candidate list, IPv4 stays primary followed by ULA then global IPv6.
  const std::vector<std::string> ipv6_first {
    "240e:390:1234:5678::10",
    "fd12:3456:789a::1",
    "192.168.31.228",
    "172.25.48.1",
  };
  const auto ordered = qr_pairing::filter_pairing_addresses(ipv6_first, {net::LAN, net::BOTH, "::"});
  EXPECT_EQ(ordered, (std::vector<std::string> {
    "192.168.31.228",
    "172.25.48.1",
    "fd12:3456:789a::1",
    "240e:390:1234:5678::10",
  }));
}

/** @brief Verify redemption authorization for LAN IPv4, ULA IPv6, same-/64 global IPv6, and WAN policy. */
TEST(QrPairing, AuthorizesSameSubnetAndWanIpv6Redemption) {
  const std::vector<std::string> host_addresses {
    "192.168.31.228",
    "240e:390:1234:5678::10",
    "fe80::1",
  };

  // LAN policy allows LAN IPv4, ULA IPv6, and global IPv6 sharing the host's /64 prefix.
  EXPECT_TRUE(qr_pairing::is_pairing_source_allowed("192.168.31.50", net::LAN, host_addresses));
  EXPECT_TRUE(qr_pairing::is_pairing_source_allowed("::ffff:192.168.31.50", net::LAN, host_addresses));
  EXPECT_TRUE(qr_pairing::is_pairing_source_allowed("fd12:3456:789a::2", net::LAN, host_addresses));
  EXPECT_TRUE(qr_pairing::is_pairing_source_allowed("240e:390:1234:5678::99", net::LAN, host_addresses));

  // LAN policy rejects remote global IPv6 on a different /64 prefix and remote IPv4.
  EXPECT_FALSE(qr_pairing::is_pairing_source_allowed("240e:390:9999:8888::99", net::LAN, host_addresses));
  EXPECT_FALSE(qr_pairing::is_pairing_source_allowed("8.8.8.8", net::LAN, host_addresses));
  EXPECT_FALSE(qr_pairing::is_pairing_source_allowed("invalid", net::LAN, host_addresses));

  // WAN policy permits remote global IPv6 and IPv4 peers while still rejecting multicast/unspecified.
  EXPECT_TRUE(qr_pairing::is_pairing_source_allowed("240e:390:9999:8888::99", net::WAN, host_addresses));
  EXPECT_TRUE(qr_pairing::is_pairing_source_allowed("8.8.8.8", net::WAN, host_addresses));
  EXPECT_FALSE(qr_pairing::is_pairing_source_allowed("::", net::WAN, host_addresses));
  EXPECT_FALSE(qr_pairing::is_pairing_source_allowed("ff02::1", net::WAN, host_addresses));

  // PC-only Web UI rejects all QR redemptions.
  EXPECT_FALSE(qr_pairing::is_pairing_source_allowed("127.0.0.1", net::PC, host_addresses));
}
