// SPDX-License-Identifier: GPL-3.0-or-later
// Party panel show / hide rule (PARTY_LOBBIES_PLAN; TEMPORARY / NOT RETAIL). No Qt, so it can be tested alone
// (src/lichii/render/dusk_party_panel_rule_test.cpp). Owner 2026-11-27: the panel disappears when the console enters
// a match (the chat roster has All / Team open) and comes back in the hub; in a match `/party` shows it for that
// match only; a young note (answer to the player's own command) always shows.
#pragma once

namespace DuskPartyPanelRule {

inline bool Want(bool anchor_visible, bool in_party, bool shown_hub, bool in_match, bool match_override,
                 bool note_young) {
    return anchor_visible && ((in_party && (in_match ? match_override : shown_hub)) || note_young);
}

// In a match (All = bit 2, Team = bit 1 of the chat roster's open channels).
inline bool InMatch(unsigned open_channels) { return (open_channels & ((1u << 1) | (1u << 2))) != 0; }

} // namespace DuskPartyPanelRule
