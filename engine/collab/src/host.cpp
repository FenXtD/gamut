// SPDX-License-Identifier: Apache-2.0
// Collaboration host (ADR-2607): owns the authoritative scene, merges changes in arrival order.
#include "protocol.hpp"

#include "gamut/core/log.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace gamut::collab {

using namespace detail;

namespace {

constexpr double kHelloTimeout = 10.0;

struct Member {
    User user;
    Uuid token;
    std::uint64_t last_change{0};
    net::PeerId peer{0};
    double left_at{0.0};
    bool presence_dirty{false};
    bool info_dirty{false};
};

struct Connection {
    net::PeerId peer{0};
    double connected_at{0.0};
    UserId user{kNoUser}; // kNoUser until the Hello is accepted
    Reassembler reassembler;
};

Uuid random_token() {
    Uuid t;
    std::array<std::uint8_t, 16> bytes{};
    if (net::random_bytes(bytes)) {
        std::memcpy(&t.hi, bytes.data(), 8);
        std::memcpy(&t.lo, bytes.data() + 8, 8);
    } else {
        t = Uuid::generate();
    }
    if (t.is_nil()) t.lo = 1;
    return t;
}

void collect_subtree(const scene::Scene& scene, scene::Entity e, std::vector<Uuid>& out) {
    out.push_back(scene.uuid(e));
    for (const scene::Entity c : scene.children(e))
        collect_subtree(scene, c, out);
}

} // namespace

struct Host::Impl {
    std::unique_ptr<net::Transport> transport;
    scene::Scene* doc{nullptr};
    HostOptions options;
    std::vector<User> users_view; // rebuilt when members change
    std::vector<Member> members;  // members[0] is the host
    std::unordered_map<net::PeerId, Connection> connections;
    std::deque<Commit> history;
    std::uint64_t seq{0};
    std::vector<Event> events;
    // The last user to change each field, for telling people whose edit was overwritten.
    std::unordered_map<Uuid, std::unordered_map<std::string, UserId>, UuidHash> writers;
    std::unordered_map<Uuid, UserId, UuidHash> entity_writer;
    double now{0.0};
    // The first update's time is this object's time zero, so callers can pass any clock (seconds
    // since boot, since the program started, ...): work done before it, such as the join's
    // connect, is stamped 0 and must not look seconds old.
    double origin{-1.0};
    double last_presence{-1e9};
    UserId next_user{kHostUser + 1};

    Member* member(UserId id) {
        for (auto& m : members)
            if (m.user.id == id) return &m;
        return nullptr;
    }
    Member* member_by_token(const Uuid& t) {
        for (auto& m : members)
            if (!m.token.is_nil() && m.token == t) return &m;
        return nullptr;
    }

    void rebuild_users() {
        users_view.clear();
        for (const auto& m : members)
            users_view.push_back(m.user);
    }

    void send(net::PeerId peer, const std::vector<std::uint8_t>& msg) { send_message(*transport, peer, msg); }

    void broadcast(const std::vector<std::uint8_t>& msg, UserId except = kNoUser) {
        for (const auto& m : members)
            if (m.peer != 0 && m.user.id != except) send(m.peer, msg);
    }

    void refuse(net::PeerId peer, std::string_view reason) {
        send(peer, encode_refuse(reason));
        transport->disconnect(peer);
        connections.erase(peer);
    }

    Permission permission_for(const Hello& h, std::string& error) const {
        if (options.editor_password.empty() || equal_secret(h.password, options.editor_password))
            return Permission::Editor;
        if (!options.viewer_password.empty() && equal_secret(h.password, options.viewer_password))
            return Permission::Viewer;
        if (options.open_viewing && (h.password.empty() || options.viewer_password.empty())) return Permission::Viewer;
        error = "wrong password";
        return Permission::Viewer;
    }

    std::string scene_text() const { return json::stringify(doc->save(), false); }

