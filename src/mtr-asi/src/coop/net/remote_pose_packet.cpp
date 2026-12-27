// Wire format encode/decode for co-op pose snapshots. See header for
// design rationale and field-by-field semantics.

#include "mtr/coop/net/remote_pose_packet.h"

#include <cstring>

namespace mtr::coop::net {

bool parse_header(const uint8_t* bytes, std::size_t len, PacketHeader& out) {
    if (bytes == nullptr) return false;
    if (len < sizeof(PacketHeader)) return false;

    PacketHeader hdr{};
    std::memcpy(&hdr, bytes, sizeof(PacketHeader));

    if (hdr.magic != kPacketMagic) return false;
    if (hdr.version != kProtocolVersion) return false;

    out = hdr;
    return true;
}

bool parse_pose_snapshot(const uint8_t* bytes, std::size_t len,
                         PoseSnapshotBody& out_body) {
    if (bytes == nullptr) return false;
    if (len < kPoseSnapshotPacketSize) return false;

    std::memcpy(&out_body, bytes + sizeof(PacketHeader),
                sizeof(PoseSnapshotBody));
    return true;
}

std::size_t encode_pose_snapshot(uint8_t* bytes, std::size_t cap,
                                 const PoseSnapshotBody& body) {
    if (bytes == nullptr) return 0;
    if (cap < kPoseSnapshotPacketSize) return 0;

    PacketHeader hdr{};
    hdr.magic   = kPacketMagic;
    hdr.version = kProtocolVersion;
    hdr.type    = static_cast<uint8_t>(PacketType::PoseSnapshot);
    hdr._pad    = 0;

    // Zero the body's reserved padding before sending. Caller may pass a
    // body filled field-by-field from live engine data, leaving _pad with
    // whatever was on the stack — deterministic wire bytes are worth a
    // 52-byte stack copy, and this closes a tiny stack-bytes-over-network
    // disclosure channel.
    PoseSnapshotBody wire_body = body;
    wire_body._pad = 0;

    std::memcpy(bytes, &hdr, sizeof(PacketHeader));
    std::memcpy(bytes + sizeof(PacketHeader), &wire_body,
                sizeof(PoseSnapshotBody));
    return kPoseSnapshotPacketSize;
}

bool parse_input_snapshot(const uint8_t* bytes, std::size_t len,
                          InputSnapshotBody& out_body) {
    if (bytes == nullptr) return false;
    if (len < kInputSnapshotPacketSize) return false;

    std::memcpy(&out_body, bytes + sizeof(PacketHeader),
                sizeof(InputSnapshotBody));
    return true;
}

std::size_t encode_input_snapshot(uint8_t* bytes, std::size_t cap,
                                  const InputSnapshotBody& body) {
    if (bytes == nullptr) return 0;
    if (cap < kInputSnapshotPacketSize) return 0;

    PacketHeader hdr{};
    hdr.magic   = kPacketMagic;
    hdr.version = kProtocolVersion;
    hdr.type    = static_cast<uint8_t>(PacketType::InputSnapshot);
    hdr._pad    = 0;

    // Same padding-zero rationale as encode_pose_snapshot.
    InputSnapshotBody wire_body = body;
    wire_body._pad = 0;

    std::memcpy(bytes, &hdr, sizeof(PacketHeader));
    std::memcpy(bytes + sizeof(PacketHeader), &wire_body,
                sizeof(InputSnapshotBody));
    return kInputSnapshotPacketSize;
}

bool parse_level_transition(const uint8_t* bytes, std::size_t len,
                            LevelTransitionBody& out_body) {
    if (bytes == nullptr) return false;
    if (len < kLevelTransitionPacketSize) return false;

    LevelTransitionBody body{};
    std::memcpy(&body, bytes + sizeof(PacketHeader),
                sizeof(LevelTransitionBody));

    // Untrusted-input invariant: level_name must be null-terminated
    // within its 32-byte field. A malformed (or hostile) sender that
    // omits the terminator could otherwise cause downstream strlen /
    // strcpy on a non-terminated buffer. Reject the packet rather
    // than silently truncate — last-byte=0 would mask the bug.
    bool has_terminator = false;
    for (size_t i = 0; i < sizeof(body.level_name); ++i) {
        if (body.level_name[i] == '\0') { has_terminator = true; break; }
    }
    if (!has_terminator) return false;

    out_body = body;
    return true;
}

std::size_t encode_level_transition(uint8_t* bytes, std::size_t cap,
                                    const LevelTransitionBody& body) {
    if (bytes == nullptr) return 0;
    if (cap < kLevelTransitionPacketSize) return 0;

    PacketHeader hdr{};
    hdr.magic   = kPacketMagic;
    hdr.version = kProtocolVersion;
    hdr.type    = static_cast<uint8_t>(PacketType::LevelTransition);
    hdr._pad    = 0;

    // Same padding/stack-bytes-zero rationale as the pose/input
    // encoders. We additionally zero any byte past the level_name's
    // terminator so the wire bytes are deterministic — two encodes
    // of "a1_egypt" produce byte-identical packets.
    LevelTransitionBody wire_body = body;
    wire_body._pad = 0;
    bool seen_term = false;
    for (size_t i = 0; i < sizeof(wire_body.level_name); ++i) {
        if (seen_term) {
            wire_body.level_name[i] = '\0';
        } else if (wire_body.level_name[i] == '\0') {
            seen_term = true;
        }
    }
    // Caller contract: input must be null-terminated within the 32-byte
    // field. If it isn't, the loop above leaves all 32 bytes intact;
    // force-terminate at the last byte to guarantee a valid string on
    // the wire even if the caller violated the contract. This is a
    // defensive write at the boundary,
    // because the alternative is sending a non-terminated string the
    // peer would reject — a silent send failure is worse than a
    // truncated level name on a contract violation.
    wire_body.level_name[sizeof(wire_body.level_name) - 1] = '\0';

    std::memcpy(bytes, &hdr, sizeof(PacketHeader));
    std::memcpy(bytes + sizeof(PacketHeader), &wire_body,
                sizeof(LevelTransitionBody));
    return kLevelTransitionPacketSize;
}

bool parse_level_transition_ack(const uint8_t* bytes, std::size_t len,
                                LevelTransitionAckBody& out_body) {
    if (bytes == nullptr) return false;
    if (len < kLevelTransitionAckPacketSize) return false;

    std::memcpy(&out_body, bytes + sizeof(PacketHeader),
                sizeof(LevelTransitionAckBody));
    return true;
}

std::size_t encode_level_transition_ack(uint8_t* bytes, std::size_t cap,
                                        const LevelTransitionAckBody& body) {
    if (bytes == nullptr) return 0;
    if (cap < kLevelTransitionAckPacketSize) return 0;

    PacketHeader hdr{};
    hdr.magic   = kPacketMagic;
    hdr.version = kProtocolVersion;
    hdr.type    = static_cast<uint8_t>(PacketType::LevelTransitionAck);
    hdr._pad    = 0;

    LevelTransitionAckBody wire_body = body;
    wire_body._pad = 0;

    std::memcpy(bytes, &hdr, sizeof(PacketHeader));
    std::memcpy(bytes + sizeof(PacketHeader), &wire_body,
                sizeof(LevelTransitionAckBody));
    return kLevelTransitionAckPacketSize;
}

} // namespace mtr::coop::net
