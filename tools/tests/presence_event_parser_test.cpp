// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <stdexcept>
#include <string>

#include "web_service/presence_event_parser.h"

void TestPresenceEventParser() {
    using WebService::OnlineApi::Detail::PresenceEventParser;
    const auto require = [](bool value, const char* message) {
        if (!value) {
            throw std::runtime_error{message};
        }
    };
    PresenceEventParser parser;
    int refreshes = 0;
    const auto receive = [&] { ++refreshes; };
    require(parser.Feed(": keepalive\r\nevent: ref", receive), "first split chunk");
    require(parser.Feed("resh\r", receive), "split CRLF");
    require(parser.Feed("\ndata: {}\r\n", receive), "data alone must not dispatch");
    require(refreshes == 0, "do not refresh before blank line");
    require(parser.Feed("\r\n", receive), "final event line");
    require(refreshes == 1, "split event should refresh once");
    require(parser.Feed("event: ignored\ndata: {}\n\n"
                        "event: refresh\ndata: {\"x\":1}\n\n"
                        "event: refresh\ndata: {}\ndata: {}\n\n"
                        "data: {}\n\n", receive),
            "unknown events may be ignored");
    require(refreshes == 1, "untrusted or eventless payload did not invalidate");
    require(parser.Feed("event:refresh\rdata:{}\r\r"
                        "event: refresh\ndata: {}\n\n", receive),
            "consecutive bare-CR and LF events");
    require(refreshes == 3, "both complete events should arrive");
    PresenceEventParser oversized;
    require(!oversized.Feed(std::string(1025, 'x'), receive), "reject oversized line");
    require(refreshes == 3, "invalid input must not refresh");
}

#ifdef EDEN_PRESENCE_PARSER_STANDALONE
int main() {
    TestPresenceEventParser();
}
#endif
