// Level hook implementation. See header for full design.
//
// ONE MinHook install:
//
//   sub_524380 (state_machine_set_next_state) — universal level-change
//   setter. PRE-hook recognises level-name arguments (vs screen names),
//   suppresses calls on client when not initiated via apply_remote_
//   transition, and fires on_load_start callback for valid level-name
//   calls. on_load_complete is fired synchronously right after the
//   setter trampoline returns (in the SAME hook call frame) — see the
//   detailed rationale on the call site in hook_set_next_state.
//
// Why NOT a second hook on level_manager_tick?
//   (a) The function has zero static xrefs (vtable-dispatched via a
//       SecuROM-shaped chain) and a detour there never fires
//       even though its prologue is patched.
//   (b) An edge-detect on *(LevelManager + 3348) would be wrong. The
//       IDA decompile of level_manager_tick shows that branch
//       calls sub_40CA20 — the level TEARDOWN function, not the
//       post-load completion path. Firing on_load_complete from that
//       edge would fire AT level UNLOAD, not at load completion.
//
// MTA's analogue says "no mid-session pause; gameplay events flow per-
// event-gated, not via global rendezvous" — so a delayed
// on_load_complete vs an immediate one doesn't actually matter for
// protocol correctness. The client ACKs the host's transition the
// instant it has applied the engine setter; the host stops
// retransmitting on first matching ACK. Both engines independently
// finish loading; pose/input resumes on each side without a hand-shake.
//
// The callback fires on the engine's main thread (the sole thread that
// drives state_machine_set_next_state). Callbacks run synchronously in
// the same context that builds wire packets — no cross-thread
// marshalling needed inside this module.

#include "mtr/coop/level/level_hook.h"
#include "mtr/coop/net/net_session.h"

#include <windows.h>
#include <MinHook.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace mtr::log { void info(const char* fmt, ...); }
namespace mtr::level_select {
    bool queue_state(const char* name);
    bool is_level_name(const char* name);
}

