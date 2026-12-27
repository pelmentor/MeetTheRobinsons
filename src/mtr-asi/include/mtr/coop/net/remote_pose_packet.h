// Wire format for co-op packets: pose, input and level transition.
//
// Four packet types share one header:
//
//   PoseSnapshot  — one Wilbur's pos+rot, sent
//                   each sim tick. Maps to MTA's PACKET_ID_PLAYER_PURESYNC.
//                   Receiver hands the decoded pose to
//                   `MtrRemotePlayer::push_interp_snapshot_at`.
//
//   InputSnapshot — one Wilbur's button + analog
//                   state, sent each sim tick. Maps to MTA's
//                   PACKET_ID_PLAYER_KEYSYNC. Receiver hands the body to
//                   `MtrRemotePlayer::set_pending_input`; the sim thread
//                   drains it into dev_p2 via `write_p2_state` at the
//                   per-entity-tick PRE swap window (one application per
//                   sim frame, so the prev/curr edge-detect cycle is
//                   preserved no matter how many recvs arrive between
//                   frames). MTA's keysync uses the same deferred-queue
//                   pattern — see CClientPed::UpdateKeysync at
//                   CClientPed.cpp:3530. Without this protocol, the
//                   remote Wilbur slides with no anim and the wrong
//                   weapon equipped.
//
//   LevelTransition / LevelTransitionAck —
//                   Host-authoritative level-change signal. Maps to MTA's
//                   SET_ELEMENT_DIMENSION RPC via CElementRPCPacket (see
//                   Server/CStaticFunctionDefinitions.cpp:1589 + Client/
//                   rpc/CElementRPCs.cpp:248-311). Reliable-ish: host
//                   retransmits the LevelTransition each sim pulse until
//                   each peer's ACK lands with a matching counter. The
//                   modular counter (`startCounter` in MTA parlance —
//                   CResource.cpp:367) ensures a stale ACK from a prior
//                   cycle cannot be misattributed to the current cycle.
//                   Receiver applies via `level_hook::apply_remote_
//                   transition` (sim-thread only) which sets the
//                   thread-local from-net guard so the setter PRE-hook
//                   does not suppress the call.
//
// Design:
//   - minimum fields          — pos + rot only (matches the
//                                existing `EntityPose`). Velocity /
//                                anim / health / weapon land as
//                                separate steps when each is
//                                demonstrated necessary.
//   - no engine knowledge     — this header lives under coop/net/;
//                                no engine VA derefs, no engine class
//                                knowledge. Pure wire types.
//
// Endianness: x86 Windows is the only supported platform, both ends.
// The wire format is host-endian (LE) by definition; no byte-swap is
// needed. If a non-x86 endpoint is ever in scope, that's a v2 of the
// protocol with explicit conversion — never a silent compat path.

#pragma once

#include <cstddef>
#include <cstdint>

