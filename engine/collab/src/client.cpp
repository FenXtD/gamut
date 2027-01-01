// SPDX-License-Identifier: Apache-2.0
// Collaboration client (ADR-2607): mirrors the host's scene, applies its own edits at once and
// rebases them onto other people's commits until the host confirms them.
#include "protocol.hpp"

#include "gamut/core/log.hpp"

#include <algorithm>
#include <unordered_set>

namespace gamut::collab {

using namespace detail;

struct Client::Impl {
    std::unique_ptr<net::Transport> transport;
    std::string host;
    std::uint16_t port{0};
    scene::Scene* doc{nullptr};
    ClientOptions options;

    State state{State::Connecting};
    UserId id{kNoUser};
    Permission permission{Permission::Viewer};
    Uuid token;
    std::string session_name;
    std::string last_error;
    std::vector<User> users;
    std::uint64_t seq{0};
    std::deque<Change> pending;
    std::uint64_t next_change{1};
    std::vector<Event> events;

    net::PeerId peer{0};
    bool connected{false}; // the transport reported Connected for `peer`
    bool joined_once{false};
    Reassembler reassembler;
    double now{0.0};
    // The first update's time is this object's time zero, so callers can pass any clock (seconds
    // since boot, since the program started, ...): work done before it, such as the join's
    // connect, is stamped 0 and must not look seconds old.
    double origin{-1.0};
    double connect_started{0.0};
    double next_retry{0.0};
    int retries{0};

    Presence presence;
    bool presence_dirty{false};
    double last_presence{-1e9};

    void send(const std::vector<std::uint8_t>& msg) {
        if (peer != 0 && connected) send_message(*transport, peer, msg);
    }

    void close(std::string reason) {
        if (state == State::Closed) return;
        state = State::Closed;
        last_error = reason;
        if (peer != 0) transport->disconnect(peer);
        peer = 0;
        connected = false;
        events.push_back({Event::Type::Closed, id, {}, {}, std::move(reason)});
    }

    void start_connect() {
        reassembler = Reassembler{};
        connected = false;
        connect_started = now;
        auto p = transport->connect(host, port);
        if (!p) {
            lost("cannot connect: " + p.error().message);
            return;
        }
        peer = *p;
    }

    void lost(std::string reason) {
        if (state == State::Closed) return;
        if (peer != 0) transport->disconnect(peer);
        peer = 0;
        connected = false;
        if (!joined_once) {
            close(reason.empty() ? std::string("could not join the session") : std::move(reason));
            return;
        }
        if (retries >= options.max_reconnects) {
            close("lost the connection to the host" + (reason.empty() ? std::string() : ": " + reason));
            return;
        }
        if (state == State::Live) events.push_back({Event::Type::Disconnected, id, {}, {}, reason});
        state = State::Reconnecting;
        ++retries;
        next_retry = now + options.retry_interval;
        GAMUT_LOG_INFO("collab", "connection lost ({}); reconnect attempt {} of {}", reason, retries,
                       options.max_reconnects);
    }

    // Re-applies unconfirmed local edits of the given entities (all when `only` is null) on top of
    // the document, as the host will when it merges them.
    void rebase(const std::unordered_set<Uuid, UuidHash>* only) {
        for (const Change& change : pending) {
            for (const EntityEdit& e : change.edits) {
                if (only && !only->contains(e.uuid)) continue;
                std::vector<Conflict> ignored;
                const auto current = capture(*doc, {e.uuid});
                MergeOutcome out = merge_edit(current.front().snapshot, e, ignored);
                if (!out.changed) continue;
                if (Status st = apply_states(*doc, {{e.uuid, std::move(out.snapshot)}}); !st)
                    GAMUT_LOG_WARN("collab", "could not re-apply a local edit of {}: {}", e.uuid.to_string(),
                                   st.error().message);
            }
        }
    }

    bool load_scene(const std::string& text) {
        auto parsed = json::parse(text);
        if (!parsed) {
            close("the host sent a scene that does not parse: " + parsed.error().message);
            return false;
        }
        if (Status st = doc->load(*parsed); !st) {
            close("the host's scene could not be loaded: " + st.error().message);
            return false;
        }
        return true;
    }

    void send_pending(std::uint64_t after) {
        for (const Change& c : pending)
            if (c.id > after) send(encode(c));
    }

    void upsert_user(const User& u) {
        auto it = std::find_if(users.begin(), users.end(), [&](const User& x) { return x.id == u.id; });
        if (it == users.end()) {
            users.push_back(u);
            events.push_back({Event::Type::UserJoined, u.id, {}, {}, u.name});
        } else {
            const bool perm_changed = it->permission != u.permission;
            const bool rejoined = !it->connected && u.connected;
            *it = u;
            if (perm_changed)
                events.push_back(
                    {Event::Type::UserChanged, u.id, {}, {}, u.name + " is now " + to_string(u.permission)});
            if (rejoined) events.push_back({Event::Type::UserJoined, u.id, {}, {}, u.name});
        }
        if (u.id == id) permission = u.permission;
    }

