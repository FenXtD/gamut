// SPDX-License-Identifier: Apache-2.0
// Studio collaboration sessions (ADR-2607): merging, convergence, presence, permissions,
// reconnects, large scenes and hostile input.
#include "doctest.h"
#include "gamut/collab/collab.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <chrono>
#include <ostream>
#include <random>
#include <thread>

using namespace gamut;
using namespace gamut::collab;
using json::Value;

namespace {

// An entity snapshot with two unregistered components (kept verbatim by the scene).
Value entity(const Uuid& id, const char* name, double hp, double speed) {
    Value comps = Value::object();
    Value health = Value::object();
    health.set("hp", hp);
    Value mover = Value::object();
    mover.set("speed", speed);
    comps.set("TestHealth", health);
    comps.set("TestMover", mover);
    // Loading a whole scene gives every entity a Transform; Studio's entities always have one.
    comps.set("Transform", Value::object());
    Value e = Value::object();
    e.set("uuid", id.to_string());
    e.set("name", name);
    e.set("components", comps);
    return e;
}

double field(const scene::Scene& s, const Uuid& id, const char* comp, const char* key) {
    const auto e = s.find(id);
    REQUIRE_FALSE(e.is_null());
    return s.save_entity(e)["components"][comp][key].as_number(-1);
}

// Builds the change Studio would record for setting one field of a component.
Change edit_field(const scene::Scene& s, const Uuid& id, const char* comp, const char* key, double value) {
    EntityEdit e;
    e.uuid = id;
    e.before = capture(s, {id}).front().snapshot;
    Value after = *e.before;
    Value comps = after["components"];
    Value c = comps[comp];
    c.set(key, value);
    comps.set(comp, c);
    after.set("components", comps);
    e.after = after;
    return Change{0, std::string("Set ") + comp + "." + key, {e}};
}

// Applies a change locally (as Studio's undo stack already did) and submits it.
bool local_edit(scene::Scene& s, Client& c, Change change) {
    std::vector<EntityState> after;
    for (const auto& e : change.edits)
        after.push_back({e.uuid, e.after});
    REQUIRE(apply_states(s, after));
    return c.submit(std::move(change));
}

struct Session {
    net::MemoryNetwork network;
    scene::Scene host_doc;
    std::unique_ptr<Host> host;
    std::vector<std::unique_ptr<scene::Scene>> docs;
    std::vector<std::unique_ptr<Client>> clients;
    double now{0};
    Uuid crate = Uuid::generate();

    explicit Session(HostOptions options = {}, std::uint16_t port = 4100) {
        REQUIRE(host_doc.restore_entity(entity(crate, "Crate", 10, 1)));
        auto h = Host::create(std::move(network.listen(port)).value(), host_doc, std::move(options));
        REQUIRE(h);
        host = std::move(h).value();
        port_ = port;
    }

    Client& join(const std::string& name, const std::string& password = {}) {
        docs.push_back(std::make_unique<scene::Scene>());
        ClientOptions o;
        o.name = name;
        o.password = password;
        auto c = Client::create(network.endpoint(), "memory", port_, *docs.back(), o);
        REQUIRE(c);
        clients.push_back(std::move(c).value());
        pump();
        return *clients.back();
    }

    void pump(int steps = 8) {
        for (int i = 0; i < steps; ++i) {
            now += 0.05;
            host->update(now);
            for (auto& c : clients)
                c->update(now);
        }
    }

    std::uint16_t port_{0};
};

bool same_scene(const scene::Scene& a, const scene::Scene& b) {
    Value da = a.save();
    Value db = b.save();
    da.set("name", "");
    db.set("name", "");
    return da == db;
}

// A transport whose connection the test can cut, as a network outage would.
class CuttableTransport final : public net::Transport {
  public:
    explicit CuttableTransport(std::unique_ptr<net::Transport> inner, bool* down)
        : inner_(std::move(inner)), down_(down) {}
    Result<net::PeerId> connect(std::string_view host, std::uint16_t port) override {
        if (*down_) return make_error(ErrorCode::NetworkError, "network down");
        auto p = inner_->connect(host, port);
        if (p) peer_ = *p;
        return p;
    }
    void send(net::PeerId peer, net::Channel ch, std::span<const std::uint8_t> data) override {
        if (!*down_) inner_->send(peer, ch, data);
    }
    void disconnect(net::PeerId peer) override { inner_->disconnect(peer); }
    void poll(double now, std::vector<net::TransportEvent>& out) override {
        if (*down_ && peer_ != 0) {
            inner_->disconnect(peer_);
            out.push_back({net::TransportEvent::Type::Disconnected, peer_, net::Channel::Reliable, {}, "cable pulled"});
            peer_ = 0;
        }
        std::vector<net::TransportEvent> in;
        inner_->poll(now, in);
        for (auto& e : in)
            if (!*down_) out.push_back(std::move(e));
    }
    net::PeerStats stats(net::PeerId p) const override { return inner_->stats(p); }
    std::string_view name() const override { return "cuttable"; }
    std::size_t max_payload() const override { return inner_->max_payload(); }

