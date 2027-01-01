// SPDX-License-Identifier: Apache-2.0
// Collaboration wire format (ADR-2607). Not installed. Every message starts with a type byte;
// messages larger than the transport's payload limit are split into Fragment messages, which
// the reliable ordered channel delivers in order, so reassembly is sequential.
#pragma once
#include "gamut/collab/collab.hpp"
#include "gamut/net/wire.hpp"

#include <span>

namespace gamut::collab::detail {

inline constexpr std::uint32_t kMagic = 0x4C4F4347; // "GCOL"
inline constexpr std::size_t kMaxHelloBytes = 4096;
inline constexpr std::size_t kMaxSelection = 256;
inline constexpr std::size_t kMaxNameBytes = 64;
inline constexpr std::size_t kMaxActivityBytes = 128;
inline constexpr std::size_t kMaxLabelBytes = 256;
inline constexpr std::size_t kMaxEditsPerChange = 1u << 20;

enum class Msg : std::uint8_t {
    Hello = 1,
    Welcome = 2,
    Refuse = 3,
    Change = 4,
    Commit = 5,
    Presence = 6,
    UserInfo = 7,
    UserLeft = 8,
    SetPermission = 9,
    Snapshot = 10,
    Revert = 11,
    Fragment = 12,
    Bye = 13,
};

struct Hello {
    std::uint32_t version{kProtocolVersion};
    std::string name;
    std::uint32_t color{0};
    std::string password;
    Uuid token; // nil on first join
    std::uint64_t last_seq{0};
};

struct Welcome {
    UserId you{kNoUser};
    Permission permission{Permission::Viewer};
    Uuid token;
    std::string session_name;
    std::uint64_t seq{0};         // the host's sequence when this was sent
    std::uint64_t last_change{0}; // the highest change id of this user the host applied
    bool full{true};              // `scene` holds the whole document; otherwise commits follow
    std::string scene;            // JSON of scene::Scene::save()
    std::vector<User> users;
};

struct Revert {
    std::uint64_t change_id{0};
    std::string reason;
    std::vector<EntityState> states;
};

struct Snapshot {
    std::uint64_t seq{0};
    std::string scene;
};

void write_user(net::ByteWriter& w, const User& u);
[[nodiscard]] bool read_user(net::ByteReader& r, User& u);
void write_presence(net::ByteWriter& w, const Presence& p);
[[nodiscard]] bool read_presence(net::ByteReader& r, Presence& p);
void write_states(net::ByteWriter& w, const std::vector<EntityState>& states);
[[nodiscard]] bool read_states(net::ByteReader& r, std::vector<EntityState>& states);

[[nodiscard]] std::vector<std::uint8_t> encode(const Hello& m);
[[nodiscard]] std::vector<std::uint8_t> encode(const Welcome& m);
[[nodiscard]] std::vector<std::uint8_t> encode_refuse(std::string_view reason);
[[nodiscard]] std::vector<std::uint8_t> encode(const Change& m);
[[nodiscard]] std::vector<std::uint8_t> encode(const Commit& m);
[[nodiscard]] std::vector<std::uint8_t> encode_presence(UserId user, const Presence& p);
[[nodiscard]] std::vector<std::uint8_t> encode_user(const User& u);
[[nodiscard]] std::vector<std::uint8_t> encode_user_left(UserId user);
[[nodiscard]] std::vector<std::uint8_t> encode_set_permission(UserId user, Permission p);
[[nodiscard]] std::vector<std::uint8_t> encode(const Snapshot& m);
[[nodiscard]] std::vector<std::uint8_t> encode(const Revert& m);
[[nodiscard]] std::vector<std::uint8_t> encode_bye(std::string_view reason);

// Each decoder expects the reader positioned after the type byte and fails on malformed,
// oversized or trailing data.
[[nodiscard]] bool decode(net::ByteReader& r, Hello& m);
[[nodiscard]] bool decode(net::ByteReader& r, Welcome& m);
[[nodiscard]] bool decode(net::ByteReader& r, Change& m);
[[nodiscard]] bool decode(net::ByteReader& r, Commit& m);
[[nodiscard]] bool decode(net::ByteReader& r, Snapshot& m);
[[nodiscard]] bool decode(net::ByteReader& r, Revert& m);
[[nodiscard]] bool decode_string(net::ByteReader& r, std::string& s, std::size_t max_bytes);

// Sends `message` on the reliable channel, fragmented when it exceeds the transport's limit.
void send_message(net::Transport& transport, net::PeerId peer, std::span<const std::uint8_t> message);

// Reassembles fragmented messages of one peer.
class Reassembler {
  public:
    explicit Reassembler(std::size_t max_bytes = kMaxMessageBytes) : max_bytes_(max_bytes) {}
    // Feeds one received payload. Returns a complete message (possibly the payload itself), an
    // empty vector while a fragmented message is incomplete, or an error for malformed input.
    [[nodiscard]] Result<std::vector<std::uint8_t>> feed(std::vector<std::uint8_t> payload);
    [[nodiscard]] bool busy() const noexcept { return expected_ != 0; }

  private:
    std::size_t max_bytes_;
    std::size_t expected_{0};
    std::vector<std::uint8_t> buffer_;
};

// Constant-time comparison for passwords.
[[nodiscard]] bool equal_secret(std::string_view a, std::string_view b) noexcept;

} // namespace gamut::collab::detail
