// MtrRemotePlayer — mtr-asi's parallel class to the engine wilbur entity.
//
// Models the MTA shape:
//
//     MTA            : CClientPed       ─── m_pPlayerPed* ──►  CPlayerPedSA
//     mtr-asi (ours) : MtrRemotePlayer  ─── m_engine_entity* ► engine wilbur
//
// Two classes pointing at each other. The wrapper (this class) holds
// future network / interp / input state. The engine entity (orphan wilbur,
// or — for the local player — the engine-constructed wilbur) holds
// rendering / animation / per-entity registry. Lifetimes are coordinated:
// the wrapper actively drives engine teardown on destruction iff it was
// the one that asked the engine to construct it (`m_owns_engine`).
//
// Reference for the pattern (cloned to reference/mtasa-blue/):
//   Client/mods/deathmatch/logic/CClientPed.{h,cpp}     (the wrapper)
//   Client/game_sa/CPlayerPedSA.{h,cpp}                 (engine side)
//
// Architectural principles applied:
//   #2 engine-extension paradigm  — wrapper owns its own state, talks to
//                                   engine via clean ptr boundary.
//   #3 parallel class hierarchy   — the canonical MTA pattern, ported.
//   #5 minimum viable subset      — holds id / role / engine ptr;
//                                   network / interp / input fields land
//                                   when the corresponding subsystem does.
//   #7 wrapper layer ≠ network    — this header lives under coop/ which
//                                   eventually owns gameplay+network code;
//                                   engine-wrapping primitives stay in
//                                   coop_spawn_probe / coop_registry_mirror.
//
// Design doc:
//   research/findings/coop-engine-notes.md

#pragma once

#include <cstdint>
#include <mutex>

#include "mtr/coop/input/controlmapper_dev.h"
#include "mtr/interp.h"

namespace mtr::coop {

class MtrPlayerManager;  // owner; private ctor/dtor friends with manager.

class MtrRemotePlayer {
    friend class MtrPlayerManager;

public:
    // The wrapper class can wear two hats. MTA's equivalent flag is
    // `CClientPlayer::m_bIsLocalPlayer`. We use an enum because it makes
    // call sites self-documenting.
    enum class Role : uint8_t {
        Local,   // the engine constructed this wilbur (= host's player or
                 // engine-spawned P2 in some future scheme); WE DO NOT
                 // drive engine teardown.
        Remote,  // we asked the engine to construct this (via
                 // entity_factory_construct); WE DO drive engine teardown
                 // on disconnect / unload.
    };

    void*    engine_entity() const noexcept { return m_engine_entity; }
    Role     role()          const noexcept { return m_role; }
    uint8_t  player_id()     const noexcept { return m_player_id; }
    bool     is_local()      const noexcept { return m_role == Role::Local; }
    bool     owns_engine()   const noexcept { return m_owns_engine; }
    bool     is_alive()      const noexcept { return m_engine_entity != nullptr; }
    uint64_t pulse_count()   const noexcept { return m_pulse_count; }

    // Per-sim-tick heartbeat. MTA precedent:
    //   CClientPed::DoPulse  → tasks + anim + position update + voice
    // Bumps m_pulse_count unconditionally so the manager's aggregate log
    // proves the tick reaches each wrapper. When interp is enabled AND
    // role==Remote AND both snapshots are valid, also blends prev→curr
    // and writes the result into the engine entity's pos+rot fields.
    void do_pulse();

    // Interp scaffold. MTA precedent:
    //   CClientPed::m_interp + SetTargetPosition + Interpolate
    //   (Client/mods/deathmatch/logic/CClientPed.{h:751-769,cpp:3401,5370})
    //
    // push_interp_snapshot — caller (eventually network recv, today a test
    // driver) hands us a fresh authoritative pos+rot. Shifts prev←curr,
    // fills curr with the new pose stamped at qpc_now().
    //
    // THREADING CONTRACT: caller MUST hold MtrPlayerManager::m_mu while
    // calling this. Two reasons: (a) the prev/curr shift is non-atomic,
    // so a concurrent do_pulse() reader on another thread could observe a
    // half-shifted state; (b) the manager iterates m_players under m_mu,
    // so caller-holds-lock keeps push and pulse on the same wrapper
    // serialised. The current call sites (coop_spawn_probe wiring after
    // register_remote) satisfy this — see remote_player_manager.cpp's
    // single-lock discipline.
    //
    // alpha for do_pulse is computed Quake-style: snapshot arrived at
    // curr.qpc; we render the world delayed by (curr.qpc - prev.qpc) so
    // alpha grows 0→1 across the post-curr window. Past that window we
    // clamp to 1.0 (= snap to curr) until the next push.
    //
    // Local players ignore interp writes — they own their own pose via
    // the engine's input pipeline. The flag is still tracked so the same
    // wrapper class can wear both hats without behaviour leakage.
    void push_interp_snapshot(const float pos[3], const float rot[9]);