  private:
    std::unique_ptr<net::Transport> inner_;
    bool* down_;
    net::PeerId peer_{0};
};

} // namespace

TEST_CASE("collab merge: edits of different components of one entity both survive") {
    const Uuid id = Uuid::generate();
    const Value base = entity(id, "Crate", 10, 1);
    Value mine = entity(id, "Crate", 25, 1);   // author changed TestHealth
    Value theirs = entity(id, "Crate", 10, 4); // someone else changed TestMover first
    std::vector<Conflict> conflicts;
    const MergeOutcome out = merge_edit(theirs, EntityEdit{id, base, mine}, conflicts);
    CHECK(conflicts.empty());
    CHECK(out.changed);
    REQUIRE(out.snapshot);
    CHECK((*out.snapshot)["components"]["TestHealth"]["hp"].as_number() == 25);
    CHECK((*out.snapshot)["components"]["TestMover"]["speed"].as_number() == 4);
}

TEST_CASE("collab merge: the same field changed twice keeps the later edit and reports it") {
    const Uuid id = Uuid::generate();
    std::vector<Conflict> conflicts;
    const MergeOutcome out = merge_edit(
        entity(id, "Crate", 50, 1), EntityEdit{id, entity(id, "Crate", 10, 1), entity(id, "Crate", 25, 1)}, conflicts);
    REQUIRE(conflicts.size() == 1);
    CHECK(conflicts[0].kind == ConflictKind::FieldOverwritten);
    CHECK(conflicts[0].field == "components.TestHealth");
    CHECK(conflicts[0].message.find("'Crate'") != std::string::npos);
    CHECK((*out.snapshot)["components"]["TestHealth"]["hp"].as_number() == 25);
}

TEST_CASE("collab merge: deletions against edits") {
    const Uuid id = Uuid::generate();
    std::vector<Conflict> conflicts;
    // Editing an entity someone deleted is dropped.
    MergeOutcome out =
        merge_edit(std::nullopt, EntityEdit{id, entity(id, "A", 1, 1), entity(id, "A", 2, 1)}, conflicts);
    CHECK_FALSE(out.snapshot);
    CHECK_FALSE(out.changed);
    REQUIRE(conflicts.size() == 1);
    CHECK(conflicts[0].kind == ConflictKind::EditedDeleted);
    // Deleting an entity someone edited deletes it and reports the lost edit.
    conflicts.clear();
    out = merge_edit(entity(id, "A", 9, 1), EntityEdit{id, entity(id, "A", 1, 1), std::nullopt}, conflicts);
    CHECK_FALSE(out.snapshot);
    CHECK(out.changed);
    REQUIRE(conflicts.size() == 1);
    CHECK(conflicts[0].kind == ConflictKind::DeletedEdited);
    // Deleting an unchanged entity is quiet, and deleting twice is a no-op.
    conflicts.clear();
    CHECK(merge_edit(entity(id, "A", 1, 1), EntityEdit{id, entity(id, "A", 1, 1), std::nullopt}, conflicts).changed);
    CHECK_FALSE(merge_edit(std::nullopt, EntityEdit{id, entity(id, "A", 1, 1), std::nullopt}, conflicts).changed);
    CHECK(conflicts.empty());
    // Creation.
    out = merge_edit(std::nullopt, EntityEdit{id, std::nullopt, entity(id, "New", 1, 1)}, conflicts);
    CHECK(out.changed);
    CHECK((*out.snapshot)["name"].as_string() == "New");
}

