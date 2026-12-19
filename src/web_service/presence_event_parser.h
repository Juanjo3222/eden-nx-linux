// SPDX-FileCopyrightText: Copyright 2026 citron Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace WebService::OnlineApi::Detail {

// A server event is only an invalidation hint. Keep no identity or room data
// from the stream, and wait for the complete event before refreshing cache.
class PresenceEventParser {
public:
    template <typename Refresh>
    bool Feed(std::string_view chunk, Refresh&& refresh) {
        for (const char c : chunk) {
            if (c == '\n' && after_cr) {
                after_cr = false;
                continue;
            }
            after_cr = (c == '\r');
            if (c == '\n' || c == '\r') {
                if (line.empty()) {
                    if (refresh_event && has_empty_data && !other_data) {
                        refresh();
                    }
                    refresh_event = has_empty_data = other_data = false;
                } else if (line == "event: refresh" || line == "event:refresh") {
                    refresh_event = true;
                } else if (line.starts_with("event:")) {
                    refresh_event = false;
                } else if (line == "data: {}" || line == "data:{}") {
                    other_data |= has_empty_data;
                    has_empty_data = true;
                } else if (line.starts_with("data:")) {
                    other_data = true;
                }
                line.clear();
                continue;
            }
            constexpr std::size_t max_line_size = 1024;
            if (line.size() >= max_line_size) {
                return false;
            }
            line.push_back(c);
        }
        return true;
    }

private:
    std::string line;
    bool after_cr = false;
    bool refresh_event = false;
    bool has_empty_data = false;
    bool other_data = false;
};

} // namespace WebService::OnlineApi::Detail
