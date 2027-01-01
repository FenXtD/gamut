// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the Studio collaboration protocol (engine/collab, ADR-2607) under
// AddressSanitizer and UBSan (ADR-2616). A real session (a host and two clients on the in-memory
// network: joins, edits of the same and different fields, a delete, presence, a permission change,
// a scene big enough to be fragmented, a leave) is recorded once as the stream of transport
// events each side received. Each iteration mutates one recorded stream, both the records
// (dropped, duplicated, swapped, moved to another peer) and the bytes inside them, and replays it
// into a fresh Host or Client through a scripted transport, so every decoder, the fragment
// reassembler, the three-way merge and apply_states see what a hostile or corrupted peer could
// send. Invite codes are mutated too. Built and run by tools/fuzz/run.sh; usage:
// collab_fuzz <iterations per seed> <seed>, or collab_fuzz --replay <host|client|invite> <file>
// (tools/fuzz/fuzz_harness.hpp).
#include "gamut/collab/collab.hpp"
#include "gamut/collab/session.hpp"
#include "gamut/net/net.hpp"
#include "gamut/scene/scene.hpp"
#include "fuzz_harness.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace gamut;
using namespace gamut::collab;

namespace {

// ---- recorded streams -------------------------------------------------------------------------
// A stream is a sequence of records: [kind u8][peer u8][channel u8][size u32 LE][data]. Kind 0-2
// is a TransportEvent::Type; kind 3 ends one update() of the side being replayed.
enum : std::uint8_t { kConnected = 0, kDisconnected = 1, kReceived = 2, kTick = 3 };

struct Record {
    std::uint8_t kind{kTick};
    std::uint8_t peer{0};
    std::uint8_t channel{0};
    std::vector<std::uint8_t> data;
};

std::string serialize(const std::vector<Record>& records) {
    std::string s;
    for (const auto& r : records) {
        s.push_back(static_cast<char>(r.kind));
        s.push_back(static_cast<char>(r.peer));
        s.push_back(static_cast<char>(r.channel));
        const auto n = static_cast<std::uint32_t>(r.data.size());
        for (int i = 0; i < 4; ++i)
            s.push_back(static_cast<char>((n >> (8 * i)) & 0xFF));
        s.append(reinterpret_cast<const char*>(r.data.data()), r.data.size());
    }
    return s;
}

// Lenient: a truncated record ends the stream, an unknown kind is read as a tick.
std::vector<Record> parse(std::string_view s) {
    std::vector<Record> out;
    std::size_t at = 0;
    while (at + 7 <= s.size()) {
        Record r;
        r.kind = static_cast<std::uint8_t>(s[at]);
        r.peer = static_cast<std::uint8_t>(s[at + 1]);
        r.channel = static_cast<std::uint8_t>(s[at + 2]) & 1;
        std::uint32_t n = 0;
        for (int i = 0; i < 4; ++i)
            n |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(s[at + 3 + i])) << (8 * i);
        at += 7;
        if (n > s.size() - at) break;
        r.data.assign(s.begin() + static_cast<std::ptrdiff_t>(at), s.begin() + static_cast<std::ptrdiff_t>(at + n));
        at += n;
        if (r.kind > kTick) r.kind = kTick;
        out.push_back(std::move(r));
    }
    return out;
}

// Wraps a transport and records every event it delivers (the seed session).
class RecordingTransport final : public net::Transport {
  public:
    RecordingTransport(std::unique_ptr<net::Transport> inner, std::vector<Record>& log)
        : inner_(std::move(inner)), log_(log) {}
    Result<net::PeerId> connect(std::string_view host, std::uint16_t port) override {
        return inner_->connect(host, port);
    }
    void send(net::PeerId peer, net::Channel channel, std::span<const std::uint8_t> data) override {
        inner_->send(peer, channel, data);
    }
    void disconnect(net::PeerId peer) override { inner_->disconnect(peer); }
    void poll(double now, std::vector<net::TransportEvent>& out) override {
        const std::size_t first = out.size();
        inner_->poll(now, out);
        for (std::size_t i = first; i < out.size(); ++i) {
            const auto& e = out[i];
            log_.push_back({static_cast<std::uint8_t>(e.type), static_cast<std::uint8_t>(e.peer),
                            static_cast<std::uint8_t>(e.channel), e.data});
        }
        log_.push_back({kTick, 0, 0, {}});
    }
    net::PeerStats stats(net::PeerId peer) const override { return inner_->stats(peer); }
    std::string_view name() const override { return "recording"; }
    std::size_t max_payload() const override { return inner_->max_payload(); }