TEST_CASE("collab merge: sibling order and reparenting") {
    const Uuid id = Uuid::generate();
    const Uuid p = Uuid::generate();
    Value base = entity(id, "A", 1, 1);
    Value moved = base;
    moved.set("parent", p.to_string());
    std::vector<Conflict> conflicts;
    Value current = base;
    current.set("next", Uuid::generate().to_string()); // someone inserted a sibling after it
    const MergeOutcome out = merge_edit(current, EntityEdit{id, base, moved}, conflicts);
    CHECK(conflicts.empty());
    CHECK((*out.snapshot)["parent"].as_string() == p.to_string());
}

TEST_CASE("collab session: joining copies the scene and edits reach everyone") {
    Session s;
    Client& a = s.join("Ana");
    Client& b = s.join("Ben");
    CHECK(a.state() == Client::State::Live);
    CHECK(b.state() == Client::State::Live);
    CHECK(a.id() != b.id());
    CHECK(a.permission() == Permission::Editor);
    CHECK(same_scene(s.host_doc, *s.docs[0]));
    CHECK(same_scene(s.host_doc, *s.docs[1]));
    REQUIRE(s.host->users().size() == 3);
    CHECK(s.host->users()[0].permission == Permission::Owner);
    CHECK(a.users().size() == 3);

    REQUIRE(local_edit(*s.docs[0], a, edit_field(*s.docs[0], s.crate, "TestHealth", "hp", 42)));
    CHECK(a.pending_changes() == 1);
    s.pump();
    CHECK(a.pending_changes() == 0);
    CHECK(field(s.host_doc, s.crate, "TestHealth", "hp") == 42);
    CHECK(field(*s.docs[1], s.crate, "TestHealth", "hp") == 42);
    CHECK(s.host->sequence() == 1);
    CHECK(b.sequence() == 1);
    auto events = b.take_events();
    CHECK(std::any_of(events.begin(), events.end(),
                      [&](const Event& e) { return e.type == Event::Type::RemoteCommit && e.user == a.id(); }));
    events = a.take_events();
    CHECK(std::any_of(events.begin(), events.end(), [](const Event& e) { return e.type == Event::Type::Confirmed; }));

    // The host's own edit (already applied to its scene) reaches the clients.
    Change hc = edit_field(s.host_doc, s.crate, "TestMover", "speed", 7);
    REQUIRE(apply_states(s.host_doc, {{s.crate, hc.edits[0].after}}));
    hc.id = 1;
    (void)s.host->submit_local(hc);
    s.pump();
    CHECK(field(*s.docs[0], s.crate, "TestMover", "speed") == 7);
    CHECK(field(*s.docs[1], s.crate, "TestMover", "speed") == 7);
}

TEST_CASE("collab session: simultaneous edits converge") {
    Session s;
    Client& a = s.join("Ana");
    Client& b = s.join("Ben");
    // Both edit before either hears of the other: different components, then the same one.
    REQUIRE(local_edit(*s.docs[0], a, edit_field(*s.docs[0], s.crate, "TestHealth", "hp", 11)));
    REQUIRE(local_edit(*s.docs[1], b, edit_field(*s.docs[1], s.crate, "TestMover", "speed", 22)));
    s.pump();
    for (const scene::Scene* d : {&s.host_doc, s.docs[0].get(), s.docs[1].get()}) {
        CHECK(field(*d, s.crate, "TestHealth", "hp") == 11);
        CHECK(field(*d, s.crate, "TestMover", "speed") == 22);
    }
    (void)a.take_events();
    (void)b.take_events();
    REQUIRE(local_edit(*s.docs[0], a, edit_field(*s.docs[0], s.crate, "TestHealth", "hp", 100)));
    REQUIRE(local_edit(*s.docs[1], b, edit_field(*s.docs[1], s.crate, "TestHealth", "hp", 200)));
    s.pump();
    // Ana's change reached the host first (clients update in order), so Ben's later one wins.
    const double hp = field(s.host_doc, s.crate, "TestHealth", "hp");
    CHECK(hp == 200);
    CHECK(field(*s.docs[0], s.crate, "TestHealth", "hp") == hp);
    CHECK(field(*s.docs[1], s.crate, "TestHealth", "hp") == hp);
    CHECK(same_scene(s.host_doc, *s.docs[0]));
    CHECK(same_scene(s.host_doc, *s.docs[1]));
    // Both hear about it: Ben as the author, Ana as the one overwritten.
    auto has_conflict = [](const std::vector<Event>& ev, UserId other) {
        return std::any_of(ev.begin(), ev.end(), [&](const Event& e) {
            return e.type == Event::Type::Conflict && e.conflict &&
                   e.conflict->kind == ConflictKind::FieldOverwritten && e.conflict->other == other;
        });
    };
    CHECK(has_conflict(a.take_events(), a.id()));
    CHECK(has_conflict(b.take_events(), a.id()));
}

