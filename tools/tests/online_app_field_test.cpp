// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdlib>
#include <iostream>
#include <string>

#include "web_service/online_app_field.h"

using nlohmann::json;
using WebService::OnlineApi::Detail::ParsePresenceAppField;

void TestPresenceAppField() {
    const auto require = [](bool passed, const char* description) {
        if (!passed) {
            std::cerr << description << '\n';
            std::exit(1);
        }
    };
    const auto parse = [](const std::string& text) {
        return ParsePresenceAppField(json{{"app_field", text}});
    };
    constexpr char expected[] = "Flag\0\0Mode\0private\0\0";
    require(parse(R"({"Mode":"private","Flag":""})") ==
                std::string(expected, sizeof(expected) - 1),
            "Preserve only supplied values and the terminating empty key");
    constexpr char private_session[] = "Full\0" "0\0InGame\0" "1\0Mode\0cPrivate\0SessionId\0"
                                       "synthetic-room\0\0";
    require(parse(R"({"Mode":"cPrivate","SessionId":"synthetic-room","InGame":"1","Full":"0"})") ==
                std::string(private_session, sizeof(private_session) - 1),
            "Pass through the wire's session values without inventing or replacing any");
    require(parse(json{{"K", std::string(188, 'x')}}.dump()).size() == 192,
            "Accept exactly the guest capacity including the terminator");
    require(parse(json{{"K", std::string(189, 'x')}}.dump()).empty(),
            "Reject a payload that would truncate a guest field");
    require(ParsePresenceAppField(json::object()).empty(), "Absent field is optional");
    require(ParsePresenceAppField(json{{"app_field", json::object()}}).empty(),
            "Wire field must be a JSON string");
    for (const auto* invalid : {"[1]", "{", "{}", R"({"":""})", R"({"a":1})",
                                R"({"a\u0000b":"c"})", R"({"a":"b\u0000c"})"}) {
        require(parse(invalid).empty(), "Malformed data must not enter the guest cache");
    }
    require(parse(std::string(4097, ' ')).empty(), "Bound the input before JSON parsing");
}
