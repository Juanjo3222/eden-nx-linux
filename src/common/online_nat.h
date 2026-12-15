// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <optional>

#include "common/common_types.h"

// This console's external IPv4, as observed from the nncs NAT-check reply. Used by
// ssl/online_nat_rewrite.h to fix up outgoing station URLs.
namespace Common::OnlineNat {

void SetObservedExternalIp(std::array<u8, 4> ip);
std::optional<std::array<u8, 4>> GetObservedExternalIp();

// The external UDP port the NAT check saw for the game socket bound to local_port. A router
// that translates ports makes the local port useless to peers; this is the one they reach.
void SetObservedPortMapping(u16 local_port, u16 external_port);
std::optional<u16> GetExternalPortFor(u16 local_port);

} // namespace Common::OnlineNat
