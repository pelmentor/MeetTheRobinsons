// Engine-wrapper for level transitions. Hooks the engine's
// universal level-change setter (state_machine_set_next_state, 0x524380)
// and the level-manager tick (level_manager_tick, 0x415600) to expose
// two callbacks:
//
//   on_load_start    — fires on the sim thread the instant the engine's
//                      state-machine setter is called with a string that
//                      matches `mtr::level_select::is_level_name`. The
//                      callback name argument is the requested level
//                      name (NOT yet loaded; just queued). For host this
//                      is the broadcast trigger; for client this is
//                      where the orphan-engine-entity invalidation
//                      happens.
//
//   on_load_complete — fires on the sim thread the first time
//                      *(LevelManager + 3348) becomes non-zero after a
//                      load was started. The callback name is the
//                      previously-staged level name from on_load_start.
//                      For both peers this is where m_peer_seen is
//                      reset and where the client emits
//                      its LevelTransitionAck.
//
// The hook also enforces host-authoritative transitions: on the client,
// any setter call that targets a level name AND was not initiated via
// `apply_remote_transition` is suppressed (the trampoline is not
// invoked; the function returns 0). This prevents a client portal /
// hub button press from advancing the local state machine ahead of
// the host. Reference: MTA's
// `CStaticFunctionDefinitions::SetElementDimension`
// (`Server/CStaticFunctionDefinitions.cpp:1589`) — only the server
// mutates and broadcasts; the client cannot self-initiate. Our setter
// hook is the analogue intercept site.
//
// Threading: every hook fires on the engine's main thread (the same
// thread that runs sim_decouple's aggregator). All state in this
// module is read/written from that one thread. The `from_net` guard
// is `thread_local` so the recv thread's call into
// `apply_remote_transition` (after it marshals to the sim thread via
// MtrPlayerManager) sets the guard only for that thread's call frame.
//
// This is the wrapper layer.
// It knows about engine VAs and MinHook. It does NOT know about UDP
// packets, MtrRemotePlayer, or wire format. The gameplay/network
// layer (MtrPlayerManager) registers callbacks here and translates
// the events into LevelTransition / LevelTransitionAck wire traffic.

#pragma once

namespace mtr::coop::level_hook {

// Idempotent. Safe to call multiple times; returns true if hooks were
// placed (or were already in place). MinHook must be initialised before
// this is called.
bool install();

// Callback signature for both load-start and load-complete events.
// The level_name pointer is owned by the level_hook module's internal
// buffer; the callback MUST copy it before returning if it intends to
// outlive the callback frame (which it does, in practice — the manager
// snprintf's it into its own buffer immediately).
using LoadCallback = void (*)(const char* level_name);

void set_load_start_callback   (LoadCallback cb);
void set_load_complete_callback(LoadCallback cb);

// Sim-thread only. Sets the per-thread `from_net` guard, calls the
// engine's state-machine setter (the same path level_select::queue_state
// uses), then clears the guard. The setter PRE-hook recognises the
// guard and does NOT suppress, so this works on the client too. Returns
// true if the setter was invoked (state machine pointer is non-null).
bool apply_remote_transition(const char* level_name);

// Last fully-completed level name (empty until first on_load_complete
// fires). Useful for diagnostics; the manager keeps its own copy via
// the callback so this is mostly for `/loglevel` style queries.
const char* current_level();

// Diagnostic stats counter — number of times the setter PRE-hook fired
// for a level-name argument (host) and number of times it suppressed
// the call (client). Useful for the check "if host
// pulse_count > 0 AND no level-name set call observed, the hook missed".
struct Stats {
    unsigned long long set_calls_total       = 0;
    unsigned long long set_calls_level_name  = 0;
    unsigned long long set_calls_suppressed  = 0;
    unsigned long long load_starts           = 0;
    unsigned long long load_completes        = 0;
};
Stats stats();

} // namespace mtr::coop::level_hook
