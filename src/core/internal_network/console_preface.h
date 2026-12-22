// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Console identity by pass (vps_server SAME_HOUSE_DESIGN.md A.1-A.2). Pure header, no emulator
// dependencies, so a stand-alone test can include it.
//
// EDEN_NX2_DUSK_CONSOLE = the console ticket the front door returned at check-in (32
// lower-case hex characters; PLAY-BETA.cmd reads it from user\beta\console.txt). When it is set and valid, every TCP
// connection that Socket::Connect redirects to the configured server (127.0.0.1:443 -> the server)
// starts with
//
//     DUSKC1 <32 hex ticket>\n        (ASCII, 40 bytes)
//
// sent once, before the first bytes the game sends on that socket (its TLS client hello). Nothing
// is received in answer. The same variable makes NetShare's hello say ident=pass, so a client does
// both or neither. Unset (or not 32 hex characters) = no preface, no hello word: byte for byte the
// behaviour without it. The ticket is never logged.

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace Network::ConsolePreface {

inline constexpr std::string_view kTag = "DUSKC1 ";
inline constexpr std::size_t kTicketChars = 32;
inline constexpr std::size_t kPrefaceBytes = 7 + kTicketChars + 1; // "DUSKC1 " + ticket + "\n" = 40

/// The ticket in `value` (surrounding blanks / CR / LF ignored), or nothing when it is not exactly
/// 32 lower-case hex characters (the front door's format; upper case is refused).
inline std::optional<std::string> ParseTicket(std::string_view value) {
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!value.empty() && blank(value.front())) value.remove_prefix(1);
    while (!value.empty() && blank(value.back())) value.remove_suffix(1);
    if (value.size() != kTicketChars) return std::nullopt;
    for (const char c : value) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); // lower case only
        if (!hex) return std::nullopt;
    }
    return std::string{value};
}

/// The preface line for a valid ticket.
inline std::string Make(std::string_view ticket) {
    std::string out;
    out.reserve(kPrefaceBytes);
    out.append(kTag).append(ticket).push_back('\n');
    return out;
}

/// Whether a connection gets the preface: a TCP connect that the redirect sent to another address.
/// Required on T28 so frontdoor.py can distinguish multiple consoles sharing a NAT/LAN IP.
inline bool Applies(bool is_stream, bool redirected, bool have_ticket) {
    return is_stream && redirected && have_ticket;
}

/// The preface bytes a socket still owes before the game's own data. Arm() at a redirected
/// connect; Flush() before each send until it is empty. A partial send keeps the rest, so the
/// bytes leave in order even on a non-blocking socket.
class Pending {
public:
    void Arm(std::string preface) { rest = std::move(preface); }
    void Clear() { rest.clear(); }
    [[nodiscard]] bool Empty() const { return rest.empty(); }
    [[nodiscard]] std::size_t Size() const { return rest.size(); }

    /// `send(const char*, std::size_t) -> long`: bytes sent (> 0), or <= 0 on an error / would
    /// block. Returns true when nothing is owed any more; false = stop, give the send's error to the
    /// caller (the preface stays owed; nothing of the game's data was sent).
    template <typename SendFn>
    bool Flush(SendFn&& send) {
        while (!rest.empty()) {
            const long sent = send(rest.data(), rest.size());
            if (sent <= 0) return false;
            rest.erase(0, static_cast<std::size_t>(sent) < rest.size() ? static_cast<std::size_t>(sent)
                                                                       : rest.size());
        }
        return true;
    }

private:
    std::string rest;
};

} // namespace Network::ConsolePreface
