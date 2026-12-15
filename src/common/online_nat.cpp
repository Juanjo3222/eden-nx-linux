// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <unordered_map>

#include "common/online_nat.h"

namespace Common::OnlineNat {

namespace {
std::mutex g_mutex;
std::optional<std::array<u8, 4>> g_external_ip;
std::unordered_map<u16, u16> g_port_map; // local -> external
} // Anonymous namespace

void SetObservedExternalIp(std::array<u8, 4> ip) {
    std::lock_guard lock{g_mutex};
    g_external_ip = ip;
}

std::optional<std::array<u8, 4>> GetObservedExternalIp() {
    std::lock_guard lock{g_mutex};
    return g_external_ip;
}

void SetObservedPortMapping(u16 local_port, u16 external_port) {
    std::lock_guard lock{g_mutex};
    if (g_port_map.size() > 256) {
        g_port_map.clear();
    }
    g_port_map[local_port] = external_port;
}

std::optional<u16> GetExternalPortFor(u16 local_port) {
    std::lock_guard lock{g_mutex};
    const auto it = g_port_map.find(local_port);
    if (it == g_port_map.end()) {
        return std::nullopt;
    }
    return it->second;
}

} // namespace Common::OnlineNat
