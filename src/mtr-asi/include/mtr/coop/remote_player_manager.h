// MtrPlayerManager — owner / registry of MtrRemotePlayer instances.
//
// Models MTA's CClientPlayerManager:
//   reference/mtasa-blue/Client/mods/deathmatch/logic/CClientPlayerManager.{h,cpp}
//
// Surface:
//   install()           — idempotent; called once from dllmain after MinHook.
//   register_local()    — wrap the engine-constructed wilbur as player 0.
//                         Lazy: first `local()` call reads the well-known
//                         engine_wilbur VA and registers if non-NULL.
//   register_remote()   — wrap an orphan we asked the engine to build via
//                         coop_spawn_probe. Caller passes the entity ptr
//                         AFTER coop_registry_mirror has cloned the +0xCCC
//                         registry onto it. Owns_engine=true.
//   by_engine_entity()  — sidecar-map lookup. O(N), N<=2 in MVP.
//   by_player_id()      — lookup by 0/1/...
//   local()             — returns the local-player wrapper, registering
//                         lazily on first call.
//   count()             — number of registered players.
//   unregister()        — explicit teardown of one player. Drives engine
//                         teardown iff owns_engine.
//
// What the manager DOES NOT do:
//   - per-tick DoPulse  — no networking yet, nothing to push.
//   - serialise / wire  — networking lands later, will compose on top.
//   - lifecycle events  — no level-transition hook; manager's lifetime is
//                         the process lifetime (singleton storage).
//
// Architectural principle #3 (parallel class hierarchy). #5 (minimum
// viable subset). #7 (wrapper layer ≠ network layer — manager lives in
// coop/ which will eventually contain network code, but the manager
// itself stays neutral: it owns wrappers, not packets).

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace mtr::coop::net {
struct PoseSnapshotBody;
struct InputSnapshotBody;
struct LevelTransitionBody;
struct LevelTransitionAckBody;
}

namespace mtr::coop {

class MtrRemotePlayer;

class MtrPlayerManager {
public:
    static MtrPlayerManager& instance();

    bool install();

    MtrRemotePlayer* register_local(void* engine_wilbur);
    MtrRemotePlayer* register_remote(void* engine_entity);

    MtrRemotePlayer* by_engine_entity(void* engine_entity);
    MtrRemotePlayer* by_player_id(uint8_t id);
    MtrRemotePlayer* local();

    std::size_t count() const;

    // True iff a Remote-player wrapper is currently registered (i.e. the
    // engine has built the P2 orphan AND we've taken ownership of it).
    // Used by the coop-lan-soak test scenario to gate the soak step on
    // remote-orphan presence. Thread-safe (acquires m_mu briefly).
    bool has_remote() const;

    void unregister(MtrRemotePlayer* p);

    // Per-sim-tick heartbeat. Called from the sim_decouple aggregator
    // POST hook (once per real sim step, matches MTA's DoPulse cadence).
    // Iterates registered players, calls each player's `do_pulse()`,
    // bumps the manager's aggregate counter, and periodically emits a
    // diagnostic log line. Safe under SEH — pulse work happens inside
    // each player; manager iteration is plain in-process bookkeeping.
    void do_pulse();

    uint64_t pulse_count() const;

    // Network recv bridge. Called from the NetSession recv
    // thread after parse_pose_snapshot succeeds. Acquires m_mu, applies
    // the out-of-order time_ctx gate, and (on a fresh packet) calls
    // MtrRemotePlayer::push_interp_snapshot_at with the receive-side
    // QPC. The QPC is captured BEFORE lock acquisition to keep alpha-
    // blend timing reflective of wall-clock arrival, not the moment
    // the lock was finally acquired under sim-thread contention.
    //
    // Threading: recv thread is the only caller. Internally serialises
    // against the sim thread's do_pulse via m_mu. Logging happens
    // outside the lock (snapshot-then-log pattern, same as do_pulse).
    void on_remote_packet(const mtr::coop::net::PoseSnapshotBody& body);