    void on_hello(Connection& c, const Hello& h) {
        if (h.version != kProtocolVersion) {
            refuse(c.peer, "collaboration protocol " + std::to_string(h.version) + " is not supported (host speaks " +
                               std::to_string(kProtocolVersion) + "); use the same Gamut version");
            return;
        }
        Member* m = h.token.is_nil() ? nullptr : member_by_token(h.token);
        if (m && m->peer != 0) {
            // The same user connecting again before the old connection timed out: replace it.
            const net::PeerId old = m->peer;
            m->peer = 0;
            transport->disconnect(old);
            connections.erase(old);
        }
        Welcome w;
        if (m && now - m->left_at <= options.rejoin_window) {
            w.full = !(h.last_seq <= seq &&
                       (h.last_seq == seq || (!history.empty() && history.front().seq <= h.last_seq + 1)));
        } else {
            std::string error;
            const Permission p = permission_for(h, error);
            if (!error.empty()) {
                refuse(c.peer, error);
                return;
            }
            std::size_t online = 0;
            for (const auto& mm : members)
                online += (mm.peer != 0 || mm.user.id == kHostUser) ? 1 : 0;
            if (online >= std::min(options.max_users, kMaxUsers) || next_user == 0xFFFF) {
                refuse(c.peer, "the session is full");
                return;
            }
            // Forget members whose rejoin window passed, so the list does not grow forever.
            std::erase_if(members, [&](const Member& mm) {
                return mm.user.id != kHostUser && mm.peer == 0 && now - mm.left_at > options.rejoin_window;
            });
            Member fresh;
            fresh.user.id = next_user++;
            fresh.user.permission = p;
            fresh.token = random_token();
            members.push_back(std::move(fresh));
            m = &members.back();
            w.full = true;
        }
        m->user.name = h.name.empty() ? "Guest " + std::to_string(m->user.id) : h.name;
        m->user.color = h.color != 0 ? h.color : default_color(m->user.id);
        m->user.connected = true;
        m->peer = c.peer;
        c.user = m->user.id;
        rebuild_users();

        w.you = m->user.id;
        w.permission = m->user.permission;
        w.token = m->token;
        w.session_name = options.session_name;
        w.seq = seq;
        w.last_change = m->last_change;
        if (w.full) w.scene = scene_text();
        w.users = users_view;
        send(c.peer, encode(w));
        if (!w.full) {
            for (const Commit& commit : history)
                if (commit.seq > h.last_seq) send(c.peer, encode(commit));
        }
        broadcast(encode_user(m->user), m->user.id);
        events.push_back({Event::Type::UserJoined, m->user.id, {}, {}, m->user.name});
        GAMUT_LOG_INFO("collab", "{} joined as {}{}", m->user.name, to_string(m->user.permission),
                       w.full ? "" : " (rejoined)");
    }

    void note_writers(const Commit& commit, const std::vector<Uuid>& deleted) {
        for (const Uuid& id : deleted) {
            writers.erase(id);
            entity_writer.erase(id);
        }
        (void)commit;
    }

    Commit record(Commit commit) {
        commit.seq = ++seq;
        for (auto& c : commit.conflicts)
            c.author = commit.author;
        history.push_back(commit);
        while (history.size() > std::max<std::size_t>(options.history, 1))
            history.pop_front();
        broadcast(encode(commit));
        for (const auto& c : commit.conflicts)
            if (c.author == kHostUser || c.other == kHostUser)
                events.push_back({Event::Type::Conflict, c.author, {}, c, c.message});
        return commit;
    }

    // Tracks who last changed which field, and names the overwritten user in conflicts.
    void attribute(const EntityEdit& edit, UserId author, std::vector<Conflict>& conflicts,
                   std::size_t first_conflict) {
        for (std::size_t i = first_conflict; i < conflicts.size(); ++i) {
            Conflict& c = conflicts[i];
            if (c.kind == ConflictKind::FieldOverwritten) {
                if (auto it = writers.find(c.entity); it != writers.end()) {
                    if (auto f = it->second.find(c.field); f != it->second.end()) c.other = f->second;
                }
            } else if (auto it = entity_writer.find(c.entity); it != entity_writer.end()) {
                c.other = it->second;
            }
        }
        // Overwriting one's own earlier edit is not a conflict.
        std::size_t keep = first_conflict;
        for (std::size_t i = first_conflict; i < conflicts.size(); ++i) {
            if (conflicts[i].other == author) continue;
            if (keep != i) conflicts[keep] = std::move(conflicts[i]);
            ++keep;
        }
        conflicts.resize(std::min(keep, conflicts.size()));
        entity_writer[edit.uuid] = author;
        if (!edit.after) return;
        // Fields the author changed.
        auto& fields = writers[edit.uuid];
        auto mark = [&](const std::string& key) { fields[key] = author; };
        const json::Value empty = json::Value::object();
        const json::Value& a = *edit.after;
        const json::Value& b = edit.before ? *edit.before : empty;
        for (const char* key : {"name", "parent"}) {
            const json::Value* va = a.find(key);
            const json::Value* vb = b.find(key);
            if ((va == nullptr) != (vb == nullptr) || (va && !(*va == *vb))) mark(key);
        }
        const json::Value& ca = a["components"];
        const json::Value& cb = b["components"];
        if (ca.is_object())
            for (const auto& [name, v] : ca.as_object()) {
                const json::Value* o = cb.is_object() ? cb.find(name) : nullptr;
                if (!o || !(*o == v)) mark("components." + name);
            }
        if (cb.is_object())
            for (const auto& [name, v] : cb.as_object())
                if (!ca.is_object() || !ca.find(name)) mark("components." + name);
    }