  private:
    std::unique_ptr<net::Transport> inner_;
    std::vector<Record>& log_;
};

// Plays a stream back: each poll() delivers the records up to the next tick. Sends are counted
// and dropped.
class ScriptedTransport final : public net::Transport {
  public:
    explicit ScriptedTransport(std::vector<Record> records, net::PeerId connect_peer)
        : records_(std::move(records)), connect_peer_(connect_peer) {}
    Result<net::PeerId> connect(std::string_view, std::uint16_t) override { return connect_peer_; }
    void send(net::PeerId, net::Channel, std::span<const std::uint8_t> data) override { bytes_sent += data.size(); }
    void disconnect(net::PeerId) override {}
    void poll(double, std::vector<net::TransportEvent>& out) override {
        while (at_ < records_.size()) {
            Record& r = records_[at_++];
            if (r.kind == kTick) return;
            net::TransportEvent e;
            e.type = static_cast<net::TransportEvent::Type>(r.kind);
            e.peer = r.peer;
            e.channel = static_cast<net::Channel>(r.channel);
            e.data = std::move(r.data);
            out.push_back(std::move(e));
        }
    }
    net::PeerStats stats(net::PeerId) const override { return {}; }
    std::string_view name() const override { return "scripted"; }
    // Small, like UDP, so large messages of the seed session arrive as fragments.
    std::size_t max_payload() const override { return 1200; }
    [[nodiscard]] bool done() const noexcept { return at_ >= records_.size(); }
    std::size_t bytes_sent{0};

  private:
    std::vector<Record> records_;
    std::size_t at_{0};
    net::PeerId connect_peer_;
};

// ---- the seed session -------------------------------------------------------------------------

Uuid fixed_uuid(int n) {
    char text[40];
    std::snprintf(text, sizeof text, "00000000-0000-4000-8000-%012d", n);
    Uuid id;
    if (!Uuid::parse(text, id)) std::abort();
    return id;
}

json::Value entity(const Uuid& id, const char* name, double hp, const Uuid* parent = nullptr) {
    json::Value health = json::Value::object();
    health.set("hp", hp);
    json::Value comps = json::Value::object();
    comps.set("TestHealth", health);
    comps.set("Transform", json::Value::object());
    json::Value e = json::Value::object();
    e.set("uuid", id.to_string());
    e.set("name", name);
    if (parent) e.set("parent", parent->to_string());
    e.set("components", comps);
    return e;
}

// The scene both sides start from: a parent with a child and enough filler entities that the
// Welcome snapshot exceeds the scripted transport's payload limit.
void fill_scene(scene::Scene& s) {
    const Uuid root = fixed_uuid(1);
    (void)s.restore_entity(entity(root, "Root", 10));
    (void)s.restore_entity(entity(fixed_uuid(2), "Child", 5, &root));
    for (int i = 0; i < 40; ++i)
        (void)s.restore_entity(entity(fixed_uuid(100 + i), "Filler entity with a longish name", i));
}

Change edit_hp(const scene::Scene& s, const Uuid& id, double hp, std::uint64_t change_id) {
    EntityEdit e;
    e.uuid = id;
    e.before = capture(s, {id}).front().snapshot;
    if (!e.before) std::abort();
    json::Value after = *e.before;
    json::Value comps = after["components"];
    json::Value h = comps["TestHealth"];
    h.set("hp", hp);
    comps.set("TestHealth", h);
    after.set("components", comps);
    e.after = after;
    return Change{change_id, "Set hp", {e}};
}