    // network recv bridge for input snapshots. Called from the
    // NetSession recv thread after parse_input_snapshot succeeds. Looks
    // up the remote wrapper by wire player_id and hands the body to
    // MtrRemotePlayer::set_pending_input, which parks it in the wrapper's
    // per-instance pending slot for the sim thread to drain.
    //
    // Threading: recv thread is the only caller. Acquires m_mu, holds
    // it through set_pending_input (which acquires m_input_mu internally),
    // then releases both. Lock order: m_mu → m_input_mu (nested). The
    // sim-thread drain path acquires m_input_mu alone (non-nested) AFTER
    // by_engine_entity has released m_mu. Future callers must NOT acquire
    // m_input_mu before m_mu anywhere — that reverse order would deadlock
    // against any concurrent on_remote_input call.
    void on_remote_input(const mtr::coop::net::InputSnapshotBody& body);

    // network recv bridges for level transitions. Called
    // from the NetSession recv thread after parse_level_transition /
    // parse_level_transition_ack succeeds.
    //
    // on_remote_level_transition (client-side primary): host's "we are
    //   entering level X under counter N" broadcast. Records (level,
    //   counter) under m_mu, latches m_pending_remote_apply so the next
    //   sim-thread do_pulse calls level_hook::apply_remote_transition
    //   on the engine's main thread. Sim-thread marshalling is required:
    //   apply_remote_transition reads / writes engine state and must
    //   not run from the transport thread.
    //
    // on_remote_level_transition_ack (host-side primary): client's
    //   response after its on_load_complete fired. Looks up the
    //   MtrRemotePlayer by player_id, validates body.counter ==
    //   m_transition_counter (MTA's startCounter invariant —
    //   CResource.cpp:367 — rejects late ACKs from prior cycles), and
    //   stamps the wrapper's acked_counter. Manager's outbound pose/
    //   input gate then opens for that peer.
    //
    // Lock order: m_mu only (no nested mutexes). Both methods are short
    // critical sections — no blocking work under the lock.
    void on_remote_level_transition(
        const mtr::coop::net::LevelTransitionBody& body);
    void on_remote_level_transition_ack(
        const mtr::coop::net::LevelTransitionAckBody& body);

    // engine load lifecycle callbacks. Registered with
    // mtr::coop::level_hook at install time. Called on the engine's
    // main thread (the sole thread that drives state_machine_set_next_
    // state and level_manager_tick).
    //
    // The "static" variants are the function pointers level_hook
    // accepts; they delegate to the instance() methods below for the
    // real work. The instance() methods are public so the unit/test
    // harness can drive them directly if needed.
    static void on_load_start_static   (const char* level_name);
    static void on_load_complete_static(const char* level_name);
    void        on_load_start   (const char* level_name);
    void        on_load_complete(const char* level_name);

private:
    MtrPlayerManager()  = default;
    ~MtrPlayerManager();

    MtrPlayerManager(const MtrPlayerManager&)            = delete;
    MtrPlayerManager& operator=(const MtrPlayerManager&) = delete;