TEST_CASE("collab session: many random concurrent edits converge") {
    Session s;
    std::vector<Uuid> ids{s.crate};
    for (int i = 0; i < 5; ++i) {
        ids.push_back(Uuid::generate());
        REQUIRE(s.host_doc.restore_entity(entity(ids.back(), "Box", i, i)));
    }
    Client& a = s.join("Ana");
    Client& b = s.join("Ben");
    Client& c = s.join("Cai");
    std::mt19937 rng(7);
    Client* cl[] = {&a, &b, &c};
    for (int round = 0; round < 60; ++round) {
        for (int k = 0; k < 3; ++k) {
            scene::Scene& d = *s.docs[static_cast<std::size_t>(k)];
            const Uuid& id = ids[rng() % ids.size()];
            if (d.find(id).is_null()) continue;
            const char* comp = rng() % 2 ? "TestHealth" : "TestMover";
            const char* key = comp[4] == 'H' ? "hp" : "speed";
            REQUIRE(local_edit(d, *cl[k], edit_field(d, id, comp, key, static_cast<double>(rng() % 1000))));
        }
        if (round % 3 == 0) s.pump(1);
    }
    s.pump(20);
    for (auto* x : cl)
        CHECK(x->pending_changes() == 0);
    CHECK(same_scene(s.host_doc, *s.docs[0]));
    CHECK(same_scene(s.host_doc, *s.docs[1]));
    CHECK(same_scene(s.host_doc, *s.docs[2]));
}

TEST_CASE("collab session: creating, reparenting and deleting subtrees") {
    Session s;
    Client& a = s.join("Ana");
    Client& b = s.join("Ben");
    const Uuid parent = Uuid::generate();
    const Uuid child = Uuid::generate();
    Value pv = entity(parent, "Parent", 1, 1);
    Value cv = entity(child, "Child", 1, 1);
    cv.set("parent", parent.to_string());
    Change create{0, "Create", {{parent, std::nullopt, pv}, {child, std::nullopt, cv}}};
    REQUIRE(local_edit(*s.docs[0], a, create));
    s.pump();
    REQUIRE_FALSE(s.docs[1]->find(child).is_null());
    CHECK(s.docs[1]->parent(s.docs[1]->find(child)) == s.docs[1]->find(parent));
    // Ben deletes the parent; the child goes with it everywhere.
    Change del{0, "Delete", {{parent, capture(*s.docs[1], {parent}).front().snapshot, std::nullopt}}};
    REQUIRE(local_edit(*s.docs[1], b, del));
    s.pump();
    CHECK(s.host_doc.find(child).is_null());
    CHECK(s.docs[0]->find(child).is_null());
    CHECK(same_scene(s.host_doc, *s.docs[0]));
}

TEST_CASE("collab session: an edit of an entity deleted meanwhile is dropped and reported") {
    Session s;
    Client& a = s.join("Ana");
    Client& b = s.join("Ben");
    Change del{0, "Delete", {{s.crate, capture(*s.docs[0], {s.crate}).front().snapshot, std::nullopt}}};
    REQUIRE(local_edit(*s.docs[0], a, del));
    REQUIRE(local_edit(*s.docs[1], b, edit_field(*s.docs[1], s.crate, "TestHealth", "hp", 5)));
    s.pump();
    CHECK(s.host_doc.find(s.crate).is_null());
    CHECK(s.docs[1]->find(s.crate).is_null());
    CHECK(same_scene(s.host_doc, *s.docs[1]));
    const auto ev = b.take_events();
    CHECK(std::any_of(ev.begin(), ev.end(), [](const Event& e) {
        return e.type == Event::Type::Conflict && e.conflict->kind == ConflictKind::EditedDeleted;
    }));
}

TEST_CASE("collab session: an edit that cannot apply is rolled back everywhere") {
    Session s;
    Client& a = s.join("Ana");
    // A child of an entity that does not exist anywhere.
    const Uuid orphan = Uuid::generate();
    Value ov = entity(orphan, "Orphan", 1, 1);
    ov.set("parent", Uuid::generate().to_string());
    REQUIRE(a.submit(Change{0, "Bad", {{orphan, std::nullopt, ov}}}));
    s.pump();
    CHECK(s.host_doc.find(orphan).is_null());
    CHECK(s.docs[0]->find(orphan).is_null());
    const auto ev = a.take_events();
    CHECK(std::any_of(ev.begin(), ev.end(), [](const Event& e) {
        return e.type == Event::Type::Conflict && e.conflict->kind == ConflictKind::Invalid;
    }));
}