bool local_edit(scene::Scene& s, Client& c, Change change) {
    std::vector<EntityState> after;
    for (const auto& e : change.edits)
        after.push_back({e.uuid, e.after});
    if (!apply_states(s, after)) return false;
    return c.submit(std::move(change));
}

struct Streams {
    std::vector<Record> host;   // what the host received
    std::vector<Record> client; // what the first client received
    net::PeerId client_peer{1}; // the peer id the first client's connect() returned
};

Streams record_session() {
    Streams out;
    net::MemoryNetwork network;
    scene::Scene host_doc;
    fill_scene(host_doc);
    HostOptions ho;
    ho.editor_password = "pw";
    auto listen = network.listen(4200);
    if (!listen) std::abort();
    auto host = Host::create(std::make_unique<RecordingTransport>(std::move(listen).value(), out.host), host_doc, ho);
    if (!host) std::abort();
    scene::Scene doc_a, doc_b;
    ClientOptions ca;
    ca.name = "Ana";
    ca.password = "pw";
    ClientOptions cb;
    cb.name = "Ben";
    cb.password = "pw";
    auto a =
        Client::create(std::make_unique<RecordingTransport>(network.endpoint(), out.client), "memory", 4200, doc_a, ca);
    auto b = Client::create(network.endpoint(), "memory", 4200, doc_b, cb);
    if (!a || !b) std::abort();
    double now = 0;
    const auto step = [&](int n) {
        for (int i = 0; i < n; ++i) {
            now += 0.05;
            (*host)->update(now);
            (*a)->update(now);
            (*b)->update(now);
            (void)(*host)->take_events();
            (void)(*a)->take_events();
            (void)(*b)->take_events();
        }
    };
    step(10);
    if ((*a)->state() != Client::State::Live || (*b)->state() != Client::State::Live) std::abort();
    const Uuid root = fixed_uuid(1), child = fixed_uuid(2);
    // Two people change the same field (a conflict), another field, and the host edits too.
    (void)local_edit(doc_a, **a, edit_hp(doc_a, root, 20, (*a)->next_change_id()));
    (void)local_edit(doc_b, **b, edit_hp(doc_b, root, 30, (*b)->next_change_id()));
    {
        Change hc = edit_hp(host_doc, fixed_uuid(100), 99, 0);
        std::vector<EntityState> after{{hc.edits[0].uuid, hc.edits[0].after}};
        if (!apply_states(host_doc, after)) std::abort();
        (void)(*host)->submit_local(hc);
    }
    step(4);
    // Ben deletes the child while Ana edits it.
    (void)local_edit(doc_a, **a, edit_hp(doc_a, child, 1, (*a)->next_change_id()));
    {
        EntityEdit del;
        del.uuid = child;
        del.before = capture(doc_b, {child}).front().snapshot;
        (void)local_edit(doc_b, **b, Change{(*b)->next_change_id(), "Delete", {del}});
    }
    Presence p;
    p.scene = "scenes/main.vscene";
    p.selection = {root, child};
    p.has_camera = true;
    p.activity = "Moving Root";
    (*a)->set_presence(p);
    (*b)->set_presence(p);
    step(6);
    // The host makes Ben a viewer; Ben's next edit is refused; the host reloads everyone.
    UserId ben = kNoUser;
    for (const auto& u : (*host)->users())
        if (u.name == "Ben") ben = u.id;
    (void)(*host)->set_permission(ben, Permission::Viewer);
    step(3);
    (void)local_edit(doc_b, **b, edit_hp(doc_b, root, 7, (*b)->next_change_id()));
    step(3);
    (*host)->resync_all();
    step(4);
    (*b)->leave();
    step(4);
    (*a)->leave();
    step(4);
    return out;
}

// ---- mutation ---------------------------------------------------------------------------------