    // Merges a change onto the document. On failure the document is restored and the author's
    // edit is reported as invalid.
    Commit merge(const Change& change, UserId author) {
        Commit commit;
        commit.author = author;
        commit.change_id = change.id;
        commit.label = change.label;
        std::vector<Uuid> touched;
        std::unordered_set<Uuid, UuidHash> seen;
        auto touch = [&](const Uuid& id) {
            if (seen.insert(id).second) touched.push_back(id);
        };
        for (const auto& e : change.edits)
            touch(e.uuid);
        std::vector<Uuid> deleted;
        // Entities a deletion takes with it, so clients mirror the whole subtree.
        for (const auto& e : change.edits) {
            if (e.after) continue;
            if (const auto ent = doc->find(e.uuid); !ent.is_null()) {
                std::vector<Uuid> sub;
                collect_subtree(*doc, ent, sub);
                for (const Uuid& id : sub) {
                    touch(id);
                    deleted.push_back(id);
                }
            }
        }
        const std::vector<EntityState> before = capture(*doc, touched);
        std::unordered_map<Uuid, std::optional<json::Value>, UuidHash> current;
        for (const auto& s : before)
            current[s.uuid] = s.snapshot;
        std::vector<EntityState> target;
        target.reserve(change.edits.size());
        for (const auto& e : change.edits) {
            const std::size_t first = commit.conflicts.size();
            MergeOutcome out = merge_edit(current[e.uuid], e, commit.conflicts);
            attribute(e, author, commit.conflicts, first);
            if (out.changed) target.push_back({e.uuid, out.snapshot});
            current[e.uuid] = std::move(out.snapshot);
        }
        if (Status st = apply_states(*doc, target); !st) {
            // Put everything back as it was; the author's client reverts to these states.
            (void)apply_states(*doc, before);
            commit.conflicts.push_back({ConflictKind::Invalid,
                                        change.edits.empty() ? Uuid{} : change.edits.front().uuid,
                                        {},
                                        "Change '" + change.label + "' could not be applied: " + st.error().message});
        }
        commit.states = capture(*doc, touched);
        note_writers(commit, deleted);
        return commit;
    }

    void on_change(Connection& c, Change change) {
        Member* m = member(c.user);
        if (!m) return;
        if (change.id <= m->last_change) return; // a resend after reconnecting, already applied
        m->last_change = change.id;
        if (m->user.permission == Permission::Viewer) {
            std::vector<Uuid> ids;
            for (const auto& e : change.edits)
                ids.push_back(e.uuid);
            Revert r{change.id, "viewers cannot edit this session", capture(*doc, ids)};
            send(c.peer, encode(r));
            events.push_back({Event::Type::Refused, m->user.id, {}, {}, m->user.name + " tried to edit as a viewer"});
            return;
        }
        Commit commit = record(merge(change, m->user.id));
        events.push_back({Event::Type::RemoteCommit, m->user.id, commit, {}, commit.label});
    }

    void on_presence(Connection& c, const Presence& p) {
        Member* m = member(c.user);
        if (!m || m->user.presence == p) return;
        m->user.presence = p;
        m->presence_dirty = true;
        rebuild_users();
    }

    void on_set_permission(Connection& c, UserId target, Permission p) {
        Member* m = member(c.user);
        if (!m || m->user.permission != Permission::Owner) return;
        set_permission(target, p);
    }