TEST_CASE("collab session: presence reaches the others") {
    Session s;
    Client& a = s.join("Ana");
    Client& b = s.join("Ben");
    Presence p;
    p.scene = "scenes/main.scene";
    p.selection = {s.crate};
    p.has_camera = true;
    p.camera_position = {1, 2, 3};
    p.activity = "Moving Crate";
    a.set_presence(p);
    s.pump();
    const auto& users = b.users();
    const auto it = std::find_if(users.begin(), users.end(), [&](const User& u) { return u.id == a.id(); });
    REQUIRE(it != users.end());
    CHECK(it->name == "Ana");
    CHECK(it->color != 0);
    CHECK(it->presence.selection == std::vector<Uuid>{s.crate});
    CHECK(it->presence.activity == "Moving Crate");
    CHECK(it->presence.camera_position.y == doctest::Approx(2));
    Presence hp;
    hp.activity = "Lighting";
    s.host->set_presence(hp);
    s.pump();
    CHECK(a.users().front().presence.activity == "Lighting");
}

TEST_CASE("collab session: passwords and permissions") {
    HostOptions o;
    o.editor_password = "edit-secret";
    o.viewer_password = "look";
    Session s(o);
    Client& wrong = s.join("Mallory", "guess");
    CHECK(wrong.state() == Client::State::Closed);
    CHECK(wrong.last_error() == "wrong password");
    Client& viewer = s.join("Vic", "look");
    Client& editor = s.join("Eve", "edit-secret");
    REQUIRE(viewer.state() == Client::State::Live);
    CHECK(viewer.permission() == Permission::Viewer);
    CHECK_FALSE(viewer.can_edit());
    CHECK(editor.permission() == Permission::Editor);
    CHECK_FALSE(viewer.submit(edit_field(*s.docs[1], s.crate, "TestHealth", "hp", 1)));
    // Viewers still see edits.
    REQUIRE(local_edit(*s.docs[2], editor, edit_field(*s.docs[2], s.crate, "TestHealth", "hp", 9)));
    s.pump();
    CHECK(field(*s.docs[1], s.crate, "TestHealth", "hp") == 9);

    // Demoting an editor whose change is in flight: the host undoes it on that client.
    REQUIRE(local_edit(*s.docs[2], editor, edit_field(*s.docs[2], s.crate, "TestHealth", "hp", 77)));
    REQUIRE(s.host->set_permission(editor.id(), Permission::Viewer));
    s.pump();
    CHECK(editor.permission() == Permission::Viewer);
    CHECK(field(s.host_doc, s.crate, "TestHealth", "hp") == 9);
    CHECK(field(*s.docs[2], s.crate, "TestHealth", "hp") == 9);
    CHECK(editor.pending_changes() == 0);

    // Kicked users are closed and cannot rejoin with their token.
    REQUIRE(s.host->kick(viewer.id()));
    s.pump();
    CHECK(viewer.state() == Client::State::Closed);
    CHECK_FALSE(s.host->kick(kHostUser));
}

TEST_CASE("collab session: open viewing lets anyone watch but not edit") {
    HostOptions o;
    o.editor_password = "pw";
    o.open_viewing = true;
    Session s(o);
    Client& v = s.join("Anyone");
    REQUIRE(v.state() == Client::State::Live);
    CHECK(v.permission() == Permission::Viewer);
}

TEST_CASE("collab session: the session is full") {
    HostOptions o;
    o.max_users = 2; // the host and one guest
    Session s(o);
    CHECK(s.join("One").state() == Client::State::Live);
    Client& two = s.join("Two");
    CHECK(two.state() == Client::State::Closed);
    CHECK(two.last_error() == "the session is full");
}

