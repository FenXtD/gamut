// SPDX-License-Identifier: Apache-2.0
#include "protocol.hpp"

#include <algorithm>

namespace gamut::collab::detail {

using net::ByteReader;
using net::ByteWriter;

namespace {

void write_uuid(ByteWriter& w, const Uuid& u) {
    w.u64(u.hi);
    w.u64(u.lo);
}
Uuid read_uuid(ByteReader& r) {
    Uuid u;
    u.hi = r.u64();
    u.lo = r.u64();
    return u;
}

void write_json(ByteWriter& w, const json::Value& v) { w.str(json::stringify(v, false)); }

bool read_json(ByteReader& r, json::Value& out) {
    const std::string text = r.str(kMaxMessageBytes);
    if (r.failed()) return false;
    auto parsed = json::parse(text);
    if (!parsed) return false;
    out = std::move(parsed).value();
    return true;
}

bool read_snapshot(ByteReader& r, const Uuid& id, std::optional<json::Value>& out) {
    const std::uint8_t present = r.u8();
    if (r.failed() || present > 1) return false;
    if (!present) {
        out.reset();
        return true;
    }
    json::Value v;
    if (!read_json(r, v) || !v.is_object()) return false;
    // A snapshot must describe the entity it is filed under.
    Uuid inner;
    if (!Uuid::parse(v["uuid"].as_string_or(""), inner) || inner != id) return false;
    out = std::move(v);
    return true;
}

void write_snapshot(ByteWriter& w, const std::optional<json::Value>& s) {
    w.u8(s ? 1 : 0);
    if (s) write_json(w, *s);
}

ByteWriter start(Msg m) {
    ByteWriter w;
    w.u8(static_cast<std::uint8_t>(m));
    return w;
}

bool read_permission(ByteReader& r, Permission& p) {
    const std::uint8_t v = r.u8();
    if (r.failed() || v > static_cast<std::uint8_t>(Permission::Owner)) return false;
    p = static_cast<Permission>(v);
    return true;
}

} // namespace

bool decode_string(ByteReader& r, std::string& s, std::size_t max_bytes) {
    s = r.str(max_bytes);
    return r.ok();
}

void write_presence(ByteWriter& w, const Presence& p) {
    w.str(p.scene.substr(0, 1024));
    const std::size_t n = std::min(p.selection.size(), kMaxSelection);
    w.varuint(n);
    for (std::size_t i = 0; i < n; ++i)
        write_uuid(w, p.selection[i]);
    w.u8(p.has_camera ? 1 : 0);
    if (p.has_camera) {
        w.vec3(p.camera_position);
        w.quat(p.camera_rotation);
    }
    w.str(p.activity.substr(0, kMaxActivityBytes));
}

bool read_presence(ByteReader& r, Presence& p) {
    p = {};
    p.scene = r.str(1024);
    const std::uint64_t n = r.varuint();
    if (r.failed() || n > kMaxSelection) return false;
    p.selection.reserve(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i)
        p.selection.push_back(read_uuid(r));
    const std::uint8_t cam = r.u8();
    if (cam > 1) return false;
    p.has_camera = cam == 1;
    if (p.has_camera) {
        p.camera_position = r.vec3();
        p.camera_rotation = r.quat();
    }
    p.activity = r.str(kMaxActivityBytes);
    return r.ok();
}

void write_user(ByteWriter& w, const User& u) {
    w.u16(u.id);
    w.str(u.name.substr(0, kMaxNameBytes));
    w.u32(u.color & 0xFFFFFFu);
    w.u8(static_cast<std::uint8_t>(u.permission));
    w.u8(u.connected ? 1 : 0);
    write_presence(w, u.presence);
}

bool read_user(ByteReader& r, User& u) {
    u.id = r.u16();
    u.name = r.str(kMaxNameBytes);
    u.color = r.u32() & 0xFFFFFFu;
    if (!read_permission(r, u.permission)) return false;
    const std::uint8_t c = r.u8();
    if (c > 1) return false;
    u.connected = c == 1;
    return read_presence(r, u.presence) && u.id != kNoUser;
}

void write_states(ByteWriter& w, const std::vector<EntityState>& states) {
    w.varuint(states.size());
    for (const auto& s : states) {
        write_uuid(w, s.uuid);
        write_snapshot(w, s.snapshot);
    }
}

bool read_states(ByteReader& r, std::vector<EntityState>& states) {
    const std::uint64_t n = r.varuint();
    if (r.failed() || n > kMaxEditsPerChange || n > r.remaining()) return false;
    states.clear();
    states.reserve(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i) {
        EntityState s;
        s.uuid = read_uuid(r);
        if (r.failed() || s.uuid.is_nil() || !read_snapshot(r, s.uuid, s.snapshot)) return false;
        states.push_back(std::move(s));
    }
    return true;
}

std::vector<std::uint8_t> encode(const Hello& m) {
    ByteWriter w = start(Msg::Hello);
    w.u32(kMagic);
    w.u32(m.version);
    w.str(m.name.substr(0, kMaxNameBytes));
    w.u32(m.color & 0xFFFFFFu);
    w.str(m.password.substr(0, 256));
    write_uuid(w, m.token);
    w.u64(m.last_seq);
    return w.take();
}

bool decode(ByteReader& r, Hello& m) {
    if (r.u32() != kMagic) return false;
    m.version = r.u32();
    m.name = r.str(kMaxNameBytes);
    m.color = r.u32() & 0xFFFFFFu;
    m.password = r.str(256);
    m.token = read_uuid(r);
    m.last_seq = r.u64();
    return r.done();
}

std::vector<std::uint8_t> encode(const Welcome& m) {
    ByteWriter w = start(Msg::Welcome);
    w.u16(m.you);
    w.u8(static_cast<std::uint8_t>(m.permission));
    write_uuid(w, m.token);
    w.str(m.session_name.substr(0, 256));
    w.u64(m.seq);
    w.u64(m.last_change);
    w.u8(m.full ? 1 : 0);
    if (m.full) w.str(m.scene);
    w.varuint(m.users.size());
    for (const auto& u : m.users)
        write_user(w, u);
    return w.take();
}

bool decode(ByteReader& r, Welcome& m) {
    m.you = r.u16();
    if (!read_permission(r, m.permission)) return false;
    m.token = read_uuid(r);
    m.session_name = r.str(256);
    m.seq = r.u64();
    m.last_change = r.u64();
    const std::uint8_t full = r.u8();
    if (r.failed() || full > 1) return false;
    m.full = full == 1;
    if (m.full) m.scene = r.str(kMaxMessageBytes);
    const std::uint64_t n = r.varuint();
    if (r.failed() || n > kMaxUsers) return false;
    m.users.resize(static_cast<std::size_t>(n));
    for (auto& u : m.users)
        if (!read_user(r, u)) return false;
    return r.done() && m.you != kNoUser;
}

std::vector<std::uint8_t> encode_refuse(std::string_view reason) {
    ByteWriter w = start(Msg::Refuse);
    w.str(reason.substr(0, 512));
    return w.take();
}

std::vector<std::uint8_t> encode_bye(std::string_view reason) {
    ByteWriter w = start(Msg::Bye);
    w.str(reason.substr(0, 512));
    return w.take();
}

std::vector<std::uint8_t> encode(const Change& m) {
    ByteWriter w = start(Msg::Change);
    w.u64(m.id);
    w.str(std::string_view(m.label).substr(0, kMaxLabelBytes));
    w.varuint(m.edits.size());
    for (const auto& e : m.edits) {
        write_uuid(w, e.uuid);
        write_snapshot(w, e.before);
        write_snapshot(w, e.after);
    }
    return w.take();
}

bool decode(ByteReader& r, Change& m) {
    m.id = r.u64();
    m.label = r.str(kMaxLabelBytes);
    const std::uint64_t n = r.varuint();
    if (r.failed() || n > kMaxEditsPerChange || n > r.remaining()) return false;
    m.edits.clear();
    m.edits.reserve(static_cast<std::size_t>(n));
    for (std::uint64_t i = 0; i < n; ++i) {
        EntityEdit e;
        e.uuid = read_uuid(r);
        if (r.failed() || e.uuid.is_nil()) return false;
        if (!read_snapshot(r, e.uuid, e.before) || !read_snapshot(r, e.uuid, e.after)) return false;
        m.edits.push_back(std::move(e));
    }
    return r.done() && m.id != 0;
}

std::vector<std::uint8_t> encode(const Commit& m) {
    ByteWriter w = start(Msg::Commit);
    w.u64(m.seq);
    w.u16(m.author);
    w.u64(m.change_id);
    w.str(std::string_view(m.label).substr(0, kMaxLabelBytes));
    write_states(w, m.states);
    w.varuint(m.conflicts.size());
    for (const auto& c : m.conflicts) {
        w.u8(static_cast<std::uint8_t>(c.kind));
        write_uuid(w, c.entity);
        w.str(std::string_view(c.field).substr(0, 256));
        w.str(std::string_view(c.message).substr(0, 512));
        w.u16(c.author);
        w.u16(c.other);
    }
    return w.take();
}

bool decode(ByteReader& r, Commit& m) {
    m.seq = r.u64();
    m.author = r.u16();
    m.change_id = r.u64();
    m.label = r.str(kMaxLabelBytes);
    if (r.failed() || !read_states(r, m.states)) return false;
    const std::uint64_t n = r.varuint();
    if (r.failed() || n > kMaxEditsPerChange || n > r.remaining()) return false;
    m.conflicts.resize(static_cast<std::size_t>(n));
    for (auto& c : m.conflicts) {
        const std::uint8_t k = r.u8();
        if (k > static_cast<std::uint8_t>(ConflictKind::Invalid)) return false;
        c.kind = static_cast<ConflictKind>(k);
        c.entity = read_uuid(r);
        c.field = r.str(256);
        c.message = r.str(512);
        c.author = r.u16();
        c.other = r.u16();
    }
    return r.done() && m.seq != 0;
}

std::vector<std::uint8_t> encode_presence(UserId user, const Presence& p) {
    ByteWriter w = start(Msg::Presence);
    w.u16(user);
    write_presence(w, p);
    return w.take();
}

std::vector<std::uint8_t> encode_user(const User& u) {
    ByteWriter w = start(Msg::UserInfo);
    write_user(w, u);
    return w.take();
}

std::vector<std::uint8_t> encode_user_left(UserId user) {
    ByteWriter w = start(Msg::UserLeft);
    w.u16(user);
    return w.take();
}

std::vector<std::uint8_t> encode_set_permission(UserId user, Permission p) {
    ByteWriter w = start(Msg::SetPermission);
    w.u16(user);
    w.u8(static_cast<std::uint8_t>(p));
    return w.take();
}

std::vector<std::uint8_t> encode(const Snapshot& m) {
    ByteWriter w = start(Msg::Snapshot);
    w.u64(m.seq);
    w.str(m.scene);
    return w.take();
}

bool decode(ByteReader& r, Snapshot& m) {
    m.seq = r.u64();
    m.scene = r.str(kMaxMessageBytes);
    return r.done();
}

std::vector<std::uint8_t> encode(const Revert& m) {
    ByteWriter w = start(Msg::Revert);
    w.u64(m.change_id);
    w.str(std::string_view(m.reason).substr(0, 512));
    write_states(w, m.states);
    return w.take();
}

bool decode(ByteReader& r, Revert& m) {
    m.change_id = r.u64();
    m.reason = r.str(512);
    return !r.failed() && read_states(r, m.states) && r.done();
}

void send_message(net::Transport& transport, net::PeerId peer, std::span<const std::uint8_t> message) {
    // Room for the fragment header (type, total, offset) and any wrapper's own framing.
    constexpr std::size_t kHeader = 1 + 4 + 4;
    const std::size_t limit = transport.max_payload() > 256 ? transport.max_payload() - 64 : 192;
    if (message.size() <= limit) {
        transport.send(peer, net::Channel::Reliable, message);
        return;
    }
    const std::size_t chunk = limit - kHeader;
    for (std::size_t offset = 0; offset < message.size(); offset += chunk) {
        const std::size_t n = std::min(chunk, message.size() - offset);
        ByteWriter w = start(Msg::Fragment);
        w.u32(static_cast<std::uint32_t>(message.size()));
        w.u32(static_cast<std::uint32_t>(offset));
        w.bytes(message.subspan(offset, n));
        transport.send(peer, net::Channel::Reliable, w.data());
    }
}

Result<std::vector<std::uint8_t>> Reassembler::feed(std::vector<std::uint8_t> payload) {
    if (payload.empty()) return make_error(ErrorCode::ParseError, "empty collaboration message");
    if (payload[0] != static_cast<std::uint8_t>(Msg::Fragment)) {
        if (expected_ != 0) return make_error(ErrorCode::ParseError, "message inside an unfinished fragmented message");
        return payload;
    }
    ByteReader r(payload);
    (void)r.u8();
    const std::uint32_t total = r.u32();
    const std::uint32_t offset = r.u32();
    if (r.failed() || r.remaining() == 0) return make_error(ErrorCode::ParseError, "malformed fragment");
    if (total > max_bytes_) return make_error(ErrorCode::LimitExceeded, "collaboration message too large");
    if (expected_ == 0) {
        if (offset != 0) return make_error(ErrorCode::ParseError, "fragment out of order");
        expected_ = total;
        buffer_.clear();
    } else if (total != expected_ || offset != buffer_.size()) {
        return make_error(ErrorCode::ParseError, "fragment out of order");
    }
    const std::size_t n = r.remaining();
    if (buffer_.size() + n > expected_) return make_error(ErrorCode::ParseError, "fragment overruns its message");
    buffer_.insert(buffer_.end(), payload.end() - static_cast<std::ptrdiff_t>(n), payload.end());
    if (buffer_.size() < expected_) return std::vector<std::uint8_t>{};
    expected_ = 0;
    std::vector<std::uint8_t> out = std::move(buffer_);
    buffer_.clear();
    if (!out.empty() && out[0] == static_cast<std::uint8_t>(Msg::Fragment))
        return make_error(ErrorCode::ParseError, "nested fragment");
    return out;
}

bool equal_secret(std::string_view a, std::string_view b) noexcept {
    // Length leaks, content does not: every byte of the longer string is compared.
    const std::size_t n = std::max(a.size(), b.size());
    unsigned diff = a.size() == b.size() ? 0u : 1u;
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char x = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        const unsigned char y = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        diff |= static_cast<unsigned>(x ^ y);
    }
    return diff == 0;
}

} // namespace gamut::collab::detail