std::vector<Record> mutate(const std::vector<Record>& seed, std::mt19937& rng) {
    std::vector<Record> r = seed;
    if (r.empty()) return r;
    for (int m = 0, n = 1 + static_cast<int>(rng() % 4); m < n; ++m) {
        const std::size_t i = rng() % r.size();
        switch (rng() % 10) {
        case 0:
            r.erase(r.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        case 1:
            r.insert(r.begin() + static_cast<std::ptrdiff_t>(i), r[rng() % r.size()]);
            break;
        case 2:
            std::swap(r[i], r[rng() % r.size()]);
            break;
        case 3:
            r[i].peer = static_cast<std::uint8_t>(rng() % 4);
            break;
        case 4:
            r[i].kind = static_cast<std::uint8_t>(rng() % 4);
            break;
        default: {
            auto& d = r[i].data;
            if (d.empty()) {
                d.push_back(static_cast<std::uint8_t>(rng()));
                break;
            }
            for (int k = 0, f = 1 + static_cast<int>(rng() % 6); k < f; ++k) {
                const std::size_t at = rng() % d.size();
                switch (rng() % 6) {
                case 0:
                    d[at] = static_cast<std::uint8_t>(rng());
                    break;
                case 1:
                    d[at] ^= static_cast<std::uint8_t>(1u << (rng() % 8));
                    break;
                case 2:
                    d.insert(d.begin() + static_cast<std::ptrdiff_t>(at), static_cast<std::uint8_t>(rng()));
                    break;
                case 3:
                    d.erase(d.begin() + static_cast<std::ptrdiff_t>(at));
                    break;
                case 4:
                    d.resize(at);
                    break; // truncate
                default: { // a length or count field set to something huge or zero
                    static const std::uint8_t big[] = {0xFF, 0xFF, 0xFF, 0x7F, 0x00, 0x00, 0x00, 0x00};
                    const std::size_t len = 1 + rng() % 4;
                    for (std::size_t b = 0; b < len && at + b < d.size(); ++b)
                        d[at + b] = big[(rng() % 2) * 4 + b];
                    break;
                }
                }
                if (d.empty()) break;
            }
        }
        }
        if (r.empty()) break;
    }
    return r;
}

// ---- targets ----------------------------------------------------------------------------------

std::size_t g_commits = 0, g_conflicts = 0, g_live = 0;

void count(const std::vector<Event>& events) {
    for (const auto& e : events) {
        if (e.commit) ++g_commits;
        if (e.conflict) ++g_conflicts;
    }
}

void run_host(std::string_view input) {
    scene::Scene doc;
    fill_scene(doc);
    HostOptions ho;
    ho.editor_password = "pw";
    ho.history = 8; // reconnects past the history take the whole-scene path
    auto transport = std::make_unique<ScriptedTransport>(parse(input), 0);
    ScriptedTransport* script = transport.get();
    auto host = Host::create(std::move(transport), doc, ho);
    if (!host) std::abort();
    double now = 0;
    for (int i = 0; i < 4096 && !script->done(); ++i) {
        now += 0.05;
        (*host)->update(now);
        count((*host)->take_events());
    }
    // The document stays a valid scene whatever was merged into it.
    const json::Value saved = doc.save();
    scene::Scene reloaded;
    if (!reloaded.load(saved)) {
        std::fputs("collab_fuzz: the host document no longer loads\n", stderr);
        std::abort();
    }
}

void run_client(std::string_view input, net::PeerId peer) {
    scene::Scene doc;
    fill_scene(doc);
    ClientOptions co;
    co.name = "Ana";
    co.password = "pw";
    co.max_reconnects = 2;
    auto transport = std::make_unique<ScriptedTransport>(parse(input), peer);
    ScriptedTransport* script = transport.get();
    auto client = Client::create(std::move(transport), "memory", 4200, doc, co);
    if (!client) std::abort();
    double now = 0;
    bool edited = false;
    for (int i = 0; i < 4096 && !script->done(); ++i) {
        now += 0.05;
        (*client)->update(now);
        count((*client)->take_events());
        if ((*client)->state() == Client::State::Live) {
            ++g_live;
            // An unconfirmed local edit makes incoming commits take the rebase path.
            if (!edited && doc.find(fixed_uuid(1)).is_null() == false) {
                edited = true;
                (void)local_edit(doc, **client, edit_hp(doc, fixed_uuid(1), 42, (*client)->next_change_id()));
            }
        }
    }
    (void)(*client)->users();
    const json::Value saved = doc.save();
    scene::Scene reloaded;
    if (!reloaded.load(saved)) {
        std::fputs("collab_fuzz: the client document no longer loads\n", stderr);
        std::abort();
    }
}

void run_invite(std::string_view text) {
    auto invite = parse_invite(text);
    if (!invite) return;
    // What parses formats back to something that parses to the same invite.
    auto again = parse_invite(format_invite(*invite));
    if (!again || !(*again == *invite)) {
        std::fputs("collab_fuzz: an invite does not survive format_invite\n", stderr);
        std::abort();
    }
}

} // namespace