TEST_CASE("collab session: reconnecting replays missed commits and resends unconfirmed edits once") {
    Session s;
    bool down = false;
    s.docs.push_back(std::make_unique<scene::Scene>());
    ClientOptions co;
    co.name = "Roamer";
    co.retry_interval = 0.1;
    auto made = Client::create(std::make_unique<CuttableTransport>(s.network.endpoint(), &down), "memory", s.port_,
                               *s.docs.back(), co);
    REQUIRE(made);
    s.clients.push_back(std::move(made).value());
    Client& roamer = *s.clients.back();
    Client& other = s.join("Other");
    s.pump();
    REQUIRE(roamer.state() == Client::State::Live);
    const UserId id = roamer.id();

    down = true;
    s.pump(2);
    CHECK(roamer.state() == Client::State::Reconnecting);
    // While away: someone else edits, and the roamer edits offline.
    REQUIRE(local_edit(*s.docs[1], other, edit_field(*s.docs[1], s.crate, "TestMover", "speed", 3)));
    REQUIRE(local_edit(*s.docs[0], roamer, edit_field(*s.docs[0], s.crate, "TestHealth", "hp", 64)));
    s.pump(4);
    CHECK(field(s.host_doc, s.crate, "TestHealth", "hp") == 10);
    down = false;
    s.pump(20);
    REQUIRE(roamer.state() == Client::State::Live);
    CHECK(roamer.id() == id); // the same user, not a new one
    CHECK(roamer.pending_changes() == 0);
    CHECK(field(s.host_doc, s.crate, "TestHealth", "hp") == 64);
    CHECK(field(*s.docs[0], s.crate, "TestMover", "speed") == 3);
    CHECK(same_scene(s.host_doc, *s.docs[0]));
    CHECK(same_scene(s.host_doc, *s.docs[1]));
    const std::uint64_t seq = s.host->sequence();
    CHECK(seq == 2); // the roamer's edit was applied once
    const auto ev = roamer.take_events();
    CHECK(std::any_of(ev.begin(), ev.end(), [](const Event& e) { return e.type == Event::Type::Reconnected; }));
    CHECK(std::count_if(s.host->users().begin(), s.host->users().end(), [](const User& u) { return u.connected; }) ==
          3);
}

TEST_CASE("collab session: a client that missed more than the history reloads the scene") {
    HostOptions o;
    o.history = 2;
    Session s(o);
    bool down = false;
    s.docs.push_back(std::make_unique<scene::Scene>());
    ClientOptions co;
    co.retry_interval = 0.1;
    auto made = Client::create(std::make_unique<CuttableTransport>(s.network.endpoint(), &down), "memory", s.port_,
                               *s.docs.back(), co);
    REQUIRE(made);
    s.clients.push_back(std::move(made).value());
    Client& roamer = *s.clients.back();
    Client& other = s.join("Other");
    s.pump();
    down = true;
    s.pump(2);
    for (int i = 1; i <= 5; ++i) {
        REQUIRE(local_edit(*s.docs[1], other, edit_field(*s.docs[1], s.crate, "TestHealth", "hp", i)));
        s.pump(1);
    }
    down = false;
    s.pump(20);
    REQUIRE(roamer.state() == Client::State::Live);
    CHECK(field(*s.docs[0], s.crate, "TestHealth", "hp") == 5);
    const auto ev = roamer.take_events();
    CHECK(std::any_of(ev.begin(), ev.end(), [](const Event& e) { return e.type == Event::Type::Synced; }));
}

TEST_CASE("collab session: a client gives up after its reconnect attempts") {
    Session s;
    bool down = false;
    s.docs.push_back(std::make_unique<scene::Scene>());
    ClientOptions co;
    co.max_reconnects = 3;
    co.retry_interval = 0.05;
    auto made = Client::create(std::make_unique<CuttableTransport>(s.network.endpoint(), &down), "memory", s.port_,
                               *s.docs.back(), co);
    REQUIRE(made);
    s.clients.push_back(std::move(made).value());
    s.pump();
    REQUIRE(s.clients.back()->state() == Client::State::Live);
    down = true;
    s.pump(40);
    CHECK(s.clients.back()->state() == Client::State::Closed);
}

TEST_CASE("collab session: the host ending the session closes the clients") {
    auto s = std::make_unique<Session>();
    Client& a = s->join("Ana");
    s->host.reset();
    for (int i = 0; i < 4; ++i)
        a.update(s->now += 0.05);
    CHECK(a.state() == Client::State::Closed);
    CHECK(a.last_error() == "the host ended the session");
}