    void on_welcome(Welcome& w) {
        id = w.you;
        permission = w.permission;
        token = w.token;
        session_name = w.session_name;
        users = std::move(w.users);
        const bool first = !joined_once;
        // Changes the host already merged before the connection dropped.
        if (w.full) {
            if (!load_scene(w.scene)) return;
            while (!pending.empty() && pending.front().id <= w.last_change)
                pending.pop_front();
            rebase(nullptr);
            seq = w.seq;
        }
        joined_once = true;
        retries = 0;
        state = State::Live;
        send_pending(w.last_change);
        presence_dirty = true;
        if (w.full)
            events.push_back(
                {Event::Type::Synced, id, {}, {}, first ? "joined " + session_name : "reloaded the scene"});
        else
            events.push_back({Event::Type::Reconnected, id, {}, {}, "back in " + session_name});
        GAMUT_LOG_INFO("collab", "{} session '{}' as user {} ({})", first ? "joined" : "rejoined", session_name, id,
                       to_string(permission));
    }

    void on_commit(Commit& commit) {
        if (commit.seq <= seq) return; // already applied (catch-up overlap)
        const bool mine = commit.author == id && !pending.empty() && pending.front().id == commit.change_id;
        if (mine) pending.pop_front();
        if (Status st = apply_states(*doc, commit.states); !st)
            GAMUT_LOG_WARN("collab", "could not apply commit {}: {}", commit.seq, st.error().message);
        std::unordered_set<Uuid, UuidHash> touched;
        for (const auto& s : commit.states)
            touched.insert(s.uuid);
        rebase(&touched);
        seq = commit.seq;
        for (const Conflict& c : commit.conflicts)
            if (c.author == id || c.other == id) events.push_back({Event::Type::Conflict, c.author, {}, c, c.message});
        if (commit.author == id) {
            if (mine) events.push_back({Event::Type::Confirmed, id, std::move(commit), {}, {}});
        } else {
            events.push_back({Event::Type::RemoteCommit, commit.author, std::move(commit), {}, {}});
        }
    }

    void on_revert(Revert& r) {
        auto it = std::find_if(pending.begin(), pending.end(), [&](const Change& c) { return c.id == r.change_id; });
        if (it != pending.end()) pending.erase(it);
        (void)apply_states(*doc, r.states);
        std::unordered_set<Uuid, UuidHash> touched;
        for (const auto& s : r.states)
            touched.insert(s.uuid);
        rebase(&touched);
        Conflict c{ConflictKind::Invalid,
                   r.states.empty() ? Uuid{} : r.states.front().uuid,
                   {},
                   "Edit undone: " + r.reason,
                   id,
                   kNoUser};
        events.push_back({Event::Type::Conflict, id, {}, c, c.message});
    }

    void handle(std::vector<std::uint8_t> payload) {
        auto whole = reassembler.feed(std::move(payload));
        if (!whole) {
            lost("bad message from the host: " + whole.error().message);
            return;
        }
        if (whole->empty()) return;
        net::ByteReader r(*whole);
        const auto type = static_cast<Msg>(r.u8());
        bool ok = true;
        switch (type) {
        case Msg::Welcome: {
            Welcome w;
            ok = decode(r, w);
            if (ok) on_welcome(w);
            break;
        }
        case Msg::Commit: {
            Commit c;
            ok = decode(r, c) && state == State::Live;
            if (ok) on_commit(c);
            break;
        }
        case Msg::Snapshot: {
            Snapshot s;
            ok = decode(r, s) && state == State::Live;
            if (ok && load_scene(s.scene)) {
                rebase(nullptr);
                seq = s.seq;
                events.push_back({Event::Type::Synced, id, {}, {}, "the host reloaded the scene"});
            }
            break;
        }
        case Msg::Revert: {
            Revert rv;
            ok = decode(r, rv);
            if (ok) on_revert(rv);
            break;
        }
        case Msg::UserInfo: {
            User u;
            ok = read_user(r, u) && r.done();
            if (ok) upsert_user(u);
            break;
        }
        case Msg::UserLeft: {
            const UserId who = r.u16();
            ok = r.done();
            for (auto& u : users)
                if (ok && u.id == who && u.connected) {
                    u.connected = false;
                    events.push_back({Event::Type::UserLeft, who, {}, {}, u.name});
                }
            break;
        }
        case Msg::Presence: {
            const UserId who = r.u16();
            Presence p;
            ok = read_presence(r, p) && r.done();
            if (ok)
                for (auto& u : users)
                    if (u.id == who) {
                        u.presence = std::move(p);
                        break; // user ids are unique
                    }
            break;
        }
        case Msg::Refuse:
        case Msg::Bye: {
            std::string reason;
            (void)decode_string(r, reason, 512); // a malformed reason still closes
            close(reason.empty() ? std::string("the host closed the connection") : reason);
            return;
        }
        default:
            ok = false;
            break;
        }
        if (!ok) lost("malformed message from the host");
    }