    bool set_permission(UserId target, Permission p) {
        Member* t = member(target);
        if (!t || target == kHostUser) return false;
        if (t->user.permission == p) return true;
        t->user.permission = p;
        rebuild_users();
        broadcast(encode_user(t->user));
        events.push_back({Event::Type::UserChanged, target, {}, {}, t->user.name + " is now " + to_string(p)});
        return true;
    }

    void drop_connection(net::PeerId peer, std::string_view why) {
        const auto it = connections.find(peer);
        if (it == connections.end()) return;
        const UserId uid = it->second.user;
        connections.erase(it);
        Member* m = member(uid);
        if (!m || m->peer != peer) return;
        m->peer = 0;
        m->left_at = now;
        m->user.connected = false;
        rebuild_users();
        broadcast(encode_user_left(uid));
        events.push_back(
            {Event::Type::UserLeft, uid, {}, {}, m->user.name + (why.empty() ? "" : " (" + std::string(why) + ")")});
        GAMUT_LOG_INFO("collab", "{} left{}{}", m->user.name, why.empty() ? "" : ": ", why);
    }

    void handle(Connection& c, std::vector<std::uint8_t> payload) {
        if (c.user == kNoUser) {
            // Only a small Hello is accepted from a peer that has not joined.
            if (payload.size() > kMaxHelloBytes || payload.empty() ||
                payload[0] != static_cast<std::uint8_t>(Msg::Hello)) {
                refuse(c.peer, "expected a collaboration hello");
                return;
            }
            net::ByteReader r(payload);
            (void)r.u8();
            Hello h;
            if (!decode(r, h)) {
                refuse(c.peer, "malformed hello");
                return;
            }
            on_hello(c, h);
            return;
        }
        auto whole = c.reassembler.feed(std::move(payload));
        if (!whole) {
            const net::PeerId peer = c.peer;
            GAMUT_LOG_WARN("collab", "dropping a client that sent a bad message: {}", whole.error().message);
            transport->disconnect(peer);
            drop_connection(peer, "protocol error");
            return;
        }
        if (whole->empty()) return;
        net::ByteReader r(*whole);
        const auto type = static_cast<Msg>(r.u8());
        bool ok = true;
        switch (type) {
        case Msg::Change: {
            Change ch;
            ok = decode(r, ch);
            if (ok) on_change(c, std::move(ch));
            break;
        }
        case Msg::Presence: {
            (void)r.u16();
            Presence p;
            ok = read_presence(r, p) && r.done();
            if (ok) on_presence(c, p);
            break;
        }
        case Msg::SetPermission: {
            const UserId target = r.u16();
            const std::uint8_t p = r.u8();
            ok = r.done() && p <= static_cast<std::uint8_t>(Permission::Owner);
            if (ok) on_set_permission(c, target, static_cast<Permission>(p));
            break;
        }
        case Msg::Bye: {
            const net::PeerId peer = c.peer;
            transport->disconnect(peer);
            if (Member* m = member(c.user)) m->token = Uuid{}; // left on purpose: no rejoin
            drop_connection(peer, "left");
            return;
        }
        default:
            ok = false;
            break;
        }
        if (!ok) {
            const net::PeerId peer = c.peer;
            GAMUT_LOG_WARN("collab", "dropping a client that sent a malformed message (type {})",
                           static_cast<int>(type));
            transport->disconnect(peer);
            drop_connection(peer, "protocol error");
        }
    }

    void update(double t) {
        if (origin < 0.0) origin = t;
        now = std::max(now, t - origin);
        std::vector<net::TransportEvent> evs;
        transport->poll(now, evs);
        for (auto& ev : evs) {
            switch (ev.type) {
            case net::TransportEvent::Type::Connected:
                connections[ev.peer] = Connection{ev.peer, now, kNoUser, Reassembler{}};
                break;
            case net::TransportEvent::Type::Disconnected:
                drop_connection(ev.peer, ev.reason);
                break;
            case net::TransportEvent::Type::Received:
                if (auto it = connections.find(ev.peer); it != connections.end())
                    handle(it->second, std::move(ev.data));
                break;
            }
        }
        // Peers that never said hello.
        std::vector<net::PeerId> silent;
        for (const auto& [peer, c] : connections)
            if (c.user == kNoUser && now - c.connected_at > kHelloTimeout) silent.push_back(peer);
        for (const net::PeerId p : silent)
            refuse(p, "no hello received");
        if (now - last_presence >= options.presence_interval) {
            last_presence = now;
            for (auto& m : members) {
                if (!m.presence_dirty) continue;
                m.presence_dirty = false;
                broadcast(encode_presence(m.user.id, m.user.presence), m.user.id);
            }
        }
    }
};