namespace mtr::coop::level_hook {

namespace {

// === Engine VAs (RE'd from existing research) =====================
//
// state_machine_set_next_state @ 0x524380. Decompile:
// `int __thiscall state_machine_set_next_state(_DWORD* this, int a2) {
//      *(this+2) = a2; dword_741868[263] = a2; return a2; }`.
// Raw int setter — the engine's downstream consumers interpret a2 as
// either a state code (small int) or a name string pointer (large
// pointer). Our PRE-hook treats it as a non-string by default and only
// dereferences it if it passes a pointer-shaped probe.
constexpr uintptr_t kSetNextStateVA = 0x00524380;

// === Trampolines =============================================================
//
// __fastcall(void*, void*, const char*) matches __thiscall(this, name) with
// the EDX scratch argument that MSVC's __thiscall ABI leaves unused. The
// trampoline preserves the engine's return value (int per disasm of
// sub_524380's RET site).
using PFN_SetNextState = int (__fastcall*)(void* this_, void* edx_dummy,
                                            const char* name);
PFN_SetNextState g_orig_set_next_state = nullptr;

// === State ===================================================================
//
// All state below is read/written exclusively from the engine's main thread
// (the sole thread that calls into the hooks), so plain non-atomic types
// suffice. `s_tls_from_net` is thread_local for safety — even though only
// the sim thread should invoke apply_remote_transition, the guard works
// correctly if a future caller does it from elsewhere.

bool          s_installed       = false;
LoadCallback  s_load_start_cb   = nullptr;
LoadCallback  s_load_complete_cb = nullptr;

// Set to the level name when the setter PRE-hook accepts a level-name
// argument (host path, or client-from-net path). Both load_start and
// the (synchronous) load_complete callback receive this buffer as
// their `level_name` argument. 64 bytes is 2x the wire-format width
// to absorb any future widening without changing this constant.
char          s_pending_level[64]  = {};
// Mirrors s_pending_level after on_load_complete fires (i.e. always,
// in the single-hook design). Exposed via current_level().
char          s_current_level[64]  = {};

// Per-thread guard set by apply_remote_transition for the duration of
// its single queue_state call. The setter PRE-hook reads this BEFORE
// applying client-side suppression so the recv-applied call passes
// through cleanly.
thread_local bool s_tls_from_net  = false;

// Diagnostic counters. Plain (non-atomic) — single-threaded access.
unsigned long long s_set_calls_total      = 0;
unsigned long long s_set_calls_level_name = 0;
unsigned long long s_set_calls_suppressed = 0;
unsigned long long s_load_starts          = 0;
unsigned long long s_load_completes       = 0;

// One-shot log latches so a recurring suppress / unknown-arg event
// doesn't spam the log. Reset on uninstall (not currently exposed).
bool s_logged_first_suppress = false;

// === Type-safe level-name test against the raw-int setter API ================
//
// sub_524380 is a raw integer setter: `*(this+2) = a2; dword_741868[263] = a2`
//. It does NOT type-check whether
// `a2` is a pointer-to-string or a small state-code int — the engine's
// downstream reader interprets the value based on magnitude (small ints
// are state codes; large values are pointers to name strings). Our hook
// must therefore filter at the boundary: small-int args are not strings,
// don't dereference them, treat as "not a level transition".
//
// Reject candidates that are obviously not pointers (anything below MTR's
// load base on x86). For pointer-shaped candidates, do the entire
// is_level_name pass inside a single SEH scope: probing only the first
// byte does not protect strcmp from a partially-
// mapped region whose first byte is valid but whose tail crosses an
// unmapped page boundary. The wider scope is one __try around the whole
// strcmp loop.
//
// The minimum valid pointer threshold (0x00400000) is MTR's image load
// base, well above any plausible state-code value (state codes observed
// empirically <= 0x200). A threshold this high (rather than 0x10000) cuts the
// SEH-probe overhead for state-code-shaped values that happen to fall
// in the 0x10000..0x00400000 range — those bad probes
// generate kernel VEH-chain walks (60 Hz × bad-probe-count) and slow
// the setter hot path.
bool is_pointer_shaped(const char* name) {
    if (name == nullptr) return false;
    return reinterpret_cast<uintptr_t>(name) >= 0x00400000;
}

bool seh_is_level_name(const char* name) {
    __try {
        return mtr::level_select::is_level_name(name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// === Hooks ===================================================================

int __fastcall hook_set_next_state(void* this_, void* edx_dummy,
                                    const char* name) {
    ++s_set_calls_total;

    // Lift the level-name vs screen-name decision out of the
    // session-active check so SP / non-coop paths get the same
    // observability counters (useful for diagnosing whether the
    // hook itself is firing during a stuck-load investigation).
    //
    // CRITICAL: sub_524380 is a raw-int setter
    // confirms `*(this+2) = a2; dword_741868[263] = a2`). The argument
    // is NOT statically typed as a string — small ints (state codes,
    // ~0x1D-range values) flow through the same slot. Filter via
    // pointer-shape + SEH-wrapped strcmp before any deref. Without
    // these guards, is_level_name AVs on a small-int arg (an AV reading
    // 0x1D inside is_level_name+0xC at the first boot frame). The SEH wrapping (rather
    // than just a 1-byte probe) covers the rare case of a pointer-
    // shaped value pointing at a partially-mapped region whose first
    // byte is valid but whose tail crosses an unmapped page.
    const bool is_level = is_pointer_shaped(name)
                       && seh_is_level_name(name);
    if (is_level) ++s_set_calls_level_name;

    auto& net = mtr::coop::net::NetSession::instance();
    const bool coop_active = net.active();
    const bool is_client   = (net.mode()
                              == mtr::coop::net::SessionMode::Client);
    const bool from_net    = s_tls_from_net;

    // ---- Client-side suppression -------------------------------------------
    //
    // On a coop client, a level-name setter call that did NOT come from
    // apply_remote_transition is a UNILATERAL transition attempt — the
    // client trying to advance the engine state without the host's
    // permission. MTA's analogue (SetElementDimension at
    // CStaticFunctionDefinitions.cpp:1589) lives only server-side; the
    // client cannot mutate dim state locally. We mirror that by
    // returning 0 without invoking the trampoline. The engine's caller
    // (menu code, .sx VM, portal entity) sees a "successful" no-op and
    // continues. The host's eventual LevelTransition broadcast will
    // trigger the real transition via apply_remote_transition (which
    // sets the guard and bypasses this branch).
    if (is_level && coop_active && is_client && !from_net) {
        ++s_set_calls_suppressed;
        if (!s_logged_first_suppress) {
            s_logged_first_suppress = true;
            mtr::log::info("[level_hook] client-side transition request to "
                           "\"%s\" suppressed (host-authoritative; "
                           "subsequent occurrences silent)", name);
        }
        return 0;
    }

    // ---- on_load_start --------------------------------------------------
    //
    // Fires for level-name setter calls regardless of session role: on
    // host this is the broadcast trigger; on client (from-net path) this
    // is where the engine-entity invalidation must run before the
    // teardown begins. SP path also fires — manager short-circuits on
    // inactive session, so SP cost is just one branch.
    if (is_level) {
        std::strncpy(s_pending_level, name, sizeof(s_pending_level) - 1);
        s_pending_level[sizeof(s_pending_level) - 1] = '\0';
        ++s_load_starts;
        mtr::log::info("[level_hook] on_load_start: name=\"%s\" "
                       "(starts=%llu)", s_pending_level, s_load_starts);
        if (s_load_start_cb) s_load_start_cb(s_pending_level);
    }

    // Forward to trampoline. Return value preserved through to the
    // engine's caller.
    const int rv = g_orig_set_next_state(this_, edx_dummy, name);

    // ---- on_load_complete (synchronous proxy) --------------------------
    //
    // Fires immediately after the engine setter returns successfully.
    // Per the file header rationale: we don't have a reliable "engine
    // finished loading" signal (level_manager_tick is vtable-bypassed,
    // and the +3348 flag is a teardown
    // trigger, not a load-complete indicator). Per MTA's pattern
    // ("no mid-session pause; gameplay events flow per-event-gated,
    // not via global rendezvous"), the protocol doesn't actually need
    // engine-load-complete — it needs "transition request acknowledged".
    //
    // The synchronous fire means the client's ACK + peer_seen reset +
    // engine-entity invalidation all happen in the SAME call frame the
    // engine triggers the transition. From the network's perspective:
    //   - Host's local trigger → on_load_start (broadcast queued) →
    //     setter trampoline (engine load begins) → on_load_complete
    //     (peer_seen reset, gate cleared).
    //   - Client's recv-applied trigger → apply_remote_transition →
    //     setter PRE-hook fires (from-net guard set) → on_load_start
    //     (invalidate engine entities) → setter trampoline (engine load
    //     begins) → on_load_complete (ACK sent, peer_seen reset).
    //
    // Both engines load independently in the background. The first
    // pose/input packet on the new level re-arms auto-spawn on each
    // side, and the orphan re-materialises through the existing path.
    if (is_level) {
        std::strncpy(s_current_level, s_pending_level,
                     sizeof(s_current_level) - 1);
        s_current_level[sizeof(s_current_level) - 1] = '\0';
        ++s_load_completes;
        mtr::log::info("[level_hook] on_load_complete: name=\"%s\" "
                       "(loads=%llu, synchronous proxy)",
                       s_current_level, s_load_completes);
        if (s_load_complete_cb) s_load_complete_cb(s_current_level);
    }

    return rv;
}

} // namespace

// === Public surface ==========================================================

bool install() {
    if (s_installed) return true;

    void* target = reinterpret_cast<void*>(kSetNextStateVA);
    void* tramp  = nullptr;
    if (MH_CreateHook(target,
                      reinterpret_cast<void*>(&hook_set_next_state),
                      &tramp) != MH_OK) {
        mtr::log::info("[level_hook] install FAILED: MH_CreateHook on "
                       "state_machine_set_next_state @ 0x%08X",
                       static_cast<unsigned>(kSetNextStateVA));
        return false;
    }
    g_orig_set_next_state = reinterpret_cast<PFN_SetNextState>(tramp);
    if (MH_EnableHook(target) != MH_OK) {
        mtr::log::info("[level_hook] install FAILED: MH_EnableHook on "
                       "state_machine_set_next_state @ 0x%08X",
                       static_cast<unsigned>(kSetNextStateVA));
        return false;
    }

    s_installed = true;
    mtr::log::info("[level_hook] installed: setter PRE-hook @ 0x%08X "
                   "(load_complete fires synchronously after trampoline)",
                   static_cast<unsigned>(kSetNextStateVA));
    return true;
}

void set_load_start_callback(LoadCallback cb)    { s_load_start_cb    = cb; }
void set_load_complete_callback(LoadCallback cb) { s_load_complete_cb = cb; }

bool apply_remote_transition(const char* level_name) {
    if (!level_name || !*level_name) return false;
    // RAII-style guard: even if queue_state throws (it doesn't today,
    // but defensive), the bool is reset on scope exit. The guard is
    // thread_local so concurrent calls on different threads don't
    // collide; on the sim thread (the only caller), the value
    // is restored to false at the end of the call frame.
    struct Scope {
        bool prev;
        Scope() : prev(s_tls_from_net) { s_tls_from_net = true; }
        ~Scope() { s_tls_from_net = prev; }
    } scope;
    return mtr::level_select::queue_state(level_name);
}

const char* current_level() { return s_current_level; }

Stats stats() {
    Stats s{};
    s.set_calls_total      = s_set_calls_total;
    s.set_calls_level_name = s_set_calls_level_name;
    s.set_calls_suppressed = s_set_calls_suppressed;
    s.load_starts          = s_load_starts;
    s.load_completes       = s_load_completes;
    return s;
}

} // namespace mtr::coop::level_hook
