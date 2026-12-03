#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    2026 - Ported for the ReXGlue fork
 */

#include <cstdint>

namespace rex::net {

// The Winsock version guest sockets run on: the host is always started at 2.2,
// whatever the title asks for. Asking the host for the title's version made a
// title that asks for 0 (or any version the host refuses) fail WSAStartup and
// skip its network setup (COD3 multiplayer, edge 272dc8eab).
inline constexpr uint16_t kWsaHostVersion = 0x0202;

// The versions xam writes into the title's WSADATA: the one it asked for (xam
// takes any version) and 2.2 as the highest.
struct WsaStartupVersions {
  uint16_t version;
  uint16_t version_high;

  constexpr bool operator==(const WsaStartupVersions&) const = default;
};

constexpr WsaStartupVersions WsaStartupGuestVersions(uint16_t requested) {
  return {requested, kWsaHostVersion};
}

}  // namespace rex::net