    // Internal — caller must hold m_mu.
    MtrRemotePlayer* by_engine_entity_locked(void* engine_entity);
    MtrRemotePlayer* by_player_id_locked(uint8_t id);
    bool             has_remote_locked() const;
    // "Live" = role==Remote AND engine_entity != nullptr.
    // The manager keeps Remote
    // wrappers across level changes (only their engine pointers are
    // invalidated). do_pulse's auto-spawn check needs the LIVE form
    // ("any remote that still has an engine entity attached?") rather
    // than the wrapper-existence form, otherwise auto-spawn never
    // re-fires on the new level. MTA precedent: CClientStreamer::
    // SetDimension (CClientStreamer.cpp:196-221) unstreams the engine
    // ped but the CClientPed wrapper persists; the streamer reconsiders
    // re-streaming when the dim changes back.
    bool             has_live_remote_locked() const;
    // Invalidate every Remote wrapper's engine pointer.
    // Used by on_load_start when the engine begins tearing down the
    // current level. The wrapper survives the level change (necessary
    // for the host's ACK rendezvous to work — the host's by_player_id
    // lookup in on_remote_level_transition_ack must find the wrapper
    // by id so it can stamp acked_counter). Engine-side teardown is
    // NOT driven; the engine destroys entities itself level-wide. We
    // just null the engine pointer + clear the sidecar map entry +
    // invalidate interp snapshots. Auto-spawn re-binds the wrapper on
    // the new level via register_remote (which now detects existing
    // invalidated wrappers and rebinds rather than creating new).
    //
    // Returns the count of remotes invalidated, so the caller can log
    // outside the lock (snapshot-then-log discipline).
    std::size_t      invalidate_remotes_for_level_change_locked();

    std::vector<std::unique_ptr<MtrRemotePlayer>> m_players;
    // Sidecar back-pointer map. MTA precedent: `m_pStoredPointer` slot on
    // each CEntitySA (set via SetStoredPointer at CClientPed.cpp:3641).
    // We picked sidecar over modifying engine struct layout (Principle 1).
    // Populated/depopulated by register_*/unregister.
    std::unordered_map<void*, MtrRemotePlayer*>   m_by_engine;
    mutable std::mutex                            m_mu;
    bool                                          m_installed         = false;
    bool                                          m_local_lazy_tried  = false;
    uint8_t                                       m_next_player_id    = 0;
    uint64_t                                      m_pulse_count       = 0;
    // Outbound wire sequence counter (modular 0..65535 per
    // kProtocolVersion=2). Bumped in do_pulse for each pose snapshot
    // we emit. Sim-thread-only; no synchronisation needed.
    uint16_t                                      m_send_time_ctx     = 0;
    // separate sequence counter for input snapshots so the
    // pose / input streams can be detected as out-of-order independently
    // on the receiver. The two streams are sent back-to-back from the
    // same do_pulse but may arrive interleaved with the peer's; sharing
    // a counter would conflate "dropped a pose" with "dropped an input".
    uint16_t                                      m_send_input_time_ctx = 0;
    // First-recv announcement and one-shot unknown-player-id warning,
    // both bumped from on_remote_packet under m_mu (snapshot-then-log
    // pattern: log happens outside the lock). Reset in unregister so a
    // peer reconnect after a disconnect logs again — staying latched
    // for the whole process lifetime would silently swallow legitimate
    // diagnostics on a second session.
    bool                                          m_first_recv_logged   = false;
    bool                                          m_unknown_id_logged   = false;
    // analogous one-shot latches for the input stream.
    bool                                          m_first_input_recv_logged = false;
    bool                                          m_unknown_id_logged_input = false;