Host::Host(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Host::~Host() {
    if (!impl_ || !impl_->transport) return;
    impl_->broadcast(encode_bye("the host ended the session"));
    std::vector<net::TransportEvent> ignored;
    impl_->transport->poll(impl_->now, ignored);
    for (const auto& m : impl_->members)
        if (m.peer != 0) impl_->transport->disconnect(m.peer);
    impl_->transport->poll(impl_->now, ignored);
}

Result<std::unique_ptr<Host>> Host::create(std::unique_ptr<net::Transport> transport, scene::Scene& document,
                                           HostOptions options) {
    if (!transport) return make_error(ErrorCode::InvalidArgument, "collaboration host needs a transport");
    if (options.max_users < 1) return make_error(ErrorCode::InvalidArgument, "max_users must be at least 1");
    auto impl = std::make_unique<Impl>();
    impl->transport = std::move(transport);
    impl->doc = &document;
    impl->options = std::move(options);
    Member self;
    self.user.id = kHostUser;
    self.user.name = impl->options.host_name.empty() ? "Host" : impl->options.host_name.substr(0, kMaxNameBytes);
    self.user.color = impl->options.host_color != 0 ? impl->options.host_color : default_color(kHostUser);
    self.user.permission = Permission::Owner;
    self.user.connected = true;
    impl->members.push_back(std::move(self));
    impl->rebuild_users();
    return std::unique_ptr<Host>(new Host(std::move(impl)));
}

void Host::update(double now) { impl_->update(now); }

Commit Host::submit_local(const Change& change) {
    Impl& s = *impl_;
    Commit commit;
    commit.author = kHostUser;
    commit.change_id = change.id;
    commit.label = change.label;
    std::vector<Uuid> ids;
    std::unordered_set<Uuid, UuidHash> seen;
    std::vector<Uuid> deleted;
    for (const auto& e : change.edits) {
        if (seen.insert(e.uuid).second) ids.push_back(e.uuid);
        std::vector<Conflict> ignored;
        s.attribute(e, kHostUser, ignored, 0);
        if (!e.after) deleted.push_back(e.uuid);
    }
    commit.states = capture(*s.doc, ids);
    s.note_writers(commit, deleted);
    return s.record(std::move(commit));
}

void Host::resync_all() {
    Impl& s = *impl_;
    ++s.seq;
    s.history.clear(); // older commits no longer lead to this document
    s.writers.clear();
    s.entity_writer.clear();
    s.broadcast(encode(Snapshot{s.seq, s.scene_text()}));
}

void Host::set_presence(const Presence& presence) {
    Member& self = impl_->members.front();
    if (self.user.presence == presence) return;
    self.user.presence = presence;
    self.presence_dirty = true;
    impl_->rebuild_users();
}

bool Host::set_permission(UserId user, Permission permission) { return impl_->set_permission(user, permission); }

bool Host::kick(UserId user, std::string_view reason) {
    Impl& s = *impl_;
    Member* m = s.member(user);
    if (!m || user == kHostUser) return false;
    m->token = Uuid{};
    if (m->peer != 0) {
        const net::PeerId peer = m->peer;
        s.send(peer, encode_refuse(reason));
        s.transport->disconnect(peer);
        s.drop_connection(peer, reason);
    }
    std::erase_if(s.members, [&](const Member& mm) { return mm.user.id == user; });
    s.rebuild_users();
    return true;
}

const std::vector<User>& Host::users() const noexcept { return impl_->users_view; }
std::uint64_t Host::sequence() const noexcept { return impl_->seq; }
const std::string& Host::session_name() const noexcept { return impl_->options.session_name; }

std::vector<Event> Host::take_events() {
    std::vector<Event> out;
    out.swap(impl_->events);
    return out;
}

} // namespace gamut::collab