TEST_CASE("collab session: scenes larger than one packet are fragmented") {
    Session s;
    // ~600 KB of component data, well over the 64 KB transport payload.
    for (int i = 0; i < 40; ++i) {
        Value e = entity(Uuid::generate(), "Big", i, i);
        Value comps = e["components"];
        Value blob = Value::object();
        blob.set("data", std::string(15000, static_cast<char>('a' + i % 26)));
        comps.set("TestBlob", blob);
        e.set("components", comps);
        REQUIRE(s.host_doc.restore_entity(e));
    }
    Client& a = s.join("Ana");
    REQUIRE(a.state() == Client::State::Live);
    CHECK(s.docs[0]->size() == s.host_doc.size());
    CHECK(same_scene(s.host_doc, *s.docs[0]));
    // And a single large change.
    Change big = edit_field(*s.docs[0], s.crate, "TestHealth", "hp", 1);
    Value after = *big.edits[0].after;
    Value comps = after["components"];
    Value blob = Value::object();
    blob.set("data", std::string(200000, 'z'));
    comps.set("TestBlob", blob);
    after.set("components", comps);
    big.edits[0].after = after;
    REQUIRE(local_edit(*s.docs[0], a, big));
    s.pump();
    CHECK(s.host_doc.save_entity(s.host_doc.find(s.crate))["components"]["TestBlob"]["data"].as_string().size() ==
          200000);
}

TEST_CASE("collab session: a host reload resyncs every client") {
    Session s;
    Client& a = s.join("Ana");
    (void)a;
    REQUIRE(apply_states(s.host_doc, {{s.crate, entity(s.crate, "Renamed", 1, 1)}}));
    s.host->resync_all();
    s.pump();
    CHECK(same_scene(s.host_doc, *s.docs[0]));
}

TEST_CASE("collab session: hostile peers cannot crash the host") {
    Session s;
    Client& a = s.join("Ana");
    std::mt19937 rng(1234);
    // Random garbage, before and after a valid hello.
    for (int round = 0; round < 200; ++round) {
        auto t = s.network.endpoint();
        auto peer = t->connect("memory", s.port_);
        REQUIRE(peer);
        std::vector<net::TransportEvent> evs;
        t->poll(s.now, evs);
        if (round % 2) {
            detail::Hello h;
            h.name = "fuzz";
            const auto bytes = detail::encode(h);
            t->send(*peer, net::Channel::Reliable, bytes);
        }
        std::vector<std::uint8_t> junk(rng() % 300);
        for (auto& b : junk)
            b = static_cast<std::uint8_t>(rng());
        if (!junk.empty() && round % 3 == 0) junk[0] = static_cast<std::uint8_t>(1 + rng() % 13);
        t->send(*peer, net::Channel::Reliable, junk);
        t->poll(s.now, evs);
        s.pump(1);
        t->poll(s.now, evs);
    }
    s.pump();
    // The real client is still in and editing works.
    REQUIRE(a.state() == Client::State::Live);
    REQUIRE(local_edit(*s.docs[0], a, edit_field(*s.docs[0], s.crate, "TestHealth", "hp", 3)));
    s.pump();
    CHECK(field(s.host_doc, s.crate, "TestHealth", "hp") == 3);
}

TEST_CASE("collab protocol: mutated messages decode or fail cleanly") {
    const Uuid id = Uuid::generate();
    Change ch{3, "Edit", {{id, entity(id, "A", 1, 2), entity(id, "A", 3, 4)}}};
    Commit cm;
    cm.seq = 5;
    cm.author = 2;
    cm.states = {{id, entity(id, "A", 1, 2)}, {Uuid::generate(), std::nullopt}};
    cm.conflicts = {{ConflictKind::FieldOverwritten, id, "name", "msg", 2, 3}};
    detail::Welcome w;
    w.you = 2;
    w.scene = "{}";
    w.users = {User{1, "Host", 0xFF0000, Permission::Owner, true, {}}};
    const std::vector<std::vector<std::uint8_t>> seeds{detail::encode(ch), detail::encode(cm), detail::encode(w)};
    std::mt19937 rng(99);
    for (const auto& seed : seeds) {
        for (int i = 0; i < 500; ++i) {
            std::vector<std::uint8_t> m = seed;
            const int flips = 1 + static_cast<int>(rng() % 4);
            for (int f = 0; f < flips && !m.empty(); ++f)
                m[rng() % m.size()] = static_cast<std::uint8_t>(rng());
            if (rng() % 4 == 0) m.resize(rng() % (m.size() + 1));
            if (m.empty()) continue;
            net::ByteReader r(m);
            const auto type = r.u8();
            Change c2;
            Commit c3;
            detail::Welcome w2;
            if (type == 4)
                (void)detail::decode(r, c2);
            else if (type == 5)
                (void)detail::decode(r, c3);
            else if (type == 2)
                (void)detail::decode(r, w2);
        }
    }
    // Round trips.
    net::ByteReader r(seeds[1]);
    (void)r.u8();
    Commit back;
    REQUIRE(detail::decode(r, back));
    CHECK(back.seq == 5);
    CHECK(back.states.size() == 2);
    CHECK_FALSE(back.states[1].snapshot);
    CHECK(back.conflicts[0].other == 3);
    // A snapshot filed under another entity's uuid is rejected.
    Change lie{1, "x", {{Uuid::generate(), std::nullopt, entity(id, "A", 1, 1)}}};
    const auto bytes = detail::encode(lie);
    net::ByteReader lr(bytes);
    (void)lr.u8();
    Change out;
    CHECK_FALSE(detail::decode(lr, out));
}