    // Explicit-QPC variant. Used by the network recv
    // path: the recv thread captures qpc_now() BEFORE acquiring the
    // manager m_mu, then hands the captured timestamp here so the
    // snapshot's qpc reflects the receive-side wall clock (not the
    // moment after lock acquisition, which could be milliseconds later
    // under sim-thread contention). Sender's QPC is meaningless across
    // machines and is intentionally not on the wire.
    void push_interp_snapshot_at(const float pos[3], const float rot[9],
                                 uint64_t qpc);

    // Wire-protocol sequence (modular 0..65535). Widened from uint8_t
    // from uint8_t: 8-bit wrap at 4.27s gave a
    // 2.1s stale/fresh ambiguity window; 16-bit pushes that to ~9 min
    // which is past any realistic packet delay. Out-of-order UDP drops
    // happen in MtrPlayerManager::on_remote_packet before pushing the
    // snapshot. Defaults to 0xFFFF so the first received packet (any
    // value 0..32767) always passes via (uint16_t)(v - 0xFFFF) wrap.
    uint16_t last_time_ctx() const noexcept { return m_last_time_ctx; }
    void     update_time_ctx(uint16_t tc) noexcept { m_last_time_ctx = tc; }

    // input replication. MTA precedent:
    //   CClientPlayer keysync buffer → applied once per sim frame in
    //   CClientPad::ApplyPuresyncData. We mirror the deferred-queue
    //   pattern so multiple recvs between sim frames don't corrupt the
    //   engine's prev/curr edge-detect cycle.
    //
    // set_pending_input — called from the recv thread (NetSession's
    //   recv callback). Last-wins: a second snapshot before the sim
    //   thread drains overwrites the first. Bumps m_input_recvs for
    //   diagnostics.
    //
    // drain_pending_input — called from the sim thread inside the
    //   per_entity_tick_hook PRE for the orphan, immediately BEFORE
    //   swap_to_player(idx>=1). On success, writes the state through
    //   controlmapper_dev::write_p2_state and returns true. Returns
    //   false if no pending state is available (orphan ticks with
    //   whatever dev_p2 already holds — either idle state from the
    //   zero-state shim, or the previous frame's state).
    //
    // Threading: m_input_mu protects m_pending_input and m_has_pending.
    // The mutex is local to this wrapper (not the manager mutex), so
    // recv-thread writes don't compete with the manager's m_mu held by
    // the sim thread during do_pulse. The wrapper's lifetime is owned
    // by the manager — unregister destroys the wrapper inside m_mu, so
    // a recv-thread set_pending_input on a torn-down wrapper is not
    // possible (the manager's recv path looks up the wrapper under
    // m_mu and won't find a destroyed one).
    // `time_ctx` is the per-stream sequence counter for input. The
    // wrapper drops a snapshot whose time_ctx is modular-stale relative
    // to the last one it accepted, so a delayed UDP datagram doesn't
    // overwrite a fresher pending state. Returns true if accepted,
    // false if dropped.
    bool set_pending_input(uint16_t time_ctx,
                           const uint8_t buttons[18],
                           const float   analogs[4]);
    bool drain_pending_input();

    uint64_t input_recvs()   const noexcept { return m_input_recvs; }
    uint64_t input_applied() const noexcept { return m_input_applied; }

    // per-peer level-transition ACK state. The host stamps
    // `m_acked_counter` for each remote wrapper from the recv thread
    // when a LevelTransitionAck arrives whose counter matches the
    // currently-pending transition (MTA's `startCounter` invariant from
    // CResource.cpp:367). Used by the host's do_pulse to gate outbound
    // pose/input emission to peers who have not yet caught up to the
    // current level. Init = 0xFFFF ("never ACKed"); on a fresh
    // transition the manager calls reset_acked_counter() to re-arm.
    uint16_t acked_counter() const noexcept { return m_acked_counter; }
    void     set_acked_counter(uint16_t v) noexcept { m_acked_counter = v; }
    void     reset_acked_counter() noexcept { m_acked_counter = 0xFFFF; }

    // clear engine_entity without driving teardown. Called
    // from MtrPlayerManager when a level-change event tells us the
    // engine has destroyed (or is about to destroy) every entity in the
    // current level. Without this, the wrapper's `m_engine_entity`
    // would become a dangling pointer the next time anything called
    // `engine_entity()` and dereffed it. MTA's analogue lives at
    // CClientGame::GameObjectDestructHandler (CClientGame.cpp:4993):
    // when the engine yanks an entity, the wrapper's pool slot is
    // cleared so subsequent lookups return null instead of pointing
    // into freed memory.
    //
    // Sets `m_engine_entity = nullptr` and `m_owns_engine = false`. The
    // owns_engine flip is critical: without it, manager unregister
    // would later call destroy_engine_entity_seh which executes the
    // engine vtable deleter on a null/freed pointer (engine vtable
    // deleter is already gone with the entity).
    //
    // Also clears m_interp_enabled. Without this, the next do_pulse
    // on the (still-alive) wrapper would walk past the m_interp_enabled
    // guard, hit the m_engine_entity-null check, and burn a cycle
    // returning early every tick until rebind.
    void invalidate_engine_entity() noexcept;