int main(int argc, char** argv) {
    fuzz::Harness h("collab_fuzz", argc, argv);
    const Streams streams = record_session();
    if (h.replaying()) {
        const std::string_view target = argv[2];
        if (target == "host")
            run_host(h.replay_data());
        else if (target == "client")
            run_client(h.replay_data(), streams.client_peer);
        else if (target == "invite")
            run_invite(h.replay_data());
        else {
            std::fprintf(stderr, "collab_fuzz: unknown target %s (host, client, invite)\n", argv[2]);
            return 2;
        }
        std::puts("ok");
        return 0;
    }
    std::mt19937 rng(static_cast<unsigned>(h.seed()));
    // The unmutated streams replay cleanly first: the harness really reaches a live session.
    run_host(serialize(streams.host));
    const std::size_t host_commits = g_commits;
    run_client(serialize(streams.client), streams.client_peer);
    if (host_commits == 0 || g_live == 0) {
        std::fprintf(stderr,
                     "collab_fuzz: the recorded session did not replay (%zu host commits, %zu live client updates)\n",
                     host_commits, g_live);
        return 1;
    }
    // A third of the iterations each; the streams cost far more per run than an invite.
    const long n = h.iterations();
    for (long k = 0; k < n / 3 && !h.time_up(); ++k) {
        const std::string s = serialize(mutate(streams.host, rng));
        h.input("host", s);
        run_host(s);
    }
    for (long k = 0; k < n / 3 && !h.time_up(); ++k) {
        const std::string s = serialize(mutate(streams.client, rng));
        h.input("client", s);
        run_client(s, streams.client_peer);
    }
    Invite base;
    base.host = "192.168.1.20";
    base.port = 27970;
    for (std::size_t i = 0; i < base.server_key.size(); ++i)
        base.server_key[i] = static_cast<std::uint8_t>(i * 7 + 1);
    base.password = "correct-horse";
    std::string v6 = format_invite(base);
    v6.replace(v6.find("192.168.1.20"), 12, "[::1]");
    const std::string invites[] = {format_invite(base), "  \"" + format_invite(base) + "/\"  ", v6};
    const char* toks[] = {"/", ":", "[", "]", "%", "gamut://", "collab", "99999", "-1", " ", "\"", "0"};
    for (const auto& seed : invites)
        for (long k = 0; k < n / 9 && !h.time_up(); ++k) {
            std::string s = seed;
            for (int f = 0, m = 1 + static_cast<int>(rng() % 5); f < m; ++f) {
                const std::size_t at = rng() % s.size();
                switch (rng() % 3) {
                case 0:
                    s[at] = static_cast<char>(rng());
                    break;
                case 1:
                    s.insert(at, toks[rng() % 12]);
                    break;
                default:
                    s.erase(at, 1 + rng() % 4);
                    break;
                }
                if (s.empty()) s = "g";
            }
            h.input("invite", s);
            run_invite(s);
        }
    std::printf("collab_fuzz: %zu commits, %zu conflicts, %zu live client updates\n", g_commits, g_conflicts, g_live);
    std::puts("ok");
}