TEST_CASE("collab protocol: reassembly rejects out-of-order and oversized fragments") {
    detail::Reassembler re(1000);
    auto frag = [](std::uint32_t total, std::uint32_t offset, std::size_t n) {
        net::ByteWriter w;
        w.u8(static_cast<std::uint8_t>(detail::Msg::Fragment));
        w.u32(total);
        w.u32(offset);
        for (std::size_t i = 0; i < n; ++i)
            w.u8(5);
        return w.take();
    };
    CHECK_FALSE(re.feed(frag(5000, 0, 10)));
    detail::Reassembler r2(1000);
    CHECK_FALSE(r2.feed(frag(100, 50, 10)));
    detail::Reassembler r3(1000);
    auto first = r3.feed(frag(20, 0, 10));
    REQUIRE(first);
    CHECK(first->empty());
    CHECK_FALSE(r3.feed(frag(20, 5, 10)));
    detail::Reassembler r4(1000);
    REQUIRE(r4.feed(frag(20, 0, 10)));
    auto done = r4.feed(frag(20, 10, 10));
    REQUIRE(done);
    CHECK(done->size() == 20);
    CHECK(detail::equal_secret("abc", "abc"));
    CHECK_FALSE(detail::equal_secret("abc", "abd"));
    CHECK_FALSE(detail::equal_secret("abc", "abcd"));
}

TEST_CASE("collab session: over encrypted UDP on localhost") {
    auto key = net::generate_key_pair();
    REQUIRE(key);
    net::UdpOptions so;
    so.port = 0;
    // Find a free port by trying a few.
    std::unique_ptr<net::Transport> server;
    std::uint16_t port = 0;
    for (std::uint16_t p = 41870; p < 41900 && !server; ++p) {
        so.port = p;
        if (auto t = net::create_udp_transport(so)) {
            server = std::move(t).value();
            port = p;
        }
    }
    REQUIRE(server);
    net::SecureOptions sec;
    sec.server_secret = key->secret;
    scene::Scene host_doc;
    const Uuid crate = Uuid::generate();
    REQUIRE(host_doc.restore_entity(entity(crate, "Crate", 1, 1)));
    HostOptions ho;
    ho.editor_password = "pw";
    auto host = Host::create(net::with_encryption(std::move(server), sec), host_doc, ho);
    REQUIRE(host);
    auto ct = net::create_udp_transport(net::UdpOptions{});
    REQUIRE(ct);
    net::SecureOptions csec;
    csec.expected_server_key = key->public_key;
    scene::Scene doc;
    ClientOptions co;
    co.password = "pw";
    auto client = Client::create(net::with_encryption(std::move(ct).value(), csec), "127.0.0.1", port, doc, co);
    REQUIRE(client);
    double now = 0;
    auto pump = [&](int n) {
        for (int i = 0; i < n; ++i) {
            now += 0.01;
            (*host)->update(now);
            (*client)->update(now);
            if (i % 10 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    for (int i = 0; i < 300 && (*client)->state() != Client::State::Live; ++i)
        pump(1);
    REQUIRE((*client)->state() == Client::State::Live);
    REQUIRE(local_edit(doc, **client, edit_field(doc, crate, "TestHealth", "hp", 12)));
    for (int i = 0; i < 300 && (*client)->pending_changes() > 0; ++i)
        pump(1);
    CHECK(field(host_doc, crate, "TestHealth", "hp") == 12);
}
