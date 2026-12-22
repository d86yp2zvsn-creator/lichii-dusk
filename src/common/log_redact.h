// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>
#include <string_view>

namespace Common::Log {

/// Whether an environment variable holds a value that must not reach a log: a key, token, pass,
/// secret, console id, server / share address or a CA / profile path. Decided by the name's
/// '_'-separated words (EDEN_NX2_DUSK_SELF_KEY, EDEN_NX2_ONLINE_SERVER, EDEN_NX2_DUSK_SHARE ...).
[[nodiscard]] inline bool IsSecretVariable(std::string_view name) {
    constexpr std::string_view Words[] = {"TOKEN",  "KEY",     "KEYS",    "PASS",     "PASSWORD",
                                          "SECRET", "SHARE",   "SERVER",  "CONSOLE",  "CA",
                                          "CERT",   "PROFILES", "WEBHOOK", "INVITE",  "AUTH",
                                          "DUMP"};
    size_t begin = 0;
    while (begin <= name.size()) {
        size_t end = name.find('_', begin);
        if (end == std::string_view::npos) {
            end = name.size();
        }
        const std::string_view word = name.substr(begin, end - begin);
        for (const std::string_view secret : Words) {
            if (word == secret) {
                return true;
            }
        }
        begin = end + 1;
    }
    return false;
}

/// "NAME=value" with the value replaced by "<set>" when the name is a secret one.
[[nodiscard]] inline std::string RedactVariable(std::string_view variable) {
    const size_t equals = variable.find('=');
    if (equals == std::string_view::npos || !IsSecretVariable(variable.substr(0, equals))) {
        return std::string{variable};
    }
    return std::string{variable.substr(0, equals)} + "=<set>";
}

/// Re-reads the secret environment variables whose values every later log line has replaced by
/// "<set>" (also the host part of address values, so a line that prints only the address is
/// masked too). Called once at the first log line and again at each game's boot summary.
void RefreshRedactions();

} // namespace Common::Log