    // level-transition state. All accessed under m_mu unless
    // noted.
    //
    // m_transition_counter   : monotonic counter assigned by the host
    //   when it stages a new transition. Bumped (++) inside
    //   on_load_start when net.mode() == Host. Client never bumps;
    //   client mirrors the host's value in m_last_remote_counter on
    //   recv. Wrap is theoretically possible at 65536 transitions but
    //   no realistic gameplay session reaches that count.
    //
    // m_pending_transition   : host-only. True while one or more peers
    //   haven't ACKed the current counter; do_pulse re-emits the
    //   LevelTransition packet each pulse while true. Cleared once
    //   every remote wrapper's acked_counter == m_transition_counter.
    //
    // m_pending_level        : copy of the staged level name (host's
    //   outbound + client's inbound). 32 bytes matches the wire format.
    //
    // m_pending_remote_apply : client-only. Recv thread writes (level
    //   name + flag) under m_mu; sim thread drains in do_pulse before
    //   anything else. Then calls level_hook::apply_remote_transition
    //   (sim-thread-only) which routes through the engine setter.
    //
    // m_last_remote_counter  : client-only. Tracks the most-recently-
    //   accepted host counter. Used for ACK encoding AND dedup on
    //   recv (a re-transmitted LevelTransition with the same counter
    //   triggers a re-ACK only, not a second apply).
    uint16_t                                      m_transition_counter   = 0;
    bool                                          m_pending_transition   = false;
    char                                          m_pending_level[32]    = {};
    // Host-side retransmit budget. K=180 pulses ≈ 3 s at
    // 60 Hz. When this reaches 0 while m_pending_transition is still
    // true (peer hasn't ACKed), the host gives up retransmitting and
    // logs a "client failed to ack transition" warning. Caps liveness
    // bug where a disconnected peer would otherwise spin the host's
    // emit forever. MTA precedent (CResource.cpp:367-415) lets a new
    // resource-start cycle invalidate the prior; we cap by pulses
    // instead because a level transition is a one-shot, not a long-
    // running resource.
    uint16_t                                      m_pending_retransmit_remaining = 0;
    bool                                          m_pending_remote_apply = false;
    char                                          m_pending_remote_apply_level[32] = {};
    // Captured counter for the pending remote-apply slot.
    // Recv thread writes (level, counter) atomically under m_mu. Sim
    // thread drain snapshots both. Critical: on_load_complete's ACK
    // must use THIS counter (the one whose engine setter just ran),
    // NOT m_last_remote_counter (which the recv thread can update
    // between apply start and on_load_complete fire).
    uint16_t                                      m_pending_remote_apply_counter = 0;
    // Sim-thread-only "we're currently inside an apply_remote_transition
    // → setter trampoline → on_load_complete chain" marker, with the
    // counter for the in-flight apply. Set just before calling apply_
    // remote_transition (in do_pulse drain); cleared just after.
    // on_load_complete reads it under m_mu so the ACK counter is
    // pinned to the apply's input, not the recv-thread's latest write.
    bool                                          m_apply_in_flight       = false;
    uint16_t                                      m_apply_in_flight_counter = 0;
    uint16_t                                      m_last_remote_counter  = 0;
    // Explicit "have we ever applied a remote transition"
    // flag. A 0xFFFF sentinel on m_last_remote_counter would not do:
    // it has a one-value hole — a host that ever emitted counter ==
    // 0xFFFF would not dedup on the second retransmit, double-applying
    // the transition.
    bool                                          m_last_remote_counter_valid = false;
    // One-shot log latches for the level-transition stream. Reset in
    // unregister so a peer reconnect re-logs cleanly (same pattern as
    // m_first_recv_logged).
    bool                                          m_first_level_recv_logged = false;
    bool                                          m_first_level_ack_logged  = false;
    // auto-orphan-spawn signal. Set true (latched) by
    // on_remote_packet on the recv thread the first time a packet
    // arrives for an unknown wire id. Read by do_pulse on the sim
    // thread; when set AND no Remote wrapper exists yet AND the engine
    // is in gameplay, do_pulse triggers coop_spawn_probe::try_spawn_p2
    // to materialise the orphan. Recv thread does NOT call try_spawn_p2
    // itself — that would violate Principle 7 by touching engine state
    // from the transport thread. The flag is a one-way latch that maps
    // "peer is talking to us" into "spawn an orphan when next safe to
    // do so", and clears on unregister so a reconnect re-arms it.
    //
    // MTA precedent: CPacketHandler::Packet_PlayerList creates the
    // CClientPlayer wrapper synchronously on the game thread, gated on
    // STATUS_JOINED (the equivalent of our is_in_gameplay() check).
    // reference/mtasa-blue/Client/mods/deathmatch/logic/CPacketHandler.cpp:929
    std::atomic<bool>                             m_peer_seen{false};
};

} // namespace mtr::coop
