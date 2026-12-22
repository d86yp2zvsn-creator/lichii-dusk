// SPDX-License-Identifier: GPL-3.0-or-later
// The Duskbloods Network Test: hooks of the thin client (dusk_client.cpp). The game's session
// send / receive functions are hooked (BRK only in the code the JIT fetches; guest memory is left
// as it is) and their Host traffic is forwarded to the match server over NetShare. This tree holds
// no Host rules, tables or feature logic; the build needs -DDUSK_THIN_CLIENT=ON.

#pragma once

#include <memory>
#include <string_view>

#include "common/common_types.h"

namespace Kernel {
class KProcess;
}
namespace Core::Memory {
class Memory;
}
namespace Dynarmic::A64 {
class Jit;
}

namespace Core::DuskHost {

inline constexpr u64 ProgramId = 0x0400D1D02399A000ULL;
inline constexpr const char* MainBuildId = "14925E87E1ACD4D5E9D071AFEED230A1D4569F98";

// DUSK_THIN_CLIENT builds (SERVER_SPLIT_DESIGN.md 2.1): the hooks are the thin client's
// (dusk_client.cpp); no rules, tables or feature logic are in this build. On when
// EDEN_NX2_DUSK_SHARE names a dusk-relay (net://...).
bool Enabled();

class ThinSession;
using Session = ThinSession;

/// Called when a module is loaded: remembers main's base for this process when it is the
/// Duskbloods main this module was written for.
void OnModuleLoaded(const Kernel::KProcess* process, u64 program_id, std::string_view name,
                    std::string_view build_id_hex, u64 base);

/// The session for this process, or nullptr.
std::shared_ptr<Session> Find(const Kernel::KProcess* process);

/// The instruction the JIT should see at vaddr (BRK at a hook, else the original).
u32 InstructionFor(const Session& session, u64 vaddr, u32 instruction);

/// Handles a BRK at pc (pc as reported by ExceptionRaised). Returns false when pc is not a hook.
bool Handle(Session& session, u64 pc, Dynarmic::A64::Jit& jit, Core::Memory::Memory& memory);

/// The guest's tick counter now (CNTPCT), given by the CPU callbacks right before Handle (thin client:
/// the 0x39 server clock correction). 0 = not known.
void NoteGuestTicks(u64 ticks);

/// Stops background workers (LoadWatchThread, voice engine) and releases active sessions cleanly.
void Shutdown();

} // namespace Core::DuskHost