namespace mtr::coop::net {

// Bumped when ANY known packet type's wire layout changes. Receiver
// drops packets with version != kProtocolVersion (no negotiated
// downgrade; there's exactly one protocol in play).
//
// v2: time_ctx widened from uint8_t to uint16_t to
// remove the 8-bit modular-wrap ambiguity window (4.27s at 60Hz emit
// rate, half-window at 2.13s).
// Wire size unchanged — the prior _pad[2] slot absorbed the widening.
//
// v3: added PacketType::InputSnapshot for input
// replication. Existing PoseSnapshot wire layout unchanged; the
// version bump expresses "the receiver now knows about input packets".
// No compatibility path with v2: both ends run the same build.
//
// v4: added PacketType::LevelTransition + LevelTransitionAck
// for host-authoritative level sync. Existing v3 packet
// layouts unchanged; no v3 compatibility path.
constexpr uint16_t kProtocolVersion = 4;

// Magic prefix on every datagram. Defends against an unrelated UDP
// packet on the same port being parsed as a coop packet. Bytes on the
// wire: 'M','R','C','O' (Meet The Robinsons co-op). Stored as a
// little-endian uint32_t so a memcpy of the first 4 bytes equals
// this constant on x86.
constexpr uint32_t kPacketMagic = 0x4F43524D;

// Discriminant for the body that follows the header. New values are
// appended; existing values are never reused or renumbered.
enum class PacketType : uint8_t {
    PoseSnapshot       = 1,
    InputSnapshot      = 2,
    LevelTransition    = 3,
    LevelTransitionAck = 4,
};

#pragma pack(push, 1)

// 8 bytes on the wire. Reads from offset 0 of every datagram.
struct PacketHeader {
    uint32_t magic;    // == kPacketMagic
    uint16_t version;  // == kProtocolVersion
    uint8_t  type;     // PacketType
    uint8_t  _pad;     // reserved, zero on wire
};

// 52 bytes on the wire. Reads from offset 8 of a PoseSnapshot datagram.
// player_id  : which player this pose belongs to (0 = host's own, 1 = first
//              remote, ...). Receiver looks up `MtrRemotePlayer` by this id.
// _pad       : reserved, zero on wire. Sits between player_id and the
//              naturally 2-byte-aligned time_ctx (also forces a stable
//              layout under #pragma pack regardless of compiler defaults).
// time_ctx   : rolling counter the sender bumps each emit. Used by the
//              receiver to drop out-of-order datagrams (UDP doesn't preserve
//              order). Comparison is modular: newer iff (uint16_t)(incoming
//              - last) < 32768. At 60Hz emit, the 16-bit counter wraps every
//              ~18 min and the half-window for stale-vs-fresh ambiguity is
//              ~9 min — well past any realistic packet delay.
// pos / rot  : layout-compatible with `mtr::interp::EntityPose::pos/rot`
//              (engine offsets +0x58 and +0x70). Receiver memcpy's these
//              fields into a stack-local EntityPose, then stamps
//              `qpc = qpc_now()` (sender QPC is meaningless on a different
//              machine — local-clock receive time is what interp needs).
struct PoseSnapshotBody {
    uint8_t  player_id;
    uint8_t  _pad;
    uint16_t time_ctx;
    float    pos[3];
    float    rot[9];
};

// 38 bytes on the wire. Reads from offset 8 of an InputSnapshot datagram.
//
// player_id  : which player this input belongs to. Same id-space as
//              PoseSnapshotBody. Receiver looks up `MtrRemotePlayer` by
//              this id and parks the body in its pending-input slot.
// _pad       : reserved, zero on wire. Aligns time_ctx to a 2-byte
//              boundary and pins the layout under #pragma pack.
// time_ctx   : modular sequence counter, same semantics as PoseSnapshot.
//              Out-of-order input snapshots are dropped (last-wins is the
//              desired behaviour because each snapshot is the full state).
// buttons    : 18 "curr" bytes per the engine's CM::vt[5] read schedule
//              (`*(dev + 13 + 2*i)` for i in 0..17). 1 = pressed,
//              0 = released. The receiver shifts curr → prev at write
//              time inside `controlmapper_dev::write_p2_state` so the
//              engine's WasButtonJustPressed edge detector keeps working.
// analogs    : 4 floats per CM::vt[4] read schedule
//              (`*(float*)(dev + 0x34 + 4*i)` for i in 0..3). Range
//              -1.0..+1.0 expected; receiver does not clamp.
//              Mapping: analogs[i] corresponds to v4=i+1 in CM::vt[4]'s
//              internal mapping table. So analogs[0] = v4=1 = dev+0x34,
//              analogs[3] = v4=4 = dev+0x40. v4=0 (dev+0x30) is never
//              read in normal gameplay and is intentionally NOT
//              transmitted; future addition of a 5th analog would mean
//              transmitting v4=0 as analogs[4] (= prepend), not append.
struct InputSnapshotBody {
    uint8_t  player_id;
    uint8_t  _pad;
    uint16_t time_ctx;
    uint8_t  buttons[18];
    float    analogs[4];
};

// 36 bytes on the wire. Reads from offset 8 of a LevelTransition datagram.
//
// player_id          : sender (informational; only the host is the
//                      authority for a transition). Receiver does NOT use this to look up a
//                      MtrRemotePlayer wrapper; transitions are global
//                      across all peers.
// _pad               : reserved, zero on wire. Aligns transition_counter
//                      to a 2-byte boundary.
// transition_counter : monotonic uint16_t assigned by the host the moment
//                      it enters a new level. Increments by 1 per transition.
//                      Acts as MTA's `startCounter` (CResource.cpp:367):
//                      the receiver echoes it in the matching ACK; the
//                      host accepts an ACK only if `body.counter ==
//                      m_transition_counter` so a late ACK from a prior
//                      cycle cannot be misattributed. Modular comparison
//                      not needed in practice — a transition rate of
//                      <1/s gives ~18 hours of wrap headroom — but we
//                      use simple equality, accepting that the equality
//                      gate becomes unsafe if the host ever transitions
//                      65536 times. Outside realistic gameplay.
// level_name         : null-terminated. 32 bytes is sufficient for every
//                      level in the engine's WorldDatabase (longest is
//                      `a2_altfuture_robinsonext` = 24 chars). Trailing
//                      bytes after the terminator are zeroed on wire to
//                      keep the packet deterministic and close a stack-
//                      bytes-over-network channel. Receiver passes the
//                      string to level_hook::apply_remote_transition,
//                      which routes it to the engine's state-machine
//                      setter at 0x524380.
struct LevelTransitionBody {
    uint8_t  player_id;
    uint8_t  _pad;
    uint16_t transition_counter;
    char     level_name[32];
};

// 4 bytes on the wire. Reads from offset 8 of a LevelTransitionAck
// datagram. Sent by the client after its local on_load_complete fires;
// retransmitted only if the host keeps re-sending LevelTransition (a
// dropped ACK is replayed via re-receive-then-re-ack).
//
// player_id          : sender of the ACK (the peer who just finished
//                      loading the host's broadcast level). Host looks
//                      up MtrRemotePlayer by this id and stamps its
//                      acked_counter slot.
// transition_counter : echo of the LevelTransitionBody.transition_counter
//                      this ACK is for. Host's `m_transition_counter`
//                      must equal this for the ACK to be accepted; stale
//                      ACKs (from a prior cycle) are dropped silently.
struct LevelTransitionAckBody {
    uint8_t  player_id;
    uint8_t  _pad;
    uint16_t transition_counter;
};

#pragma pack(pop)

static_assert(sizeof(PacketHeader) == 8,
              "PacketHeader wire size must be exactly 8 bytes");
static_assert(sizeof(PoseSnapshotBody) == 52,
              "PoseSnapshotBody wire size must be exactly 52 bytes");
static_assert(sizeof(InputSnapshotBody) == 38,
              "InputSnapshotBody wire size must be exactly 38 bytes");
static_assert(sizeof(LevelTransitionBody) == 36,
              "LevelTransitionBody wire size must be exactly 36 bytes");
static_assert(sizeof(LevelTransitionAckBody) == 4,
              "LevelTransitionAckBody wire size must be exactly 4 bytes");

// Total datagram size for a pose snapshot. Receiver allocates at least
// this much for its recv buffer; sender writes exactly this many bytes.
constexpr std::size_t kPoseSnapshotPacketSize =
    sizeof(PacketHeader) + sizeof(PoseSnapshotBody);  // 60

constexpr std::size_t kInputSnapshotPacketSize =
    sizeof(PacketHeader) + sizeof(InputSnapshotBody);  // 46

constexpr std::size_t kLevelTransitionPacketSize =
    sizeof(PacketHeader) + sizeof(LevelTransitionBody);  // 44

constexpr std::size_t kLevelTransitionAckPacketSize =
    sizeof(PacketHeader) + sizeof(LevelTransitionAckBody);  // 12

// ---------------------------------------------------------------------------
// Encode / decode. memcpy-based — no reinterpret_cast'ing of unaligned recv
// buffers, no UB. Both ends are x86-LE, so no byte-swap.
// ---------------------------------------------------------------------------

// Validate that `bytes[0..len)` starts with a header for our protocol
// (magic + version match). On success, fills `out` from the first 8
// bytes and returns true. On failure, leaves `out` untouched and
// returns false. Does NOT inspect `type` — caller dispatches on that.
bool parse_header(const uint8_t* bytes, std::size_t len, PacketHeader& out);

// After a successful parse_header that returned PacketType::PoseSnapshot,
// validate the body length and decode the 52-byte body. Returns true on
// success and fills `out_body`; returns false if `len` is too small.
bool parse_pose_snapshot(const uint8_t* bytes, std::size_t len,
                         PoseSnapshotBody& out_body);

// Serialise a pose snapshot into `bytes` for sending. Writes exactly
// `kPoseSnapshotPacketSize` bytes on success and returns that count.
// Returns 0 if `cap` is too small (caller dropped the send). Header is
// constructed internally (magic + version + PoseSnapshot type).
std::size_t encode_pose_snapshot(uint8_t* bytes, std::size_t cap,
                                 const PoseSnapshotBody& body);

// After a successful parse_header that returned PacketType::InputSnapshot,
// validate the body length and decode the 38-byte body.
bool parse_input_snapshot(const uint8_t* bytes, std::size_t len,
                          InputSnapshotBody& out_body);

// Serialise an input snapshot. Header constructed internally with
// PacketType::InputSnapshot. Returns kInputSnapshotPacketSize on success,
// 0 if `cap` is too small.
std::size_t encode_input_snapshot(uint8_t* bytes, std::size_t cap,
                                  const InputSnapshotBody& body);

// After a successful parse_header that returned PacketType::LevelTransition,
// validate the body length and decode the 36-byte body. Returns true on
// success and fills `out_body`. The caller MUST treat `out_body.level_name`
// as untrusted input — verify it is null-terminated within the array
// (parse_level_transition does this internally; on failure to find a
// terminator within 32 bytes the function returns false rather than
// returning a non-null-terminated string).
bool parse_level_transition(const uint8_t* bytes, std::size_t len,
                            LevelTransitionBody& out_body);

// Serialise a level transition. Header constructed internally with
// PacketType::LevelTransition. Returns kLevelTransitionPacketSize on
// success, 0 if `cap` is too small. The caller-supplied
// `body.level_name` is copied verbatim (no truncation of input strings —
// caller must ensure null-terminated within 32 bytes before calling).
std::size_t encode_level_transition(uint8_t* bytes, std::size_t cap,
                                    const LevelTransitionBody& body);

// After a successful parse_header that returned
// PacketType::LevelTransitionAck, decode the 4-byte body.
bool parse_level_transition_ack(const uint8_t* bytes, std::size_t len,
                                LevelTransitionAckBody& out_body);

// Serialise a level transition ACK. Header constructed internally with
// PacketType::LevelTransitionAck.
std::size_t encode_level_transition_ack(uint8_t* bytes, std::size_t cap,
                                        const LevelTransitionAckBody& body);

} // namespace mtr::coop::net