    // pair to invalidate_engine_entity. Called by
    // MtrPlayerManager::register_remote when an existing invalidated
    // wrapper (from a prior level's release) is being re-attached to
    // a fresh engine entity that just spawned on the new level. Re-
    // enables interp; does NOT reset acked_counter or any other
    // protocol-level state because those persist across the rebind
    // (the host's ACK rendezvous is the whole point of preserving
    // the wrapper).
    void rebind_engine_entity(void* engine_entity, bool owns_engine) noexcept;

    bool     interp_enabled() const noexcept { return m_interp_enabled; }
    void     set_interp_enabled(bool on) noexcept { m_interp_enabled = on; }
    uint64_t interp_writes()  const noexcept { return m_interp_writes; }
    uint64_t interp_pushes()  const noexcept { return m_interp_pushes; }
    uint64_t interp_faults()  const noexcept { return m_interp_faults; }

    // Public so std::unique_ptr can call it on manager teardown. Direct
    // `delete` from outside the manager is non-idiomatic — use
    // MtrPlayerManager::unregister() instead, which drives engine teardown
    // first (when owns_engine).
    ~MtrRemotePlayer();

private:
    MtrRemotePlayer(uint8_t player_id, Role role, void* engine_entity,
                    bool owns_engine);

    MtrRemotePlayer(const MtrRemotePlayer&)            = delete;
    MtrRemotePlayer& operator=(const MtrRemotePlayer&) = delete;
    MtrRemotePlayer(MtrRemotePlayer&&)                 = delete;
    MtrRemotePlayer& operator=(MtrRemotePlayer&&)      = delete;

    // SEH-wrapped vtable[0](this, 1) — engine's scalar deleting destructor.
    // Called only by MtrPlayerManager::unregister(), and only when
    // `m_owns_engine` is true. Not exercised in tests
    // because the current keep-alive scenarios run to process exit; manager
    // shutdown is intentionally a no-op on engine state (see manager dtor).
    void destroy_engine_entity_seh();

    uint8_t     m_player_id;
    // `m_role` is established at construction and never changes. `const`
    // turns any accidental future mutation into a compile error; without
    // it, the `do_pulse` guard (`m_role != Role::Remote → return`) is the
    // only protection against Local-player interp writes.
    const Role  m_role;
    void*       m_engine_entity;
    bool        m_owns_engine;
    uint64_t    m_pulse_count = 0;

    // Interp scaffold state. Both snapshots default to {valid=false},
    // m_interp_enabled defaults to false → do_pulse is a no-op until an
    // outside caller (test driver, future network recv) flips the flag
    // and pushes at least one snapshot.
    mtr::interp::EntityPose m_prev_snap{};
    mtr::interp::EntityPose m_curr_snap{};
    bool                    m_interp_enabled = false;
    uint64_t                m_interp_writes  = 0;
    uint64_t                m_interp_pushes  = 0;
    // Bumped from inside the SEH `__except` in do_pulse when
    // apply_entity_pose_interp AVs. Lock-order safe: no logging from the
    // handler — the manager's heartbeat surfaces non-zero faults outside
    // its own lock.
    uint64_t                m_interp_faults  = 0;
    // Wire-protocol sequence counter (16-bit per kProtocolVersion=2).
    // Initialised to 0xFFFF so the first received packet (typically
    // value 0) is treated as fresh via the modular comparison in
    // on_remote_packet: (uint16_t)(0 - 0xFFFF) = 1 < 32768 → accepted.
    uint16_t                m_last_time_ctx  = 0xFFFF;

    // pending input snapshot. Recv thread writes (under
    // m_input_mu); sim thread drains exactly once per orphan tick.
    // Last-wins: a second recv overwrites the first if the sim hasn't
    // drained yet. See set_pending_input / drain_pending_input.
    mutable std::mutex                          m_input_mu;
    mtr::coop::controlmapper_dev::P2InputState  m_pending_input{};
    bool                                        m_has_pending    = false;
    uint16_t                                    m_last_input_ctx = 0xFFFF;
    uint64_t                                    m_input_recvs    = 0;
    uint64_t                                    m_input_applied  = 0;

    // last-ACKed level-transition counter for this peer.
    // 0xFFFF = no ACK yet observed. Single writer (manager recv path
    // for the host, OR manager sim-thread reset for both peers when a
    // new transition begins). Read by host's do_pulse outside m_mu —
    // a stale read is harmless because emission is per-pulse anyway.
    // No atomic needed because the only writer outside m_mu is the
    // recv-thread bridge, which acquires m_mu before calling
    // set_acked_counter (same lock-order pattern as set_pending_input).
    uint16_t                                    m_acked_counter  = 0xFFFF;
};

} // namespace mtr::coop
