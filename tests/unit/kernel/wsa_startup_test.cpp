/**
 * @file        kernel/wsa_startup_test.cpp
 * @brief       NetDll_WSAStartup: the host runs Winsock 2.2, the title gets
 *              the version it asked for
 *
 * @copyright   Copyright (c) 2026 ReXGlue fork contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include <rex/net/wsa_startup.h>

using rex::net::kWsaHostVersion;
using rex::net::WsaStartupGuestVersions;
using rex::net::WsaStartupVersions;

TEST_CASE("WSAStartup starts the host at 2.2", "[kernel][xnet]") {
  CHECK(kWsaHostVersion == 0x0202);  // MAKEWORD(2, 2)
}

TEST_CASE("WSAStartup gives the title the version it asked for", "[kernel][xnet]") {
  // The versions host Winsock accepts: the same as the host reported before
  // (wVersion = the request, wHighVersion = 2.2).
  CHECK(WsaStartupGuestVersions(0x0202) == WsaStartupVersions{0x0202, 0x0202});
  CHECK(WsaStartupGuestVersions(0x0101) == WsaStartupVersions{0x0101, 0x0202});
  // A version the host refuses: the title's setup goes on (COD3 asks for 0).
  CHECK(WsaStartupGuestVersions(0x0000) == WsaStartupVersions{0x0000, 0x0202});
  CHECK(WsaStartupGuestVersions(0x0303) == WsaStartupVersions{0x0303, 0x0202});
}
