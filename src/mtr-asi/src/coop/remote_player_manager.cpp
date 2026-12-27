// MtrPlayerManager implementation.
// See mtr/coop/remote_player_manager.h for design.

#include "mtr/coop/remote_player_manager.h"
#include "mtr/coop/remote_player.h"
#include "mtr/coop/engine_player.h"
#include "mtr/coop/input/controlmapper_dev.h"
#include "mtr/coop/level/level_hook.h"
#include "mtr/coop/net/net_session.h"
#include "mtr/coop/net/remote_pose_packet.h"
#include "mtr/coop_spawn_probe.h"
#include "mtr/interp.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace mtr::log { void info(const char* fmt, ...); }

namespace mtr::coop {

MtrPlayerManager& MtrPlayerManager::instance() {
    static MtrPlayerManager s;
    return s;
}

MtrPlayerManager::~MtrPlayerManager() {
    // Singleton dtor runs at process exit (DLL detach). Engine may already
    // be down. Drop wrappers WITHOUT driving engine teardown. See
    // remote_player.h `destroy_engine_entity_seh` contract.
    //
    // No log emitted here — at DLL detach the log subsystem may itself
    // already be torn down, and we don't want to acquire any lock during
    // shutdown that could collide with whatever the host is doing.
    std::scoped_lock lk(m_mu);
    m_by_engine.clear();
    m_players.clear();
}

bool MtrPlayerManager::install() {
    bool first_time = false;
    {
        std::scoped_lock lk(m_mu);
        if (!m_installed) {
            m_installed = true;
            first_time = true;
        }
    }
    if (first_time) {
        // wire engine load lifecycle callbacks. The hooks
        // themselves were installed earlier in dllmain (level_hook::
        // install). The callbacks are static delegates so the function-
        // pointer surface in level_hook stays free of class types.
        // Idempotent: calling set_*_callback a second time just replaces
        // the existing pointer.
        mtr::coop::level_hook::set_load_start_callback(
            &MtrPlayerManager::on_load_start_static);
        mtr::coop::level_hook::set_load_complete_callback(
            &MtrPlayerManager::on_load_complete_static);
        mtr::log::info("[mtr_player_manager] install: ready; level_hook "
                       "callbacks wired (Phase 2.1)");
    }
    return true;
}

MtrRemotePlayer* MtrPlayerManager::by_engine_entity_locked(void* engine_entity) {
    if (!engine_entity) return nullptr;
    auto it = m_by_engine.find(engine_entity);
    return (it == m_by_engine.end()) ? nullptr : it->second;
}

MtrRemotePlayer* MtrPlayerManager::register_local(void* engine_wilbur) {
    if (!engine_wilbur) {
        mtr::log::info("[mtr_player_manager] register_local: refused"
                       " (engine_wilbur=NULL)");
        return nullptr;
    }

    MtrRemotePlayer* raw = nullptr;
    uint8_t id = 0;
    std::size_t count_snap = 0, map_snap = 0;
    bool created = false;

    {
        std::scoped_lock lk(m_mu);
        if (auto* existing = by_engine_entity_locked(engine_wilbur)) {
            return existing;
        }
        // Wire-id alignment: when a network session is active
        // the local player's wire id is determined by session role (host=0,
        // client=1), NOT by registration order. Both endpoints must agree
        // on which packet.player_id belongs to whom; sequence-counter
        // assignment would put client's local at id=0, but client's
        // *remote* (the host's pose) belongs at id=0. Override to keep
        // the wire id matching the session role.
        if (mtr::coop::net::NetSession::instance().active()) {
            id = mtr::coop::net::NetSession::instance().local_wire_id();
        } else {
            id = m_next_player_id++;
        }
        auto up = std::unique_ptr<MtrRemotePlayer>(
            new MtrRemotePlayer(id, MtrRemotePlayer::Role::Local,
                                engine_wilbur, /*owns_engine=*/false));
        raw = up.get();
        // Order matters for strong-exception-guarantee: push into the
        // vector FIRST. If push_back throws (e.g. bad_alloc), `up` still
        // owns the wrapper and destructs cleanly on unwind. Then insert
        // into the sidecar map — if THAT throws, we have an inconsistent
        // map vs vector but no dangling raw pointer in the map (which
        // would be a use-after-free). Vector-first inversion of the
        // original order.
        m_players.push_back(std::move(up));
        m_by_engine[engine_wilbur] = raw;
        count_snap = m_players.size();
        map_snap = m_by_engine.size();
        created = true;
    }

    if (created) {
        mtr::log::info("[mtr_player_manager] register_local: id=%u entity=%p"
                       " (count=%zu, map=%zu)",
                       static_cast<unsigned>(id), engine_wilbur, count_snap,
                       map_snap);
    }
    return raw;
}

MtrRemotePlayer* MtrPlayerManager::register_remote(void* engine_entity) {
    if (!engine_entity) {
        mtr::log::info("[mtr_player_manager] register_remote: refused"
                       " (engine_entity=NULL)");
        return nullptr;
    }

    MtrRemotePlayer* raw = nullptr;
    uint8_t id = 0;
    std::size_t count_snap = 0, map_snap = 0;
    bool created = false;

    bool rebound = false;
    {
        std::scoped_lock lk(m_mu);
        if (auto* existing = by_engine_entity_locked(engine_entity)) {
            return existing;
        }
        // Wire-id alignment (see register_local). When the
        // session is active, the remote wrapper takes the peer's wire
        // id (host=1, client=0) so on_remote_packet's by_player_id
        // lookup matches the incoming body.player_id.
        if (mtr::coop::net::NetSession::instance().active()) {
            id = mtr::coop::net::NetSession::instance().remote_wire_id();
        } else {
            id = m_next_player_id++;
        }

        // wrapper-survives-level-change pattern. If we
        // already have a Remote wrapper for this id but its engine
        // pointer was invalidated by the prior on_load_start (engine
        // tore the level down), REBIND it instead of creating a new
        // wrapper. The MTA analogue is the streamer re-creating the
        // engine ped under the existing CClientPed wrapper on dim-
        // return (CClientStreamer.cpp:196-221). Without this, the old
        // wrapper would stay zombie-orphaned in m_players and the new
        // wrapper would shadow it under the same player_id — only the
        // first-pushed would be reached by by_player_id_locked, which
        // is the wrong one (acked_counter state lives on the old).
        if (auto* invalidated = by_player_id_locked(id)) {
            if (invalidated->role() == MtrRemotePlayer::Role::Remote
                && invalidated->engine_entity() == nullptr) {
                invalidated->rebind_engine_entity(engine_entity,
                                                   /*owns_engine=*/true);
                m_by_engine[engine_entity] = invalidated;
                raw = invalidated;
                rebound = true;
                count_snap = m_players.size();
                map_snap   = m_by_engine.size();
            }
        }

        if (!rebound) {
            auto up = std::unique_ptr<MtrRemotePlayer>(
                new MtrRemotePlayer(id, MtrRemotePlayer::Role::Remote,
                                    engine_entity, /*owns_engine=*/true));
            raw = up.get();
            // Vector-first insertion order.
            m_players.push_back(std::move(up));
            m_by_engine[engine_entity] = raw;
            count_snap = m_players.size();
            map_snap = m_by_engine.size();
            created = true;
        }
    }

    if (rebound) {
        mtr::log::info("[mtr_player_manager] register_remote: REBIND id=%u "
                       "entity=%p (existing wrapper preserved across level "
                       "change; count=%zu, map=%zu)",
                       static_cast<unsigned>(id), engine_entity,
                       count_snap, map_snap);
        return raw;
    }

    if (created) {
        mtr::log::info("[mtr_player_manager] register_remote: id=%u entity=%p"
                       " (count=%zu, map=%zu)",
                       static_cast<unsigned>(id), engine_entity, count_snap,
                       map_snap);
    }
    return raw;
}

MtrRemotePlayer* MtrPlayerManager::by_engine_entity(void* engine_entity) {
    std::scoped_lock lk(m_mu);
    return by_engine_entity_locked(engine_entity);
}

MtrRemotePlayer* MtrPlayerManager::by_player_id(uint8_t id) {
    std::scoped_lock lk(m_mu);
    return by_player_id_locked(id);
}

MtrRemotePlayer* MtrPlayerManager::by_player_id_locked(uint8_t id) {
    for (auto& up : m_players) {
        if (up && up->player_id() == id) return up.get();
    }
    return nullptr;
}

bool MtrPlayerManager::has_remote_locked() const {
    for (const auto& up : m_players) {
        if (up && up->role() == MtrRemotePlayer::Role::Remote) return true;
    }
    return false;
}

bool MtrPlayerManager::has_live_remote_locked() const {
    for (const auto& up : m_players) {
        if (up
            && up->role() == MtrRemotePlayer::Role::Remote
            && up->engine_entity() != nullptr) {
            return true;
        }
    }
    return false;
}

MtrRemotePlayer* MtrPlayerManager::local() {
    {
        std::scoped_lock lk(m_mu);
        for (auto& up : m_players) {
            if (up && up->is_local()) return up.get();
        }
    }
    // Lazy register on first call: read engine_wilbur from the well-known
    // VA. If it's still NULL (engine hasn't booted player yet), give up
    // for this call — caller can retry later.
    void* engine_wilbur = engine_player::engine_wilbur_ptr();
    if (!engine_wilbur) {
        // Avoid spamming the log on repeated misses.
        bool first_miss = false;
        {
            std::scoped_lock lk(m_mu);
            first_miss = !m_local_lazy_tried;
            m_local_lazy_tried = true;
        }
        if (first_miss) {
            mtr::log::info("[mtr_player_manager] local: engine_wilbur not yet"
                           " populated; will retry on next call");
        }
        return nullptr;
    }
    return register_local(engine_wilbur);
}

std::size_t MtrPlayerManager::count() const {
    std::scoped_lock lk(m_mu);
    return m_players.size();
}

bool MtrPlayerManager::has_remote() const {
    std::scoped_lock lk(m_mu);
    return has_remote_locked();
}

uint64_t MtrPlayerManager::pulse_count() const {
    std::scoped_lock lk(m_mu);
    return m_pulse_count;
}

void MtrPlayerManager::do_pulse() {
    // drain any client-side pending remote apply FIRST,
    // before anything else this tick. The recv thread parked
    // (level_name, counter) under m_mu; we snapshot under the lock and
    // call level_hook::apply_remote_transition outside the lock so the
    // engine setter trampoline (which runs callbacks synchronously
    // back into THIS manager via on_load_start_static) doesn't
    // re-enter m_mu under itself.
    //
    // No outbound gate: pose+input continue to flow during the apply
    // tick. Per MTA precedent (no mid-session pause; gameplay packets
    // flow continuously, rendezvous is per-event ACK matching), a one-
    // pulse pose/input emission for a wilbur whose engine entity is
    // about to be torn down is harmless — the receiver's interp buffer
    // absorbs it, and the next pulse's emission reflects the post-
    // teardown state cleanly.
    {
        bool     need_apply    = false;
        char     apply_name[32]{};
        uint16_t apply_counter = 0;
        {
            std::scoped_lock lk(m_mu);
            if (m_pending_remote_apply) {
                m_pending_remote_apply = false;
                std::strncpy(apply_name, m_pending_remote_apply_level,
                             sizeof(apply_name) - 1);
                apply_name[sizeof(apply_name) - 1] = '\0';
                apply_counter = m_pending_remote_apply_counter;
                need_apply    = true;
                // Pin the counter for on_load_complete's ACK. The recv
                // thread can update m_last_remote_counter at any moment;
                // on_load_complete must NOT use that — it would race
                // against a fresh transition arriving mid-apply (the
                // ACK would refer to the counter that never had its
                // engine setter run on this client).
                m_apply_in_flight         = true;
                m_apply_in_flight_counter = apply_counter;
            }
        }
        if (need_apply) {
            mtr::coop::level_hook::apply_remote_transition(apply_name);
            // apply_remote_transition's setter trampoline returns
            // synchronously after firing on_load_start_static and
            // on_load_complete_static — both already ran by the time
            // we get here. Clear the in-flight pin so future pose/
            // input recvs don't accidentally read a stale counter.
            std::scoped_lock lk(m_mu);
            m_apply_in_flight = false;
        }
    }

    // Auto-orphan-spawn-on-session.
    //
    // When all four conditions hold, fire try_spawn_p2() to materialise an
    // orphan for the peer. Conditions:
    //   (i)  a co-op session is active (host or client),
    //   (ii) at least one packet from the peer has arrived (m_peer_seen
    //        latched by on_remote_packet on the recv thread),
    //   (iii) no Remote wrapper exists yet (idempotency),
    //   (iv) the engine is in gameplay state (is_in_gameplay() — same gate
    //        the manual probe uses; otherwise try_spawn_p2 would early-
    //        return with "gated: not in gameplay" and the trigger would
    //        be consumed without effect on a buffered flag).
    //
    // Retry policy: m_peer_seen is a LATCH, not a one-shot. While
    // is_in_gameplay() returns false (main menu / loading / cutscene),
    // do_pulse re-checks every sim tick until the engine reaches gameplay,
    // at which point try_spawn_p2 fires. The has_remote_locked() check
    // then prevents the auto-path from re-firing on subsequent pulses.
    //
    // Thread safety: this runs on the sim thread (sim_decouple aggregator
    // POST hook). try_spawn_p2 itself installs/uninstalls breadcrumb
    // hooks and calls entity_factory_construct — engine-thread-only
    // operations. The recv thread never reaches this code; it only
    // writes the m_peer_seen atomic in on_remote_packet (Principle 7
    // — transport stays at the wrapper boundary).
    //
    // Spawn position: try_spawn_p2 internally uses engine_wilbur's
    // current world position (read at call time) so the orphan spawns
    // at the local player's location rather than {0,0,0} which may be
    // outside level bounds. See coop_spawn_probe.cpp kInitPos logic.
    //
    // MTA precedent: CPacketHandler::Packet_PlayerList calls
    // `new CClientPlayer(...)` synchronously on the game thread, gated
    // on STATUS_JOINED — the analogue of our is_in_gameplay() check.
    // No queue, no recv-thread construction.
    // reference/mtasa-blue/Client/mods/deathmatch/logic/CPacketHandler.cpp:929
    {
        auto& net = mtr::coop::net::NetSession::instance();
        if (net.active()
            && m_peer_seen.load(std::memory_order_relaxed)) {
            // Brief lock just for has_remote_locked. We RELEASE it before
            // calling try_spawn_p2 because try_spawn_p2 → register_remote
            // re-acquires m_mu; holding it across that call would
            // self-deadlock.
            bool need_spawn = false;
            {
                std::scoped_lock lk(m_mu);
                // Use the LIVE-form check. A wrapper that
                // survived a level change (engine_entity == nullptr)
                // counts as "needs spawn" — register_remote rebinds
                // it instead of creating a new one. Without this, the
                // auto-spawn path never fires post-level-change because
                // the invalidated wrapper still satisfies has_remote.
                need_spawn = !has_live_remote_locked();
            }
            if (need_spawn && mtr::coop_spawn_probe::is_in_gameplay()) {
                // try_spawn_p2 logs its own diagnostic on the result; we
                // don't double-log here to keep the heartbeat clean.
                // try_spawn_p2 (with session active) keeps the orphan
                // alive AND calls register_remote internally — by the
                // next pulse, has_remote_locked() returns true and the
                // auto-spawn loop terminates.
                mtr::coop_spawn_probe::try_spawn_p2();
            }
        }
    }

    bool should_log = false;
    uint64_t pulse_snap = 0;
    std::size_t n_snap = 0;
    uint64_t p0_snap = 0, p1_snap = 0;
    // Aggregate interp diagnostics. Snapshot under the lock,
    // print outside — same pattern as the pulse_count snapshot above, so
    // logging never re-enters log's mutex while we hold m_mu.
    uint64_t interp_writes_sum = 0;
    uint64_t interp_pushes_sum = 0;
    uint64_t interp_faults_sum = 0;

    {
        std::scoped_lock lk(m_mu);

        // Even when no players are registered, advance the counter so the
        // "is the pulse wired" diagnostic works (early ticks before any
        // spawn show pulse_count > 0, players=0).
        for (auto& up : m_players) {
            if (up) up->do_pulse();
        }
        ++m_pulse_count;
        // Periodic heartbeat: every 60 sim pulses. At default sim_hz=60
        // this is once per second. Snapshot the values under the lock so
        // they're consistent in the log line, but RELEASE the lock before
        // calling log::info — log holds its own mutex and we don't want
        // any m_mu → s_mu order to be reachable, so future log extensions
        // can never deadlock against the manager.
        if ((m_pulse_count % 60) == 0) {
            should_log = true;
            pulse_snap = m_pulse_count;
            n_snap = m_players.size();
            if (n_snap > 0 && m_players[0]) p0_snap = m_players[0]->pulse_count();
            if (n_snap > 1 && m_players[1]) p1_snap = m_players[1]->pulse_count();
            for (auto& up : m_players) {
                if (!up) continue;
                interp_writes_sum += up->interp_writes();
                interp_pushes_sum += up->interp_pushes();
                interp_faults_sum += up->interp_faults();
            }
        }
    }

    if (should_log) {
        // Default heartbeat stays as-is for backward-compatible log
        // greps. Interp diagnostics tail on only when interesting (any
        // non-zero), so the inert-scaffold case adds nothing to the log.
        if (interp_writes_sum || interp_pushes_sum || interp_faults_sum) {
            mtr::log::info("[mtr_player_manager] pulse: total=%llu players=%zu"
                           " p0_pulses=%llu p1_pulses=%llu"
                           " interp_writes=%llu pushes=%llu faults=%llu",
                           static_cast<unsigned long long>(pulse_snap), n_snap,
                           static_cast<unsigned long long>(p0_snap),
                           static_cast<unsigned long long>(p1_snap),
                           static_cast<unsigned long long>(interp_writes_sum),
                           static_cast<unsigned long long>(interp_pushes_sum),
                           static_cast<unsigned long long>(interp_faults_sum));
        } else {
            mtr::log::info("[mtr_player_manager] pulse: total=%llu players=%zu"
                           " p0_pulses=%llu p1_pulses=%llu",
                           static_cast<unsigned long long>(pulse_snap), n_snap,
                           static_cast<unsigned long long>(p0_snap),
                           static_cast<unsigned long long>(p1_snap));
        }
    }

    // Emit local pose on the wire (when a co-op session is
    // active). Capture is OUTSIDE m_mu so capture_entity_pose's SEH path
    // never escapes while we hold the manager mutex; encode + send are
    // also outside the lock to keep sendto from ever blocking sim with
    // m_mu held (reviewer P3 mitigation at root: lock-free send path).
    // The wire id is session-determined via NetSession; the time_ctx is
    // a sim-thread-only modular counter on the manager (no lock needed).
    //
    // snapshot the pending-transition state under m_mu in
    // one critical section. The host retransmits LevelTransition each
    // pulse until every remote ACKs; the rest of do_pulse below emits
    // pose+input as usual (no global gate — per MTA, gameplay packets
    // flow during transitions; ACK rendezvous is per-event).
    auto& net = mtr::coop::net::NetSession::instance();
    bool     pending_tx_snap         = false;
    uint16_t tx_counter_snap         = 0;
    char     tx_level_snap[32]       = {};
    bool     all_acked_snap          = false;
    bool     retransmit_exhausted    = false;
    bool     log_fully_acked         = false;
    bool     log_retransmit_giveup   = false;
    {
        std::scoped_lock lk(m_mu);
        pending_tx_snap = m_pending_transition;
        if (pending_tx_snap) {
            tx_counter_snap = m_transition_counter;
            std::strncpy(tx_level_snap, m_pending_level,
                         sizeof(tx_level_snap) - 1);
            tx_level_snap[sizeof(tx_level_snap) - 1] = '\0';
            // Walk Remote wrappers under the lock — outside lock would
            // race against on_remote_level_transition_ack writing
            // acked_counter on the recv thread (the writer takes m_mu
            // before calling set_acked_counter, same lock so our read
            // is serialised).
            //
            // No Remote wrapper does NOT mean all acked: the host would send one
            // LevelTransition and stop, whether it arrived or not. A wrapper
            // survives level changes, so the loop walks it and only flips all_acked when the ACK
            // genuinely arrived. To remain safe in the edge case "host
            // is alone with no Remote yet" (e.g. session active but
            // peer hasn't yet sent the first pose to trigger auto-
            // spawn), we count wrappers and treat zero-wrappers as
            // not-yet-acked so retransmit continues until the peer
            // shows up.
            bool any_remote = false;
            all_acked_snap = true;
            for (auto& up : m_players) {
                if (up && up->role() == MtrRemotePlayer::Role::Remote) {
                    any_remote = true;
                    if (up->acked_counter() != tx_counter_snap) {
                        all_acked_snap = false;
                        break;
                    }
                }
            }
            if (!any_remote) all_acked_snap = false;

            if (all_acked_snap) {
                m_pending_transition = false;
                m_pending_retransmit_remaining = 0;
                log_fully_acked = true;
            } else {
                // Decrement retransmit budget. Budget==0 means we've
                // tried K=180 pulses (~3 s at 60 Hz sim) without ACK;
                // give up to avoid spinning forever on a disconnected
                // peer. MTA's CResource invalidates a stale start via
                // a new counter; we cap by pulses because a level
                // transition is one-shot.
                if (m_pending_retransmit_remaining > 0) {
                    --m_pending_retransmit_remaining;
                } else {
                    retransmit_exhausted   = true;
                    log_retransmit_giveup  = true;
                    m_pending_transition   = false;
                }
            }
        }
    }
    if (log_fully_acked) {
        mtr::log::info("[mtr_player_manager] level_transition: counter=%u "
                       "fully ACKed; emission stops",
                       static_cast<unsigned>(tx_counter_snap));
    }
    if (log_retransmit_giveup) {
        mtr::log::info("[mtr_player_manager] level_transition: counter=%u "
                       "retransmit budget exhausted (no ACK in 180 pulses); "
                       "giving up — peer may be disconnected or behind "
                       "packet loss",
                       static_cast<unsigned>(tx_counter_snap));
    }

    if (net.active()) {
        // emit the LevelTransition broadcast each pulse
        // while not all peers have ACKed. Host-only emission. Skip if
        // the retransmit budget exhausted this tick (handled inside
        // the locked block above — host gave up logging the warning;
        // no point sending one final packet here too).
        if (pending_tx_snap
            && !all_acked_snap
            && !retransmit_exhausted
            && net.mode() == mtr::coop::net::SessionMode::Host) {
            mtr::coop::net::LevelTransitionBody lt{};
            lt.player_id          = net.local_wire_id();
            lt.transition_counter = tx_counter_snap;
            std::strncpy(lt.level_name, tx_level_snap,
                         sizeof(lt.level_name) - 1);
            lt.level_name[sizeof(lt.level_name) - 1] = '\0';
            uint8_t buf[mtr::coop::net::kLevelTransitionPacketSize];
            const std::size_t written =
                mtr::coop::net::encode_level_transition(buf, sizeof(buf), lt);
            if (written == mtr::coop::net::kLevelTransitionPacketSize) {
                net.send(buf, written);
            }
        }
    }

    if (net.active()) {
        if (void* w = engine_player::engine_wilbur_ptr()) {
            mtr::interp::EntityPose send_pose{};
            if (mtr::interp::capture_entity_pose(w, send_pose)) {
                mtr::coop::net::PoseSnapshotBody body{};
                body.player_id = net.local_wire_id();
                body.time_ctx  = m_send_time_ctx++;
                std::memcpy(body.pos, send_pose.pos, sizeof(body.pos));
                std::memcpy(body.rot, send_pose.rot, sizeof(body.rot));
                uint8_t buf[mtr::coop::net::kPoseSnapshotPacketSize];
                const std::size_t written =
                    mtr::coop::net::encode_pose_snapshot(buf, sizeof(buf), body);
                if (written == mtr::coop::net::kPoseSnapshotPacketSize) {
                    net.send(buf, written);
                }
            }
        }

        // emit local input on the wire. Same time_ctx counter
        // as pose; the two streams share a sequence space because they
        // describe the same player's state at the same sim frame and
        // either-or out-of-order behaviour for one of them is acceptable
        // (pose ignores stale; input is last-wins). Capture reads dev_p1
        // which the engine populated earlier this sim frame via
        // sub_572340; the read is sim-thread-local (no shared mutex).
        // Encode + send mirror the pose path: outside any lock so sendto
        // never stalls under m_mu. Drop the send silently if dev_p1 isn't
        // yet captured (engine still on title screen / pre-acquire) — a
        // zero-state packet would mask "we haven't started" with "all
        // buttons released", which is observationally different on the
        // receiver side.
        mtr::coop::controlmapper_dev::P2InputState in{};
        if (mtr::coop::controlmapper_dev::capture_p1_state(in)) {
            mtr::coop::net::InputSnapshotBody ibody{};
            ibody.player_id = net.local_wire_id();
            ibody.time_ctx  = m_send_input_time_ctx++;
            std::memcpy(ibody.buttons, in.buttons, sizeof(ibody.buttons));
            std::memcpy(ibody.analogs, in.analogs, sizeof(ibody.analogs));
            uint8_t buf[mtr::coop::net::kInputSnapshotPacketSize];
            const std::size_t written =
                mtr::coop::net::encode_input_snapshot(buf, sizeof(buf), ibody);
            if (written == mtr::coop::net::kInputSnapshotPacketSize) {
                net.send(buf, written);
            }
        }
    }
}

void MtrPlayerManager::on_remote_packet(
    const mtr::coop::net::PoseSnapshotBody& body) {
    // Capture local-clock QPC BEFORE acquiring m_mu so the snapshot's
    // qpc reflects wall-clock arrival, not the moment after lock
    // acquisition (which could be milliseconds later under sim-thread
    // contention). Sender's QPC is meaningless across machines and is
    // intentionally not on the wire.
    const uint64_t recv_qpc = mtr::interp::qpc_now();

    // Stack-copy the body fields we'll touch outside the lock so the
    // log lines have stable values regardless of recv-thread reuse of
    // the parse buffer in NetSession.
    const uint8_t  body_player_id = body.player_id;
    const uint16_t body_time_ctx  = body.time_ctx;

    bool first_recv          = false;
    bool unknown_id_first    = false;
    bool out_of_order        = false;

    {
        std::scoped_lock lk(m_mu);
        MtrRemotePlayer* p = by_player_id_locked(body_player_id);
        if (!p) {
            // No wrapper for this id yet (e.g. orphan not yet spawned).
            // Log only the first occurrence — later packets may be
            // legitimately racing the spawn path.
            //
            // Signal the sim thread to materialise the
            // orphan on its next pulse. relaxed because the only thing
            // that matters is "eventually visible to do_pulse"; a missed
            // observation just means spawn happens one tick later, no
            // correctness consequence.
            m_peer_seen.store(true, std::memory_order_relaxed);
            if (!m_unknown_id_logged) {
                m_unknown_id_logged = true;
                unknown_id_first = true;
            }
        } else {
            // Modular out-of-order test (kProtocolVersion=2 widens
            // this to 16-bit). uint16_t - uint16_t promotes to (signed)
            // int in C++; explicit cast back to uint16_t recovers
            // wrap-around semantics. The 0xFFFF init value of
            // m_last_time_ctx + this comparison together let the first
            // packet of any sequence land cleanly.
            const uint16_t delta = static_cast<uint16_t>(
                body_time_ctx - p->last_time_ctx());
            if (delta >= 32768) {
                out_of_order = true;
            } else {
                p->update_time_ctx(body_time_ctx);
                p->set_interp_enabled(true);
                p->push_interp_snapshot_at(body.pos, body.rot, recv_qpc);
                if (!m_first_recv_logged) {
                    m_first_recv_logged = true;
                    first_recv = true;
                }
            }
        }
    }
    // Log outside the lock — discipline matches register_*, unregister,
    // and the do_pulse heartbeat. Out-of-order drops are intentionally
    // silent here; the diagnostic surface is NetSession::packets_recvd
    // versus the manager's interp_pushes_sum in the periodic heartbeat.
    if (first_recv) {
        mtr::log::info("[mtr_player_manager] on_remote_packet: first packet "
                       "accepted (wire player_id=%u)",
                       static_cast<unsigned>(body_player_id));
    }
    if (unknown_id_first) {
        mtr::log::info("[mtr_player_manager] on_remote_packet: no remote "
                       "wrapper for wire player_id=%u (dropping; future "
                       "occurrences silent until a remote is registered)",
                       static_cast<unsigned>(body_player_id));
    }
    (void)out_of_order;
}

void MtrPlayerManager::on_remote_input(
    const mtr::coop::net::InputSnapshotBody& body) {
    const uint8_t  body_player_id = body.player_id;
    const uint16_t body_time_ctx  = body.time_ctx;

    bool unknown_id_first = false;
    bool first_input_recv = false;

    {
        // Holding m_mu across set_pending_input: lock order is consistently
        // m_mu → m_input_mu in this path. The sim-thread drain path acquires
        // m_input_mu only (no nesting). set_pending_input is a short memcpy
        // under m_input_mu, so the m_mu hold time stays bounded.
        std::scoped_lock lk(m_mu);
        MtrRemotePlayer* p = by_player_id_locked(body_player_id);
        if (!p) {
            // No wrapper for this id yet — same auto-spawn signal as
            // on_remote_packet. A peer that started by sending input
            // (rather than pose) still arms the orphan-spawn latch.
            m_peer_seen.store(true, std::memory_order_relaxed);
            if (!m_unknown_id_logged_input) {
                m_unknown_id_logged_input = true;
                unknown_id_first = true;
            }
        } else {
            const bool accepted =
                p->set_pending_input(body_time_ctx, body.buttons, body.analogs);
            if (accepted && !m_first_input_recv_logged) {
                m_first_input_recv_logged = true;
                first_input_recv = true;
            }
        }
    }
    if (first_input_recv) {
        mtr::log::info("[mtr_player_manager] on_remote_input: first "
                       "input packet accepted (wire player_id=%u)",
                       static_cast<unsigned>(body_player_id));
    }
    if (unknown_id_first) {
        mtr::log::info("[mtr_player_manager] on_remote_input: no remote "
                       "wrapper for wire player_id=%u (dropping; future "
                       "occurrences silent until a remote is registered)",
                       static_cast<unsigned>(body_player_id));
    }
}

// === level-transition glue =====================================

void MtrPlayerManager::on_load_start_static(const char* level_name) {
    instance().on_load_start(level_name);
}

void MtrPlayerManager::on_load_complete_static(const char* level_name) {
    instance().on_load_complete(level_name);
}

void MtrPlayerManager::on_load_start(const char* level_name) {
    // level_hook only invokes this for arguments that pass
    // is_level_name; we don't need to re-filter here. But we DO need to
    // short-circuit early on SP / no-coop so the sole observable effect
    // there is the level_hook's own log line (which is unconditional
    // and useful for diagnosing stuck loads regardless of coop).
    auto& net = mtr::coop::net::NetSession::instance();
    const bool coop_active = net.active();

    // Snapshot work to do outside the lock. The lock is taken for state
    // mutation; broadcast happens later in do_pulse so the encode/send
    // cost never sits under m_mu (same discipline as the pose/input
    // send in do_pulse itself).
    bool        host_role        = false;
    uint16_t    counter_snap     = 0;
    std::size_t invalidated_snap = 0;

    {
        std::scoped_lock lk(m_mu);

        if (coop_active) {
            // Engine is about to destroy every entity in the level. The
            // sidecar map keys + Remote wrappers' engine pointers are
            // soon-to-be-freed memory. Invalidate (don't erase) so the
            // wrappers survive for the host's ACK rendezvous + auto-
            // spawn's rebind path. Engine-side teardown is NOT driven
            // (the engine destroys entities itself level-wide). See
            // invalidate_remotes_for_level_change_locked header.
            invalidated_snap = invalidate_remotes_for_level_change_locked();
        }

        if (coop_active
            && net.mode() == mtr::coop::net::SessionMode::Host) {
            // Host stages a new transition. Bump counter, snapshot
            // level name, mark pending so do_pulse retransmits each
            // pulse until every remote ACKs. Wraparound at 0xFFFF — see
            // remote_pose_packet.h LevelTransitionBody header comment.
            ++m_transition_counter;
            std::strncpy(m_pending_level, level_name,
                         sizeof(m_pending_level) - 1);
            m_pending_level[sizeof(m_pending_level) - 1] = '\0';
            m_pending_transition = true;
            host_role            = true;
            counter_snap         = m_transition_counter;
            // Initialise retransmit budget. K=180 pulses ≈ 3 s at 60 Hz
            // simulation. Decrements once per do_pulse outbound emission
            // until ACK arrives or budget exhausts.
            m_pending_retransmit_remaining = 180;
            // Reset per-peer ACK state on every fresh cycle. A peer
            // whose previous ACK was the latest possible value
            // (0xFFFE, say) shouldn't accidentally satisfy the next
            // counter's gate (0xFFFF would be "never acked", so any
            // == m_transition_counter comparison would be false anyway,
            // but explicit reset matches MTA's startCounter idiom and
            // makes the invariant easy to grep).
            for (auto& up : m_players) {
                if (up && up->role() == MtrRemotePlayer::Role::Remote) {
                    up->reset_acked_counter();
                }
            }
        }
    }

    if (invalidated_snap > 0) {
        mtr::log::info("[mtr_player_manager] level_change: invalidated %zu "
                       "Remote engine pointer(s); wrappers preserved for "
                       "ACK rendezvous + auto-spawn rebind",
                       invalidated_snap);
    }
    if (host_role) {
        mtr::log::info("[mtr_player_manager] level_transition: stage "
                       "counter=%u name=\"%s\" (broadcast begins next pulse)",
                       static_cast<unsigned>(counter_snap), level_name);
    } else {
        mtr::log::info("[mtr_player_manager] on_load_start: name=\"%s\""
                       " (coop_active=%d)", level_name,
                       coop_active ? 1 : 0);
    }
}

void MtrPlayerManager::on_load_complete(const char* level_name) {
    auto& net = mtr::coop::net::NetSession::instance();
    const bool coop_active = net.active();
    const bool is_client   = (net.mode()
                              == mtr::coop::net::SessionMode::Client);

    bool send_ack = false;
    uint16_t ack_counter_snap = 0;

    {
        std::scoped_lock lk(m_mu);
        // Clear m_peer_seen so auto-spawn re-arms
        // on the new level. The first inbound packet on the new map
        // latches it back to true and the next sim do_pulse fires
        // try_spawn_p2 once is_in_gameplay() returns true.
        m_peer_seen.store(false, std::memory_order_relaxed);

        if (coop_active && is_client) {
            // Client emits exactly one ACK per successfully-applied
            // transition. Re-transmits are driven by the host: if our
            // ACK is dropped, the host re-broadcasts the same
            // LevelTransition, which we recognise as a dedup
            // (m_last_remote_counter match) and re-ACK from
            // on_remote_level_transition.
            //
            // CRITICAL: use the pinned in-flight counter (if any),
            // NOT m_last_remote_counter. The recv thread can race-
            // update m_last_remote_counter between the apply starting
            // and on_load_complete firing — if a fresh transition N+1
            // lands mid-apply for N, we'd ACK N+1 here while only N's
            // engine setter actually ran.
            //
            // Fallback to m_last_remote_counter when m_apply_in_flight
            // is false, which covers the case of on_load_complete
            // firing for a host-side or SP transition (in those cases
            // send_ack is unused because is_client is false; but the
            // defensive fallback keeps the semantics stable if the
            // role-detection ever changes).
            send_ack         = true;
            ack_counter_snap = m_apply_in_flight
                              ? m_apply_in_flight_counter
                              : m_last_remote_counter;
        }
    }

    if (send_ack) {
        mtr::coop::net::LevelTransitionAckBody ack{};
        ack.player_id          = net.local_wire_id();
        ack.transition_counter = ack_counter_snap;
        uint8_t buf[mtr::coop::net::kLevelTransitionAckPacketSize];
        const std::size_t written =
            mtr::coop::net::encode_level_transition_ack(buf, sizeof(buf),
                                                        ack);
        if (written == mtr::coop::net::kLevelTransitionAckPacketSize) {
            net.send(buf, written);
        }
        mtr::log::info("[mtr_player_manager] level_transition: ACK sent "
                       "counter=%u (level=\"%s\")",
                       static_cast<unsigned>(ack_counter_snap), level_name);
    } else {
        mtr::log::info("[mtr_player_manager] on_load_complete: name=\"%s\""
                       " (coop_active=%d, peer_seen reset)", level_name,
                       coop_active ? 1 : 0);
    }
}

std::size_t MtrPlayerManager::invalidate_remotes_for_level_change_locked() {
    // Wrapper-survives-level-change pattern. The engine destroys every
    // entity in the current level during teardown — our `engine_entity`
    // pointers become dangling. We MUST clear those pointers. But
    // erasing the wrapper from m_players +
    // m_by_engine as well would break two cross-peer invariants:
    //
    //   1. Host's retransmit liveness. After erase, the for-each-
    //      Remote loop in do_pulse walks zero wrappers and the
    //      all_acked_snap=true short-circuit clears m_pending_transition
    //      on the very first pulse — host emits ONE LevelTransition
    //      then stops, regardless of whether the client received it.
    //
    //   2. Host's ACK rendezvous. by_player_id_locked in
    //      on_remote_level_transition_ack returns nullptr after erase
    //      — every incoming ACK silently misses. Even if (1) were
    //      fixed, the host could never observe the ACK.
    //
    // MTA's analogue (CClientStreamer::SetDimension,
    // CClientStreamer.cpp:196-221) keeps the CClientPed wrapper alive
    // and only unstreams the engine ped. Our analogue: keep the
    // MtrRemotePlayer wrapper in m_players + m_by_engine ABSENT (since
    // the engine ptr key is dead), null the engine pointer on the
    // wrapper, and let register_remote re-bind the wrapper on the new
    // level (register_remote's rebind branch above looks for an
    // invalidated Remote wrapper by player_id and re-attaches it).
    //
    // We do NOT erase the wrapper from m_players. We DO clear m_by_engine
    // entries for Remote wrappers (the keys are dangling addresses).
    for (auto it = m_by_engine.begin(); it != m_by_engine.end(); ) {
        if (it->second
            && it->second->role() == MtrRemotePlayer::Role::Remote) {
            it = m_by_engine.erase(it);
        } else {
            ++it;
        }
    }
    std::size_t invalidated_count = 0;
    for (auto& up : m_players) {
        if (up && up->role() == MtrRemotePlayer::Role::Remote
            && up->engine_entity() != nullptr) {
            up->invalidate_engine_entity();
            ++invalidated_count;
        }
    }
    // No log here — caller (on_load_start) logs the count outside m_mu
    // per snapshot-then-log discipline.
    return invalidated_count;
}

void MtrPlayerManager::on_remote_level_transition(
    const mtr::coop::net::LevelTransitionBody& body) {
    auto& net = mtr::coop::net::NetSession::instance();
    // Host never applies inbound LevelTransition — host IS the authority.
    // A buggy client emitting one is silently dropped.
    if (net.mode() != mtr::coop::net::SessionMode::Client) return;

    const uint16_t body_counter = body.transition_counter;
    // body.level_name has been validated null-terminated within 32 bytes
    // by parse_level_transition.

    bool first_log   = false;
    bool need_re_ack = false;

    {
        std::scoped_lock lk(m_mu);

        if (m_last_remote_counter_valid
            && body_counter == m_last_remote_counter) {
            // Dedup: host is retransmitting the same transition. Our
            // earlier ACK presumably dropped; queue a re-ACK now (from
            // outside the lock). Don't re-apply — the apply already
            // ran, or is in flight as m_pending_remote_apply.
            need_re_ack = true;
        } else {
            // Fresh transition. Park for sim-thread drain in do_pulse.
            // Two recvs in a row before do_pulse drains: last-wins
            // because we overwrite. That's correct — only the latest
            // host counter matters.
            m_last_remote_counter       = body_counter;
            m_last_remote_counter_valid = true;
            std::strncpy(m_pending_remote_apply_level, body.level_name,
                         sizeof(m_pending_remote_apply_level) - 1);
            m_pending_remote_apply_level[
                sizeof(m_pending_remote_apply_level) - 1] = '\0';
            // Store the counter alongside the level name. on_load_
            // complete's ACK reads this captured value via
            // m_apply_in_flight_counter — preserves the host-counter
            // / engine-setter pairing across recv-thread races.
            m_pending_remote_apply_counter = body_counter;
            m_pending_remote_apply = true;
            if (!m_first_level_recv_logged) {
                m_first_level_recv_logged = true;
                first_log = true;
            }
        }
    }

    if (first_log) {
        mtr::log::info("[mtr_player_manager] level_transition: recv "
                       "counter=%u name=\"%s\" (first; will apply on "
                       "sim thread)",
                       static_cast<unsigned>(body_counter),
                       body.level_name);
    }
    if (need_re_ack) {
        // Re-ACK uses the cached counter (== body_counter == last_remote).
        mtr::coop::net::LevelTransitionAckBody ack{};
        ack.player_id          = net.local_wire_id();
        ack.transition_counter = body_counter;
        uint8_t buf[mtr::coop::net::kLevelTransitionAckPacketSize];
        const std::size_t written =
            mtr::coop::net::encode_level_transition_ack(buf, sizeof(buf),
                                                        ack);
        if (written == mtr::coop::net::kLevelTransitionAckPacketSize) {
            net.send(buf, written);
        }
    }
}

void MtrPlayerManager::on_remote_level_transition_ack(
    const mtr::coop::net::LevelTransitionAckBody& body) {
    auto& net = mtr::coop::net::NetSession::instance();
    // ACKs are host-inbound only. Client receiving an ACK = a buggy
    // peer; drop.
    if (net.mode() != mtr::coop::net::SessionMode::Host) return;

    const uint8_t  acker_id  = body.player_id;
    const uint16_t acked_ctr = body.transition_counter;

    bool first_log = false;
    bool accepted  = false;

    {
        std::scoped_lock lk(m_mu);
        // MTA's CResource::CanPlayerTriggerResourceStart (CResource.cpp:367)
        // analogue: only the CURRENT cycle's ACKs count. A late ACK
        // from a prior transition (counter mismatch) is silently
        // dropped — host moved on; that prior counter is meaningless.
        if (acked_ctr != m_transition_counter) {
            // Mismatch is the normal case if a peer is laggy or if the
            // first transition's ACK arrives after a fast second
            // transition started. No log — would spam under unstable
            // network conditions.
        } else {
            MtrRemotePlayer* p = by_player_id_locked(acker_id);
            if (p) {
                p->set_acked_counter(acked_ctr);
                accepted = true;
                if (!m_first_level_ack_logged) {
                    m_first_level_ack_logged = true;
                    first_log = true;
                }
            }
            // Unknown id — silent. Could happen if the client ACKed
            // before the host's auto-spawn registered the remote
            // wrapper; the next ACK (re-transmitted by the client
            // after its on_load_complete fires again, or by us re-
            // sending the LevelTransition) will land cleanly.
        }
    }

    if (first_log) {
        mtr::log::info("[mtr_player_manager] level_transition: first ACK "
                       "accepted counter=%u from peer_id=%u",
                       static_cast<unsigned>(acked_ctr),
                       static_cast<unsigned>(acker_id));
    }
    (void)accepted;
}

void MtrPlayerManager::unregister(MtrRemotePlayer* p) {
    if (!p) return;
    std::unique_ptr<MtrRemotePlayer> condemned;
    bool not_found = false;
    bool was_remote = false;
    {
        std::scoped_lock lk(m_mu);
        auto it = std::find_if(m_players.begin(), m_players.end(),
                               [p](const std::unique_ptr<MtrRemotePlayer>& up) {
                                   return up.get() == p;
                               });
        if (it == m_players.end()) {
            not_found = true;
        } else {
            condemned = std::move(*it);
            m_players.erase(it);
            if (condemned && condemned->engine_entity()) {
                m_by_engine.erase(condemned->engine_entity());
            }
            if (condemned
                && condemned->role() == MtrRemotePlayer::Role::Remote) {
                was_remote = true;
            }
            // Clear the one-shot log latches and the peer-seen
            // flag iff we just dropped a Remote. A reconnect from the peer
            // (different session, same process) must re-arm the auto-spawn
            // path AND re-log the first-recv / unknown-id diagnostics; the
            // process-lifetime latches otherwise silently swallow the
            // second session's diagnostics. Local-player unregister does
            // not arm any of these — leave the flags alone.
            if (was_remote && !has_remote_locked()) {
                m_first_recv_logged       = false;
                m_unknown_id_logged       = false;
                m_first_input_recv_logged = false;
                m_unknown_id_logged_input = false;
                m_peer_seen.store(false, std::memory_order_relaxed);
                // analogous one-shot latches for the level-
                // transition stream. A peer-reconnect must re-log the
                // first level recv / first ACK diagnostics, same
                // rationale as the pose/input latches.
                m_first_level_recv_logged   = false;
                m_first_level_ack_logged    = false;
                m_last_remote_counter_valid = false;
                m_last_remote_counter       = 0;
                m_pending_transition        = false;
                m_pending_remote_apply      = false;
                m_apply_in_flight           = false;
                m_pending_retransmit_remaining = 0;
                m_transition_counter        = 0;
            }
        }
    }
    // Outside the lock: log + drive engine teardown iff owns_engine.
    if (not_found) {
        mtr::log::info("[mtr_player_manager] unregister: %p not found", p);
        return;
    }
    if (condemned) {
        const uint8_t id = condemned->player_id();
        condemned->destroy_engine_entity_seh();
        mtr::log::info("[mtr_player_manager] unregister: id=%u done", id);
    }
}

} // namespace mtr::coop