    void update(double t) {
        if (origin < 0.0) origin = t;
        now = std::max(now, t - origin);
        if (state == State::Closed) {
            std::vector<net::TransportEvent> ignored;
            transport->poll(now, ignored);
            return;
        }
        if (state == State::Reconnecting && peer == 0 && now >= next_retry) start_connect();
        std::vector<net::TransportEvent> evs;
        transport->poll(now, evs);
        for (auto& ev : evs) {
            if (state == State::Closed) break;
            if (ev.peer != peer || peer == 0) continue;
            switch (ev.type) {
            case net::TransportEvent::Type::Connected: {
                connected = true;
                Hello h;
                h.name = options.name;
                h.color = options.color;
                h.password = options.password;
                h.token = token;
                h.last_seq = seq;
                send(encode(h));
                break;
            }
            case net::TransportEvent::Type::Disconnected:
                lost(ev.reason);
                break;
            case net::TransportEvent::Type::Received:
                handle(std::move(ev.data));
                break;
            }
        }
        if ((state == State::Connecting || state == State::Reconnecting) && peer != 0 &&
            now - connect_started > options.connect_timeout)
            lost("the host did not answer");
        if (state == State::Live && presence_dirty && now - last_presence >= 0.1) {
            presence_dirty = false;
            last_presence = now;
            send(encode_presence(id, presence));
        }
    }
};

Client::Client(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Client::~Client() {
    if (impl_ && impl_->state != State::Closed) leave();
}

Result<std::unique_ptr<Client>> Client::create(std::unique_ptr<net::Transport> transport, std::string host,
                                               std::uint16_t port, scene::Scene& document, ClientOptions options) {
    if (!transport) return make_error(ErrorCode::InvalidArgument, "collaboration client needs a transport");
    auto impl = std::make_unique<Impl>();
    impl->transport = std::move(transport);
    impl->host = std::move(host);
    impl->port = port;
    impl->doc = &document;
    impl->options = std::move(options);
    auto p = impl->transport->connect(impl->host, impl->port);
    if (!p) return std::move(p).error();
    impl->peer = *p;
    return std::unique_ptr<Client>(new Client(std::move(impl)));
}

void Client::update(double now) { impl_->update(now); }

bool Client::submit(Change change) {
    Impl& s = *impl_;
    if (s.state == State::Closed || !s.joined_once || s.permission == Permission::Viewer) return false;
    if (change.edits.empty()) return true;
    if (change.id == 0) change.id = s.next_change;
    if (change.id < s.next_change) return false;
    s.next_change = change.id + 1;
    s.pending.push_back(std::move(change));
    if (s.state == State::Live) s.send(encode(s.pending.back()));
    return true;
}

std::uint64_t Client::next_change_id() const noexcept { return impl_->next_change; }

void Client::set_presence(const Presence& presence) {
    if (impl_->presence == presence) return;
    impl_->presence = presence;
    impl_->presence_dirty = true;
}

bool Client::request_permission(UserId user, Permission permission) {
    if (impl_->state != State::Live || impl_->permission != Permission::Owner) return false;
    impl_->send(encode_set_permission(user, permission));
    return true;
}

void Client::leave() {
    Impl& s = *impl_;
    if (s.state == State::Closed) return;
    s.send(encode_bye("left"));
    std::vector<net::TransportEvent> ignored;
    s.transport->poll(s.now, ignored);
    s.close("left the session");
}

Client::State Client::state() const noexcept { return impl_->state; }
UserId Client::id() const noexcept { return impl_->id; }
Permission Client::permission() const noexcept { return impl_->permission; }
const std::vector<User>& Client::users() const noexcept { return impl_->users; }
std::uint64_t Client::sequence() const noexcept { return impl_->seq; }
std::size_t Client::pending_changes() const noexcept { return impl_->pending.size(); }
const std::string& Client::session_name() const noexcept { return impl_->session_name; }
const std::string& Client::last_error() const noexcept { return impl_->last_error; }

std::vector<Event> Client::take_events() {
    std::vector<Event> out;
    out.swap(impl_->events);
    return out;
}

} // namespace gamut::collab
