// SPDX-License-Identifier: GPL-2.0-or-later

#include <iostream>

#include "common/online_compatible_titles.h"

int main() {
    using Online::CompatibleTitles::IsVersionOk;
    constexpr u64 splatoon3 = 0x0100c2500fc20000;
    constexpr u64 splatoon2 = 0x0100f8f0000a2000;

    if (!Online::CompatibleTitles::Table().contains(splatoon3) ||
        !Online::CompatibleTitles::Table().at(splatoon3).empty() ||
        IsVersionOk(splatoon3, "12.0.1") || IsVersionOk(splatoon3, "") ||
        IsVersionOk(splatoon3, "12.0.2")) {
        std::cerr << "Splatoon 3 must never use hardcoded legacy version admission\n";
        return 1;
    }

    if (!IsVersionOk(splatoon2, "5.5.2") || IsVersionOk(splatoon2, "5.5.1") ||
        IsVersionOk(splatoon2, "5.5.3")) {
        std::cerr << "Splatoon 2 compatibility must remain unchanged\n";
        return 1;
    }

    return 0;
}
