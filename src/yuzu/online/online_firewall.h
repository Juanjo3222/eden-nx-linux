// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QString>

// Windows Firewall state for this executable. Peers in a P2P match reach the emulator on
// inbound UDP; Windows asks about that the first time a game listens, and a dialog closed by
// accident (a controller button) leaves Block rules that make every join fail (2618-0513).
namespace OnlineFirewall {

enum class State {
    Unknown, // not Windows, or the query failed
    Allowed, // an enabled inbound Allow rule exists and none blocks
    NoRule,  // Windows will ask the first time a game listens
    Blocked, // an enabled inbound Block rule exists for this executable
};

// Runs a short PowerShell query (a couple of seconds): call it off the UI thread.
State Query();

// Asks for elevation (UAC) and turns this executable's inbound rules into Allow rules for
// private and public networks, adding one if none exists. Blocks until done. Returns
// false if the user declined elevation or it failed.
bool Allow();

} // namespace OnlineFirewall
