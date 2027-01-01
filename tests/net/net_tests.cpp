// SPDX-License-Identifier: Apache-2.0
// Networking tests (Slice 17): wire format bounds, link emulation, the in-memory and ENet UDP
// transports, and full server/client sessions — handshake and validation, player templates,
// input routing, client-side prediction and reconciliation, interpolated proxies, network
// variables, script messages, despawn on disconnect, snapshot budgets and malformed traffic,
// (Slice 23) delta snapshots against acknowledged baselines and (Slice 26) encrypted,
// authenticated sessions.
#include "gamut/net/net.hpp"
#include "gamut/net/profile_link.hpp"
#include "gamut/world/world.hpp"
#include "gamut/net/wire.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"

#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ostream>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

using namespace gamut;
using namespace gamut::net;
using scene::Scene;
using scene::Transform;

namespace {

constexpr float kDt = 1.0f / 60.0f;

float horizontal(math::Vec3 a, math::Vec3 b) { return std::hypot(a.x - b.x, a.z - b.z); }

// ---- scene + scripts shared by the session tests ----

constexpr const char* kPlayerScript = R"lua(
local P = {}
P.speed = 4
function P:update(dt)
    if net.authority() or self.entity:is_local() then
        local stick = input.vector("move_x", "move_y") -- keys or a gamepad's left stick
        self.entity:move_character(vector.create(stick.x, 0, -stick.y) * self.speed)
        if net.authority() and input.action_pressed("jump") then self.entity:set_net("jumps", (self.entity:get_net("jumps") or 0) + 1) end
    end
end
return P
)lua";

constexpr const char* kRelayScript = R"lua(
local R = {}
function R:start() self.count = 0 end
function R:on_net_message(name, value, sender)
    if net.is_server() and name == "ping" then
        net.send("pong", value * 2, sender)
    elseif name == "pong" then
        self.entity.name = "pong " .. tostring(value)
    elseif net.is_server() and name == "client_joined" then
        self.count += 1
        self.entity:set_net("joined", self.count)
    end
end
return R
)lua";

constexpr const char* kStatusScript = R"lua(
local S = {}
function S:update(dt)
    local s = net.stats()
    self.entity.name = net.role() .. ":" .. tostring(net.authority()) .. ":" .. tostring(#net.clients())
end
return S
)lua";

// Server-side net.clients() entries and net.stats() carry the ADR-0506 interest fields.
constexpr const char* kFieldsScript = R"lua(
local F = {}
function F:update(dt)
    if not net.is_server() then return end
    local ok = type(net.stats().entities_deferred) == "number"
    for _, c in ipairs(net.clients()) do
        ok = ok and type(c.send_kbps) == "number" and c.send_kbps >= 0
            and type(c.relevant) == "number" and type(c.deferred) == "number"
    end
    self.entity.name = "fields:" .. tostring(ok) .. ":" .. tostring(#net.clients())
end
return F
)lua";

fs::Path script_dir() {
    static const fs::Path dir = [] {
        const fs::Path d = std::filesystem::temp_directory_path() / "gamut_net_tests";
        std::filesystem::create_directories(d / "scripts");
        auto put = [&](const char* name, const char* text) {
            std::ofstream(d / "scripts" / name, std::ios::binary) << text;
        };
        put("player.luau", kPlayerScript);
        put("relay.luau", kRelayScript);
        put("status.luau", kStatusScript);
        put("fields.luau", kFieldsScript);
        return d;
    }();
    return dir;
}

void attach(Scene& s, Entity e, const char* path) {
    auto& c = s.world().add<script::ScriptComponent>(e);
    c.script = path;
}

// Floor, a player template, three replicated crates and a relay entity.
void build_arena(Scene& s, int extra_networked = 0) {
    const Entity floor = s.create("Floor");
    s.world().get<Transform>(floor)->position = {0, -0.5f, 0};
    s.world().add<physics::RigidBodyComponent>(floor).type = physics::BodyType::Static;
    s.world().add<physics::ColliderComponent>(floor).size = {60, 1, 60};

    const Entity player = s.create("Player");
    s.world().get<Transform>(player)->position = {0, 0, 0};
    s.world().add<NetworkIdentityComponent>(player).player_template = true;
    auto& cc = s.world().add<physics::CharacterControllerComponent>(player);
    cc.radius = 0.4f;
    cc.height = 1.6f;
    attach(s, player, "scripts/player.luau");
    s.create("Badge", player);

    for (int i = 0; i < 3; ++i) {
        const Entity crate = s.create("Crate " + std::to_string(i));
        s.world().get<Transform>(crate)->position = {6.0f + 1.5f * static_cast<float>(i), 0.5f, -6.0f};
        s.world().add<physics::RigidBodyComponent>(crate).mass = 2.0f;
        s.world().add<physics::ColliderComponent>(crate);
        s.world().add<NetworkIdentityComponent>(crate);
    }
    for (int i = 0; i < extra_networked; ++i) {
        const Entity e = s.create("Marker " + std::to_string(i));
        s.world().get<Transform>(e)->position = {static_cast<float>(i % 20) - 10.0f, 3.0f, static_cast<float>(i / 20) - 10.0f};
        s.world().add<NetworkIdentityComponent>(e);
        s.world().add<gameplay::RotatorComponent>(e) = {{0, 1, 0}, 90.0f};
    }
    attach(s, s.create("Relay"), "scripts/relay.luau");
    attach(s, s.create("Status"), "scripts/status.luau");
    attach(s, s.create("Fields"), "scripts/fields.luau");
    s.update_transforms();
}

// Every machine loads the same scene file, as a game would, so scene objects share UUIDs.
void register_all() {
    physics::register_components();
    script::register_components();
    net::register_components();
    gameplay::register_components();
}

// Written once per test run: components are registered first (a scene saved before that loses
// every unregistered component, so the arena would have no scripts or bodies), and a file left
// in the temp directory by an older build is never reused.
fs::Path arena_file(int extra) {
    static std::set<int> written;
    const fs::Path f = script_dir() / ("arena_" + std::to_string(extra) + ".vscene");
    if (written.insert(extra).second) {
        register_all();
        Scene s;
        build_arena(s, extra);
        REQUIRE(s.save_file(f).ok());
    }
    return f;
}

// One machine: scene, scripts, physics and simulation (server or client attached later).
struct Peer {
    Scene scene;
    std::unique_ptr<script::ScriptHost> host;
    std::unique_ptr<physics::PhysicsWorld> physics_world;
    gameplay::ManualInput input;
    gameplay::Simulation sim;

    explicit Peer(int extra = 0) : Peer(arena_file(extra)) {}
    explicit Peer(const fs::Path& file) {
        register_all();
        REQUIRE(scene.load_file(file).ok());
        script::HostOptions so;
        so.assets_root = script_dir();
        host = std::move(script::ScriptHost::create(so)).value();
        physics_world = std::move(physics::PhysicsWorld::create()).value();
        gameplay::add_builtin_systems(sim);
        script::add_script_systems(sim, *host);
        physics::add_physics_systems(sim, *physics_world);
        sim.input = &input;
    }
    void tick() {
        sim.tick(scene, kDt);
        input.end_frame();
    }
    Entity find(std::string_view name) { return scene.find_by_name(name); }
    math::Vec3 position(Entity e) {
        const auto* t = scene.world().get<Transform>(e);
        return t ? t->position : math::Vec3{};
    }
};

ClientOptions client_options(std::uint16_t port, const char* name) {
    ClientOptions o;
    o.host = "memory";
    o.port = port;
    o.name = name;
    o.game_id = "arena";
    return o;
}

// A client link that can go down: sends and received events vanish and connecting fails, as
// when a laptop changes networks. `cut(true)` also closes the connection so the server notices
// (as it would after an ENet timeout); `cut(false)` leaves the server unaware.
class FlakyTransport final : public Transport {
public:
    explicit FlakyTransport(std::unique_ptr<Transport> inner) : inner_(std::move(inner)) {}
    bool down{false};
    void cut(bool server_notices) {
        down = true;
        if (server_notices)
            for (const PeerId p : peers_) inner_->disconnect(p);
        peers_.clear();
    }
    Result<PeerId> connect(std::string_view host, std::uint16_t port) override {
        if (down) return make_error(ErrorCode::NetworkError, "network is down");
        auto p = inner_->connect(host, port);
        if (p) peers_.push_back(*p);
        return p;
    }
    void send(PeerId peer, Channel channel, std::span<const std::uint8_t> data) override {
        if (!down) inner_->send(peer, channel, data);
    }
    void disconnect(PeerId peer) override {
        if (!down) inner_->disconnect(peer); // a goodbye cannot cross a dead link
    }
    void poll(double now, std::vector<TransportEvent>& out) override {
        std::vector<TransportEvent> got;
        inner_->poll(now, got);
        if (!down) out.insert(out.end(), std::make_move_iterator(got.begin()), std::make_move_iterator(got.end()));
    }
    PeerStats stats(PeerId peer) const override { return inner_->stats(peer); }
    std::string_view name() const override { return "flaky"; }

private:
    std::unique_ptr<Transport> inner_;
    std::vector<PeerId> peers_;
};
// Corrupts a share of the packets it receives (bit flips, random bytes, truncation, appended
// junk), deterministically, so the session code sees malformed traffic from a peer that
// otherwise follows the protocol.
class MutatingTransport final : public Transport {
public:
    MutatingTransport(std::unique_ptr<Transport> inner, std::uint64_t seed, unsigned percent)
        : inner_(std::move(inner)), state_(seed), percent_(percent) {}
    std::size_t mutated{0};
    Result<PeerId> connect(std::string_view host, std::uint16_t port) override { return inner_->connect(host, port); }
    void send(PeerId peer, Channel channel, std::span<const std::uint8_t> data) override { inner_->send(peer, channel, data); }
    void disconnect(PeerId peer) override { inner_->disconnect(peer); }
    void poll(double now, std::vector<TransportEvent>& out) override {
        const std::size_t first = out.size();
        inner_->poll(now, out);
        for (std::size_t i = first; i < out.size(); ++i) {
            TransportEvent& e = out[i];
            if (e.type != TransportEvent::Type::Received || next() % 100 >= percent_) continue;
            mutate(e.data);
            ++mutated;
        }
    }
    PeerStats stats(PeerId peer) const override { return inner_->stats(peer); }
    std::string_view name() const override { return "mutating"; }

private:
    std::uint64_t next() { // splitmix64
        std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    void mutate(std::vector<std::uint8_t>& d) {
        const auto ops = 1 + next() % 3;
        for (std::uint64_t op = 0; op < ops; ++op) {
            switch (next() % 5) {
            case 0:
                if (!d.empty()) d[next() % d.size()] ^= static_cast<std::uint8_t>(1u << (next() % 8));
                break;
            case 1:
                if (!d.empty()) d[next() % d.size()] = static_cast<std::uint8_t>(next());
                break;
            case 2: d.resize(d.empty() ? 0 : next() % d.size()); break;
            case 3: d.insert(d.begin() + static_cast<std::ptrdiff_t>(d.empty() ? 0 : next() % d.size()), 1 + next() % 16, 0xFF); break;
            default: // varint-sized lengths and counts at a random position
                if (d.size() >= 4) {
                    const std::size_t p = next() % (d.size() - 3);
                    for (std::size_t k = 0; k < 4; ++k) d[p + k] = 0xFF;
                }
                break;
            }
        }
    }
    std::unique_ptr<Transport> inner_;
    std::uint64_t state_;
    unsigned percent_;
};

std::size_t fuzz_frames() {
    const char* v = std::getenv("GAMUT_FUZZ_ITERATIONS"); // NOLINT(concurrency-mt-unsafe)
    return v != nullptr && *v != '\0' ? static_cast<std::size_t>(std::strtoull(v, nullptr, 10)) : 300;
}

// A server and clients on one in-memory network, stepped in lock-step at 60 Hz.
struct Session {
    MemoryNetwork network;
    fs::Path file; // the scene every machine loads
    Peer server_peer;
    std::unique_ptr<NetServer> server;
    std::vector<std::unique_ptr<Peer>> peers;
    std::vector<std::unique_ptr<NetClient>> clients;

    int extra;
    // `server_link` conditions what the server sends (with a client's own link: a symmetric link).
    explicit Session(ServerOptions so = {}, int extra_ = 0, LinkConditions server_link = {})
        : Session(arena_file(extra_), std::move(so), server_link) {
        extra = extra_;
    }
    Session(fs::Path scene_file, ServerOptions so, LinkConditions server_link = {})
        : file(std::move(scene_file)), server_peer(file), extra(0) {
        so.game_id = so.game_id.empty() ? "arena" : so.game_id;
        server = std::make_unique<NetServer>(with_conditions(std::move(network.listen(7777)).value(), server_link), so);
        server->install(server_peer.sim);
    }
    NetClient& add_client(const char* name, LinkConditions link = {}, std::string game_id = "arena",
                          const std::function<void(ClientOptions&)>& tweak = {}) {
        peers.push_back(std::make_unique<Peer>(file));
        std::unique_ptr<Transport> t = network.endpoint();
        if (link.active()) t = with_conditions(std::move(t), link);
        auto o = client_options(7777, name);
        o.game_id = std::move(game_id);
        if (tweak) tweak(o);
        clients.push_back(std::make_unique<NetClient>(std::move(t), o));
        clients.back()->install(peers.back()->sim);
        return *clients.back();
    }
    void step(int frames = 1) {
        for (int i = 0; i < frames; ++i) {
            server_peer.tick();
            for (auto& p : peers) p->tick();
        }
    }
    // A client with a link the test can cut; fast timeouts so drops are noticed in half a second.
    NetClient& add_flaky_client(const char* name, FlakyTransport*& link) {
        peers.push_back(std::make_unique<Peer>(file));
        auto t = std::make_unique<FlakyTransport>(network.endpoint());
        link = t.get();
        auto o = client_options(7777, name);
        o.timeout = 0.5;
        o.reconnect_window = 3.0;
        o.reconnect_interval = 0.25;
        clients.push_back(std::make_unique<NetClient>(std::move(t), o));
        clients.back()->install(peers.back()->sim);
        return *clients.back();
    }
    // Server-side player entity of client `id`.
    Entity server_player(std::uint16_t id) {
        for (const auto& c : server->clients())
            if (c.id == id) return c.player;
        return {};
    }
};

} // namespace

// ---- wire format -----------------------------------------------------------------------------

TEST_CASE("wire: values round-trip and reads past the end fail without overrunning") {
    ByteWriter w;
    w.u8(7);
    w.u16(0xBEEF);
    w.u32(123456789u);
    w.varuint(300);
    w.varuint(0xFFFFFFFFFFull);
    w.f32(1.5f);
    w.str("hello");
    w.vec3({1.25f, -2.5f, 3.0f});
    w.quat(math::Quat::axis_angle(math::normalize(math::Vec3{1, 2, 3}), 0.7f));
    ByteReader r(w.data());
    CHECK(r.u8() == 7);
    CHECK(r.u16() == 0xBEEF);
    CHECK(r.u32() == 123456789u);
    CHECK(r.varuint() == 300);
    CHECK(r.varuint() == 0xFFFFFFFFFFull);
    CHECK(r.f32() == 1.5f);
    CHECK(r.str(64) == "hello");
    const math::Vec3 v = r.vec3();
    CHECK(v.x == 1.25f);
    CHECK(v.y == -2.5f);
    const math::Quat q = r.quat();
    const math::Quat e = math::Quat::axis_angle(math::normalize(math::Vec3{1, 2, 3}), 0.7f);
    CHECK(std::abs(std::abs(q.x * e.x + q.y * e.y + q.z * e.z + q.w * e.w) - 1.0f) < 1e-3f);
    CHECK(r.done());

    // Truncated buffers and oversized strings fail cleanly.
    std::vector<std::uint8_t> bytes = w.data();
    bytes.resize(6);
    ByteReader t(bytes);
    (void)t.u8();
    (void)t.u16();
    (void)t.u32(); // only 3 bytes left
    CHECK(t.failed());
    CHECK(t.u64() == 0); // stays failed, returns zero
    ByteReader s(w.data());
    s.u8(), s.u16(), s.u32(), s.varuint(), s.varuint(), s.f32();
    CHECK(s.str(3).empty()); // "hello" is longer than allowed
    CHECK(s.failed());
    // A varuint that never terminates is rejected.
    const std::vector<std::uint8_t> endless(16, 0xFF);
    ByteReader u(endless);
    (void)u.varuint();
    CHECK(u.failed());
}

TEST_CASE("wire: a ten-byte varuint may only carry bit 63") {
    ByteWriter w;
    w.varuint(~0ull);
    REQUIRE(w.size() == 10);
    ByteReader ok(w.data());
    CHECK(ok.varuint() == ~0ull);
    CHECK(ok.done());
    // Same encoding with a tenth byte of 0x7F: bits 64..69 would be dropped silently before.
    std::vector<std::uint8_t> overlong = w.data();
    overlong.back() = 0x7F;
    ByteReader bad(overlong);
    CHECK(bad.varuint() == 0);
    CHECK(bad.failed());
}

TEST_CASE("wire: bounded signed varints reject deltas that could overflow the value they update") {
    auto encode = [](std::uint64_t zigzagged) {
        ByteWriter w;
        w.varuint(zigzagged);
        return w.take();
    };
    // zigzag: 0 -> 0, -1 -> 1, 1 -> 2, -2 -> 3, ...
    for (const auto& [z, v] : std::vector<std::pair<std::uint64_t, std::int64_t>>{{0, 0}, {1, -1}, {2, 1}, {3, -2}, {200, 100}}) {
        const auto b = encode(z);
        ByteReader r(b);
        CHECK(r.svarint(100) == v);
        CHECK(r.done());
    }
    const auto limit_neg = encode(2 * 0xFFFFFFFFull - 1); // -(2^32 - 1)
    ByteReader a(limit_neg);
    CHECK(a.svarint(0xFFFFFFFFull) == -static_cast<std::int64_t>(0xFFFFFFFFull));
    CHECK(a.done());
    const auto over = encode(2 * 101); // +101
    ByteReader b(over);
    CHECK(b.svarint(100) == 0);
    CHECK(b.failed());
    // The extremes a hostile snapshot could send: INT64_MAX and INT64_MIN. Before ADR-1299 these
    // were added to an int32 position unchecked (signed overflow, undefined behaviour).
    for (const std::uint64_t z : {~0ull - 1, ~0ull}) {
        const auto e = encode(z);
        ByteReader r(e);
        CHECK(r.svarint(0xFFFFFFFFull) == 0);
        CHECK(r.failed());
    }
}

// ---- link emulation and transports --------------------------------------------------------------

TEST_CASE("conditions: parse, latency, deterministic loss, reliable delivery under loss") {
    auto c = parse_conditions("latency=50,jitter=10,loss=0.25,bandwidth=0,seed=9");
    REQUIRE(c.ok());
    CHECK(c->latency_ms == 50.0f);
    CHECK(c->jitter_ms == 10.0f);
    CHECK(c->loss == 0.25f);
    CHECK(c->seed == 9u);
    CHECK_FALSE(parse_conditions("latency=fast").ok());
    CHECK_FALSE(parse_conditions("loss=2").ok());
    CHECK_FALSE(parse_conditions("warp=1").ok());

    auto run = [](std::uint64_t seed) {
        MemoryNetwork net;
        auto server = std::move(net.listen(1)).value();
        LinkConditions lc;
        lc.latency_ms = 50;
        lc.loss = 0.25f;
        lc.seed = seed;
        auto client = with_conditions(net.endpoint(), lc);
        const PeerId sp = client->connect("memory", 1).value();
        std::vector<TransportEvent> ev, cev;
        double now = 0;
        PeerId cp = 0;
        for (int i = 0; i < 30; ++i, now += 0.01) {
            client->poll(now, cev);
            server->poll(now, ev);
        }
        for (const auto& e : ev)
            if (e.type == TransportEvent::Type::Connected) cp = e.peer;
        ev.clear();
        std::vector<int> unreliable, reliable;
        double first_arrival = -1;
        const double sent_at = now - 0.01; // sends are stamped with the client's last poll time
        for (int i = 0; i < 100; ++i) {
            const std::uint8_t b = static_cast<std::uint8_t>(i);
            client->send(sp, Channel::Unreliable, std::span(&b, 1));
            client->send(sp, Channel::Reliable, std::span(&b, 1));
        }
        for (int i = 0; i < 400; ++i, now += 0.005) {
            client->poll(now, cev);
            server->poll(now, ev);
            for (const auto& e : ev) {
                if (e.type != TransportEvent::Type::Received) continue;
                if (first_arrival < 0) first_arrival = now;
                (e.channel == Channel::Reliable ? reliable : unreliable).push_back(e.data[0]);
            }
            ev.clear();
        }
        CHECK(cp != 0);
        CHECK(first_arrival - sent_at >= 0.045); // the 50 ms latency is applied
        return std::make_pair(unreliable, reliable);
    };
    const auto a = run(42), b = run(42), d = run(43);
    CHECK(a.first == b.first); // same seed, same drops
    CHECK(a.first != d.first);
    CHECK(a.first.size() > 55);
    CHECK(a.first.size() < 95);
    REQUIRE(a.second.size() == 100); // reliable: never lost, in order
    for (int i = 0; i < 100; ++i) CHECK(a.second[static_cast<std::size_t>(i)] == i);
}

TEST_CASE("memory transport: connect, exchange, disconnect, unknown port") {
    MemoryNetwork net;
    auto server = std::move(net.listen(5)).value();
    CHECK_FALSE(net.listen(5).ok()); // port taken
    auto client = net.endpoint();
    const PeerId sp = client->connect("memory", 5).value();
    std::vector<TransportEvent> se, ce;
    client->poll(0, ce);
    server->poll(0, se);
    client->poll(0, ce);
    REQUIRE(se.size() == 1);
    CHECK(se[0].type == TransportEvent::Type::Connected);
    REQUIRE(ce.size() == 1);
    CHECK(ce[0].type == TransportEvent::Type::Connected);
    const PeerId cp = se[0].peer;
    se.clear(), ce.clear();
    const std::uint8_t hi[2] = {'h', 'i'};
    client->send(sp, Channel::Reliable, hi);
    server->send(cp, Channel::Unreliable, hi);
    client->poll(0, ce);
    server->poll(0, se);
    client->poll(0, ce);
    REQUIRE(se.size() == 1);
    CHECK(se[0].data.size() == 2);
    REQUIRE(ce.size() == 1);
    CHECK(ce[0].channel == Channel::Unreliable);
    se.clear(), ce.clear();
    client->disconnect(sp);
    client->poll(0, ce);
    server->poll(0, se);
    REQUIRE(se.size() == 1);
    CHECK(se[0].type == TransportEvent::Type::Disconnected);

    auto lonely = net.endpoint();
    (void)lonely->connect("memory", 99);
    std::vector<TransportEvent> le;
    lonely->poll(0, le);
    lonely->poll(0, le);
    REQUIRE_FALSE(le.empty());
    CHECK(le.back().type == TransportEvent::Type::Disconnected);
}

TEST_CASE("udp transport: ENet loopback with reliable and unreliable channels") {
    const auto port = static_cast<std::uint16_t>(41000 + (std::chrono::steady_clock::now().time_since_epoch().count() % 2000));
    UdpOptions so;
    so.port = port;
    so.bind_address = "127.0.0.1";
    auto server = create_udp_transport(so);
    REQUIRE(server.ok());
    auto client = create_udp_transport({});
    REQUIRE(client.ok());
    CHECK((*server)->name() == "udp");
    const PeerId sp = (*client)->connect("127.0.0.1", port).value();
    std::vector<TransportEvent> se, ce;
    PeerId cp = 0;
    bool client_connected = false;
    std::vector<std::uint8_t> big(5000);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 7);
    bool sent = false;
    int reliable = 0, unreliable = 0;
    bool big_ok = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && !(big_ok && reliable == 10 && unreliable > 0)) {
        (*client)->poll(0, ce);
        (*server)->poll(0, se);
        for (const auto& e : se) {
            if (e.type == TransportEvent::Type::Connected) cp = e.peer;
            if (e.type == TransportEvent::Type::Received) {
                if (e.data.size() == big.size()) big_ok = e.data == big;
                else if (e.channel == Channel::Reliable) ++reliable;
                else ++unreliable;
            }
        }
        for (const auto& e : ce)
            if (e.type == TransportEvent::Type::Connected) client_connected = true;
        se.clear(), ce.clear();
        if (client_connected && !sent) {
            sent = true;
            for (std::uint8_t i = 0; i < 10; ++i) {
                (*client)->send(sp, Channel::Reliable, std::span(&i, 1));
                (*client)->send(sp, Channel::Unreliable, std::span(&i, 1));
            }
            (*client)->send(sp, Channel::Reliable, big); // fragmented by ENet
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(cp != 0);
    CHECK(client_connected);
    CHECK(reliable == 10);
    CHECK(unreliable > 0);
    CHECK(big_ok);
    CHECK((*client)->stats(sp).bytes_sent > 5000);
    CHECK_FALSE(parse_address("example.org:99999").ok());
    const auto addr = parse_address("10.0.0.2");
    REQUIRE(addr.ok());
    CHECK(addr->second == kDefaultPort);
}

namespace {
// Connects a UDP client to a fresh loopback server, stalls the whole "process" (neither side polls)
// for `stall` with a reliable packet outstanding, then reports whether the link survived.
bool udp_survives_stall(UdpOptions client_options, std::chrono::milliseconds stall, std::uint64_t salt) {
    const auto port = static_cast<std::uint16_t>(
        43000 + ((std::chrono::steady_clock::now().time_since_epoch().count() ^ static_cast<std::int64_t>(salt * 7919)) % 2000));
    UdpOptions so;
    so.port = port;
    so.bind_address = "127.0.0.1";
    auto server = create_udp_transport(so);
    REQUIRE(server.ok());
    auto client = create_udp_transport(client_options);
    REQUIRE(client.ok());
    const PeerId sp = (*client)->connect("127.0.0.1", port).value();
    std::vector<TransportEvent> se, ce;
    bool up = false;
    for (int i = 0; i < 500 && !up; ++i) {
        (*client)->poll(0, ce);
        (*server)->poll(0, se);
        for (const auto& e : ce) up = up || e.type == TransportEvent::Type::Connected;
        ce.clear(), se.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(up);
    const std::uint8_t byte = 1;
    (*client)->send(sp, Channel::Reliable, std::span(&byte, 1));
    (*client)->poll(0, ce); // flushes: the packet is now unacknowledged on the wire
    std::this_thread::sleep_for(stall);
    bool dropped = false;
    int received_after = 0;
    for (int i = 0; i < 200; ++i) {
        (*client)->poll(0, ce);
        (*server)->poll(0, se);
        for (const auto& e : ce) dropped = dropped || e.type == TransportEvent::Type::Disconnected;
        for (const auto& e : se) received_after += e.type == TransportEvent::Type::Received ? 1 : 0;
        ce.clear(), se.clear();
        if (dropped || received_after > 0) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return !dropped && received_after > 0;
}
} // namespace

TEST_CASE("udp transport: one address can hold only max_peers_per_address server peers (ADR-1270)") {
    const auto port = static_cast<std::uint16_t>(45000 + (std::chrono::steady_clock::now().time_since_epoch().count() % 2000));
    UdpOptions so;
    so.port = port;
    so.bind_address = "127.0.0.1";
    so.max_peers_per_address = 1;
    auto server = create_udp_transport(so);
    REQUIRE(server.ok());
    auto first = create_udp_transport({});
    auto second = create_udp_transport({});
    REQUIRE(first.ok());
    REQUIRE(second.ok());
    (void)(*first)->connect("127.0.0.1", port).value();
    std::vector<TransportEvent> se, fe, ce;
    int accepted = 0;
    bool first_up = false;
    // ENet reports the client connected when the server's verify arrives, and the server only when
    // the client's acknowledgement of it arrives a poll later, so wait for both sides.
    for (int i = 0; i < 500 && !(first_up && accepted > 0); ++i) {
        (*first)->poll(0, fe);
        (*server)->poll(0, se);
        for (const auto& e : fe) first_up = first_up || e.type == TransportEvent::Type::Connected;
        for (const auto& e : se) accepted += e.type == TransportEvent::Type::Connected ? 1 : 0;
        fe.clear(), se.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(first_up);
    CHECK(accepted == 1);
    // A second connection from the same address is not accepted while the first is up.
    (void)(*second)->connect("127.0.0.1", port).value();
    bool second_up = false;
    for (int i = 0; i < 250; ++i) {
        (*first)->poll(0, fe);
        (*second)->poll(0, ce);
        (*server)->poll(0, se);
        for (const auto& e : ce) second_up = second_up || e.type == TransportEvent::Type::Connected;
        for (const auto& e : se) accepted += e.type == TransportEvent::Type::Connected ? 1 : 0;
        fe.clear(), ce.clear(), se.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_FALSE(second_up);
    CHECK(accepted == 1);
}

TEST_CASE("udp transport: a frame longer than connect_timeout does not drop the peer (ADR-0497)") {
    // Before ADR-0497 ENet's minimum and maximum timeouts were both connect_timeout, and ENet checks
    // them before it reads waiting acknowledgements: one 5 s frame on a slow machine killed every
    // in-editor client. Now only a stall beyond peer_timeout drops the peer.
    UdpOptions tolerant;
    tolerant.connect_timeout = 0.2;
    tolerant.peer_timeout = 10.0;
    CHECK(udp_survives_stall(tolerant, std::chrono::milliseconds(900), 1));
    UdpOptions strict;
    strict.connect_timeout = 0.2;
    strict.peer_timeout = 0.4; // shorter than the stall: dropped, as documented
    CHECK_FALSE(udp_survives_stall(strict, std::chrono::milliseconds(900), 2));
}

// ---- sessions ---------------------------------------------------------------------------------

TEST_CASE("session: offline scripts see an authoritative local world") {
    Peer p;
    p.tick();
    CHECK(role_of(p.scene) == Role::Offline);
    CHECK(p.find("offline:true:0") != scene::kNullEntity);
    const Entity player = p.find("Player"); // the template is the player when offline
    REQUIRE(player != scene::kNullEntity);
    CHECK(has_authority(p.scene, player));
    CHECK(is_local(p.scene, player));
    REQUIRE(set_var(p.scene, player, "score", json::Value(3.0)).ok());
    CHECK(get_var(p.scene, player, "score").as_number() == 3.0);
    CHECK_FALSE(set_var(p.scene, player, std::string(100, 'k'), json::Value(1.0)).ok());
    CHECK_FALSE(set_var(p.scene, player, "big", json::Value(std::string(kMaxVarBytes + 1, 'x'))).ok());
    p.input.set_key("D", true);
    for (int i = 0; i < 30; ++i) p.tick();
    CHECK(p.position(player).x > 1.5f);
}

// A first-person player template on a floor, saved once like arena_file.
fs::Path first_person_file() {
    static const fs::Path f = [] {
        register_all();
        Scene s;
        const Entity floor = s.create("Floor");
        s.world().get<Transform>(floor)->position = {0, -0.5f, 0};
        s.world().add<physics::RigidBodyComponent>(floor).type = physics::BodyType::Static;
        s.world().add<physics::ColliderComponent>(floor).size = {60, 1, 60};
        const Entity player = s.create("Player");
        s.world().add<NetworkIdentityComponent>(player).player_template = true;
        auto& fp = s.world().add<script::FirstPersonMovementComponent>(player);
        fp.head_bob = 0;
        fp.sway = 0;
        s.update_transforms();
        const fs::Path file = script_dir() / "first_person.vscene";
        REQUIRE(s.save_file(file).ok());
        return file;
    }();
    return f;
}

TEST_CASE("session: mouse look on a client turns its first-person character on the server (ADR-1272)") {
    ServerOptions so;
    so.input_buffer = 1; // merge aggressively: merged frames must keep every frame's motion
    Session s(first_person_file(), so);
    LinkConditions lossy;
    lossy.latency_ms = 30;
    lossy.jitter_ms = 15;
    lossy.loss = 0.05f;
    lossy.seed = 11;
    NetClient& a = s.add_client("alice", lossy);
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    const Entity local = a.local_player();
    REQUIRE(pa.scene.world().alive(local));
    REQUIRE(s.server->clients().size() == 1);
    const Entity remote = s.server_player(s.server->clients()[0].id);
    REQUIRE(s.server_peer.scene.world().alive(remote));
    const auto yaw = [](Scene& sc, Entity e) { return sc.world().get<script::FirstPersonMovementComponent>(e)->yaw; };
    const float start = yaw(s.server_peer.scene, remote);
    // 250 frames of uneven motion, 3..9 px right each, then the link settles.
    float x = 0;
    for (int i = 0; i < 250; ++i) {
        x += static_cast<float>(3 + (i * 7) % 7);
        pa.input.set_mouse_position({x, 0});
        s.step();
    }
    s.step(90);
    const float client_yaw = yaw(pa.scene, local);
    CHECK(std::abs(client_yaw - start) > 30.0f); // it did turn
    const float diff = std::remainder(yaw(s.server_peer.scene, remote) - client_yaw, 360.0f);
    CHECK(std::abs(diff) < 0.5f);
    CHECK(s.server->client_diagnostics().at(0).input_merges > 0);
}

namespace {
struct TickDrift {
    float position{0}, yaw{0}, moved{0}, turned{0};
    std::uint64_t holds{0}, merges{0}; // server input holds and merges during the run
};
// A 144 Hz client walks and turns with the right stick (dt-scaled look) against a 30 Hz server,
// then lets go; how far apart the client's and the server's view of the character end up.
TickDrift drift_at_mismatched_rates(bool fixed_frames) {
    Session s(first_person_file(), ServerOptions{});
    NetClient& a = s.add_client("alice");
    Peer& pa = *s.peers[0];
    s.server_peer.sim.fixed_frames = fixed_frames;
    pa.sim.fixed_frames = fixed_frames;
    s.step(60);
    REQUIRE(a.connected());
    const Entity local = a.local_player();
    const Entity remote = s.server_player(s.server->clients()[0].id);
    REQUIRE(pa.scene.world().alive(local));
    REQUIRE(s.server_peer.scene.world().alive(remote));
    const std::uint64_t holds0 = s.server->client_diagnostics().at(0).input_holds;
    const std::uint64_t merges0 = s.server->client_diagnostics().at(0).input_merges;
    const auto yaw = [](Scene& sc, Entity e) { return sc.world().get<script::FirstPersonMovementComponent>(e)->yaw; };
    const math::Vec3 start = s.server_peer.position(remote);
    const float start_yaw = yaw(s.server_peer.scene, remote);
    const int stick = gameplay::gamepad_axis_index("RightX");
    // Four seconds on one clock: the client renders at 144 Hz, the server at 30 Hz.
    double t = 0, next_client = 0, next_server = 0;
    while (t < 4.0) {
        const bool held = t < 2.0;
        pa.input.set_key("W", held);
        pa.input.set_gamepad_axis(0, stick, held ? 0.5f : 0.0f);
        if (next_server <= next_client) {
            s.server_peer.sim.tick(s.server_peer.scene, 1.0f / 30.0f);
            s.server_peer.input.end_frame();
            t = next_server;
            next_server += 1.0 / 30.0;
        } else {
            pa.sim.tick(pa.scene, 1.0f / 144.0f);
            pa.input.end_frame();
            t = next_client;
            next_client += 1.0 / 144.0;
        }
    }
    TickDrift d;
    d.holds = s.server->client_diagnostics().at(0).input_holds - holds0;
    d.merges = s.server->client_diagnostics().at(0).input_merges - merges0;
    d.position = math::length(pa.position(local) - s.server_peer.position(remote));
    d.yaw = std::abs(std::remainder(yaw(pa.scene, local) - yaw(s.server_peer.scene, remote), 360.0f));
    d.moved = math::length(s.server_peer.position(remote) - start);
    d.turned = std::abs(std::remainder(yaw(s.server_peer.scene, remote) - start_yaw, 360.0f));
    return d;
}
} // namespace

TEST_CASE("session: on fixed frames a 144 Hz client and a 30 Hz server agree on dt-scaled input (X6, ADR-2613, ADR-2614)") {
    const TickDrift fixed = drift_at_mismatched_rates(true);
    const TickDrift frames = drift_at_mismatched_rates(false);
    MESSAGE("fixed frames: " << fixed.position << " m, " << fixed.yaw << " deg apart after " << fixed.moved << " m, "
                             << fixed.turned << " deg, " << fixed.holds << " holds, " << fixed.merges
                             << " merges; per rendered frame: " << frames.position << " m, " << frames.yaw << " deg apart, "
                             << frames.holds << " holds, " << frames.merges << " merges");
    CHECK(fixed.moved > 1.0f); // it did walk and turn
    CHECK(fixed.turned > 10.0f);
    CHECK(fixed.merges == 0); // one input frame per server frame: nothing to catch up on
    CHECK(fixed.position < 0.05f);
    // The client sends the view its frame produced (ADR-2614): a held frame keeps that view
    // instead of turning one more frame (up to 1.25 deg each before), so the look agrees.
    CHECK(fixed.yaw < 0.05f);
    // Stepping per rendered frame, the server merges the 144 Hz client's frames to keep up.
    CHECK(frames.merges > 100);
}

// A first-person character with a Jolt character controller, for state the client cannot
// predict (ADR-2615).
fs::Path first_person_character_file() {
    static const fs::Path f = [] {
        register_all();
        Scene s;
        const Entity floor = s.create("Floor");
        s.world().get<Transform>(floor)->position = {0, -0.5f, 0};
        s.world().add<physics::RigidBodyComponent>(floor).type = physics::BodyType::Static;
        s.world().add<physics::ColliderComponent>(floor).size = {200, 1, 200};
        const Entity player = s.create("Player");
        s.world().add<NetworkIdentityComponent>(player).player_template = true;
        s.world().add<physics::CharacterControllerComponent>(player);
        auto& fp = s.world().add<script::FirstPersonMovementComponent>(player);
        fp.head_bob = 0;
        fp.sway = 0;
        s.update_transforms();
        const fs::Path file = script_dir() / "first_person_character.vscene";
        REQUIRE(s.save_file(file).ok());
        return file;
    }();
    return f;
}

struct LaunchResult {
    std::uint64_t corrections{0};      // position reconciliations during the flight
    std::uint64_t velocity_corrections{0};
    float worst_error{0};              // largest acknowledged position error (m)
    float rose{0};                     // highest the server's character rose (m)
    float final_gap{0};                // client vs server position once both landed (m)
};

// The server alone launches the walking character upward (a jump pad only it runs); the client
// predicts walking on the floor until acknowledgements tell it otherwise.
LaunchResult launch_over_link(bool reconcile_velocity) {
    Session s(first_person_character_file(), ServerOptions{});
    LinkConditions link;
    link.latency_ms = 50;
    link.jitter_ms = 5;
    link.seed = 41;
    NetClient& a = s.add_client("alice", link, "arena", [&](ClientOptions& o) { o.reconcile_velocity = reconcile_velocity; });
    s.step(90);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    const Entity local = a.local_player();
    const Entity remote = s.server_player(s.server->clients()[0].id);
    REQUIRE(pa.scene.world().alive(local));
    REQUIRE(s.server_peer.scene.world().alive(remote));
    pa.input.set_key("W", true);
    s.step(60);
    const std::uint64_t before = a.diagnostics().corrections;
    const float floor_y = s.server_peer.position(remote).y;
    gameplay::correct_velocity(s.server_peer.scene, remote, {0, 7.0f, 0});
    LaunchResult r;
    for (int i = 0; i < 120; ++i) {
        s.step();
        r.rose = std::max(r.rose, s.server_peer.position(remote).y - floor_y);
        r.worst_error = std::max(r.worst_error, a.diagnostics().prediction_error);
    }
    r.corrections = a.diagnostics().corrections - before;
    r.velocity_corrections = a.diagnostics().velocity_corrections;
    pa.input.set_key("W", false);
    s.step(90);
    r.final_gap = math::length(pa.position(local) - s.server_peer.position(remote));
    return r;
}

TEST_CASE("session: the client reconciles velocity, not only position, after a server-only launch (X6, ADR-2615)") {
    const LaunchResult full = launch_over_link(true);
    const LaunchResult position_only = launch_over_link(false);
    MESSAGE("velocity too: " << full.corrections << " position corrections, " << full.velocity_corrections
                             << " velocity corrections, worst " << full.worst_error << " m, final gap " << full.final_gap
                             << " m; position only: " << position_only.corrections << " corrections, worst "
                             << position_only.worst_error << " m, final gap " << position_only.final_gap << " m; rose "
                             << full.rose << " m");
    CHECK(full.rose > 1.5f); // the launch happened
    CHECK(full.velocity_corrections >= 1);
    CHECK(position_only.velocity_corrections == 0);
    // Correcting the velocity once lets prediction follow the flight; correcting position alone
    // has to chase it every acknowledgement, and errs further each time.
    CHECK(full.corrections * 2 < position_only.corrections);
    CHECK(full.worst_error < position_only.worst_error);
    CHECK(full.final_gap < 0.05f);
}

TEST_CASE("session: a client's wheel and pointer position reach the server (ADR-1459)") {
    ServerOptions so;
    so.input_buffer = 1; // merged frames must keep every frame's scrolling
    Session s(first_person_file(), so);
    LinkConditions lossy;
    lossy.latency_ms = 30;
    lossy.jitter_ms = 15;
    lossy.loss = 0.05f;
    lossy.seed = 23;
    NetClient& a = s.add_client("alice", lossy);
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    REQUIRE(s.server->clients().size() == 1);
    const Entity remote = s.server_player(s.server->clients()[0].id);
    auto* routing = s.server_peer.scene.world().resource<gameplay::InputRouting>();
    REQUIRE(routing);
    const auto remote_input = [&] { return routing->route(remote, nullptr); };
    REQUIRE(remote_input() != nullptr);
    CHECK(remote_input()->mouse_wheel() == 0.0f);
    CHECK(remote_input()->mouse_position() == math::Vec2{0, 0});
    // 200 frames: the pointer wanders and the wheel turns unevenly in both directions.
    float sent = 0, received = 0;
    for (int i = 0; i < 200; ++i) {
        pa.input.set_mouse_position({100.0f + static_cast<float>(i), 50.0f + static_cast<float>(i % 13)});
        const float notches = (i % 5 == 0) ? 1.0f : (i % 7 == 0 ? -2.0f : (i % 11 == 0 ? 0.5f : 0.0f));
        pa.input.add_mouse_wheel(notches);
        sent += notches;
        s.step();
        received += remote_input()->mouse_wheel();
    }
    for (int i = 0; i < 90; ++i) {
        s.step();
        received += remote_input()->mouse_wheel();
    }
    CHECK(sent != 0.0f);
    CHECK(received == doctest::Approx(sent)); // nothing lost to loss or merging, nothing repeated
    CHECK(remote_input()->mouse_wheel() == 0.0f); // a held tick does not scroll again
    CHECK(remote_input()->mouse_position() == math::Vec2{299, 50 + 199 % 13}); // the last position
    CHECK(s.server->client_diagnostics().at(0).input_merges > 0);
    CHECK(s.server->client_diagnostics().at(0).violations == 0);
}

TEST_CASE("session: a client's touches and typed text reach the server (ADR-1465)") {
    ServerOptions so;
    so.input_buffer = 1; // merged frames must keep every frame's typing
    Session s(first_person_file(), so);
    LinkConditions lossy;
    lossy.latency_ms = 30;
    lossy.jitter_ms = 15;
    lossy.loss = 0.05f;
    lossy.seed = 29;
    NetClient& a = s.add_client("alice", lossy);
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    REQUIRE(s.server->clients().size() == 1);
    const Entity remote = s.server_player(s.server->clients()[0].id);
    auto* routing = s.server_peer.scene.world().resource<gameplay::InputRouting>();
    REQUIRE(routing);
    const auto remote_input = [&] { return routing->route(remote, nullptr); };
    REQUIRE(remote_input() != nullptr);
    CHECK(remote_input()->touch_count() == 0);
    CHECK(remote_input()->text_input().empty());
    // Two fingers drag while the player types a line with multi-byte characters, one piece a frame.
    const std::vector<std::string> pieces{"h", "é", "llo", " ", "wörld", " ", "\xe2\x9c\x93", "!"};
    std::string sent, received;
    for (int i = 0; i < 120; ++i) {
        const float fi = static_cast<float>(i);
        pa.input.set_touches({{7, {10.0f + fi, 20.0f}, 0.5f}, {9, {300.0f, 40.0f + fi}, 1.0f}});
        if (i % 9 == 0 && static_cast<std::size_t>(i / 9) < pieces.size()) {
            pa.input.add_text(pieces[static_cast<std::size_t>(i / 9)]);
            sent += pieces[static_cast<std::size_t>(i / 9)];
        }
        s.step();
        received += std::string(remote_input()->text_input());
    }
    for (int i = 0; i < 90; ++i) {
        s.step();
        received += std::string(remote_input()->text_input());
    }
    CHECK(sent == "héllo wörld \xe2\x9c\x93!");
    CHECK(received == sent); // nothing lost to loss or merging, nothing typed twice
    CHECK(remote_input()->text_input().empty()); // a held tick types nothing
    REQUIRE(remote_input()->touch_count() == 2); // fingers stay down until the client lifts them
    CHECK(remote_input()->touch(0).id == 7);
    CHECK(remote_input()->touch(0).position == math::Vec2{129, 20});
    CHECK(remote_input()->touch(0).pressure == doctest::Approx(0.5f));
    CHECK(remote_input()->touch(1).id == 9);
    CHECK(remote_input()->touch(1).position == math::Vec2{300, 159});
    CHECK(remote_input()->touch(2).id == 0);
    pa.input.set_touches({});
    s.step(30);
    CHECK(remote_input()->touch_count() == 0);
    CHECK(s.server->client_diagnostics().at(0).input_merges > 0);
    CHECK(s.server->client_diagnostics().at(0).violations == 0);
}

TEST_CASE("session: an IME composition reaches the server and clears on commit") {
    Session s(first_person_file(), ServerOptions{});
    NetClient& a = s.add_client("alice");
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    const Entity remote = s.server_player(s.server->clients()[0].id);
    auto* routing = s.server_peer.scene.world().resource<gameplay::InputRouting>();
    REQUIRE(routing);
    const auto remote_input = [&] { return routing->route(remote, nullptr); };
    CHECK(remote_input()->text_composition().empty());
    // A kana reading with the cursor after its first character (3 bytes in).
    pa.input.set_composition("\xe3\x81\xab\xe3\x81\xbb\xe3\x82\x93", 3); // にほん
    s.step(10);
    CHECK(remote_input()->text_composition() == "\xe3\x81\xab\xe3\x81\xbb\xe3\x82\x93");
    CHECK(remote_input()->text_composition_cursor() == 3);
    CHECK(remote_input()->text_input().empty()); // composing is not typing
    s.step(10);
    CHECK(remote_input()->text_composition_cursor() == 3); // held while it lasts
    // Conversion commits the text and ends the composition in the same frame.
    pa.input.set_composition("");
    pa.input.add_text("\xe6\x97\xa5\xe6\x9c\xac"); // 日本
    std::string received;
    for (int i = 0; i < 10; ++i) {
        s.step();
        received += std::string(remote_input()->text_input());
    }
    CHECK(received == "\xe6\x97\xa5\xe6\x9c\xac");
    CHECK(remote_input()->text_composition().empty());
    // An over-long reading is cut at a character boundary; a cursor past it sits at its end.
    std::string longer;
    for (int i = 0; i < 60; ++i) longer += "\xc3\xa9"; // 120 bytes
    longer += longer;                                   // 240 bytes
    pa.input.set_composition(longer, longer.size());
    s.step(10);
    CHECK(remote_input()->text_composition() == longer.substr(0, 128));
    CHECK(remote_input()->text_composition_cursor() == 128);
    CHECK(s.server->client_diagnostics().at(0).violations == 0);
}

TEST_CASE("session: touches and text are clamped before they are sent (ADR-1465)") {
    Session s(first_person_file(), ServerOptions{});
    NetClient& a = s.add_client("alice");
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    const Entity remote = s.server_player(s.server->clients()[0].id);
    auto* routing = s.server_peer.scene.world().resource<gameplay::InputRouting>();
    REQUIRE(routing);
    const auto remote_input = [&] { return routing->route(remote, nullptr); };
    std::vector<gameplay::Touch> many;
    for (std::uint64_t i = 0; i < 14; ++i) many.push_back({i + 1, {1e9f, -5.0f}, 7.0f});
    pa.input.set_touches(many);
    std::string received;
    pa.input.add_text("ok\xff\xfe tail"); // invalid UTF-8: only the valid start is sent
    for (int i = 0; i < 11; ++i) {
        s.step();
        received += std::string(remote_input()->text_input());
    }
    CHECK(received == "ok");
    REQUIRE(remote_input()->touch_count() == 10); // ten fingers at most
    CHECK(remote_input()->touch(9).id == 10);
    CHECK(remote_input()->touch(0).position == math::Vec2{65536, -5}); // clamped like the pointer
    CHECK(remote_input()->touch(0).pressure == 1.0f);
    // A frame carries at most 64 bytes, cut at a character boundary; the rest follows in the
    // next frames, so a paste arrives whole and in order.
    std::string longer;
    for (int i = 0; i < 40; ++i) longer += "\xc3\xa9"; // 80 bytes of 'é'
    pa.input.add_text(longer);
    received.clear();
    for (int i = 0; i < 11; ++i) {
        s.step();
        received += std::string(remote_input()->text_input());
    }
    CHECK(received == longer);
    std::string paste;
    for (int i = 0; i < 100; ++i) paste += "line " + std::to_string(i) + " \xe2\x82\xac\n"; // ~1.1 KB with euro signs
    pa.input.add_text(paste);
    received.clear();
    for (int i = 0; i < 40; ++i) {
        s.step();
        received += std::string(remote_input()->text_input());
    }
    CHECK(received == paste);
    CHECK(s.server->client_diagnostics().at(0).violations == 0);
}

TEST_CASE("session: the message rate limit holds per second on a server running at 30 fps (ADR-1273)") {
    ServerOptions so;
    so.message_rate = 20;
    Session s(so);
    NetClient& a = s.add_client("alice");
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    // The client runs at 60 fps and sends 15 messages a second (under the limit of 20) for eight
    // seconds; the server ticks once per two client frames with twice the dt.
    for (int i = 0; i < 480; ++i) {
        if (i % 4 == 0) REQUIRE(a.send("ping", json::Value(1.0)).ok());
        if (i % 2 == 0) {
            s.server_peer.sim.tick(s.server_peer.scene, 2 * kDt);
            s.server_peer.input.end_frame();
        }
        pa.tick();
    }
    REQUIRE(s.server->client_diagnostics().size() == 1);
    CHECK(s.server->client_diagnostics()[0].violations == 0);
    CHECK(a.connected());
}

TEST_CASE("session: two clients over a lossy, delayed link play together") {
    Session s;
    LinkConditions lossy;
    lossy.latency_ms = 40;
    lossy.jitter_ms = 10;
    lossy.loss = 0.05f;
    lossy.seed = 7;
    NetClient& a = s.add_client("alice", lossy);
    NetClient& b = s.add_client("bob");
    s.step(60);
    REQUIRE(a.connected());
    REQUIRE(b.connected());
    CHECK(a.local_id() != b.local_id());
    REQUIRE(s.server->clients().size() == 2);
    CHECK(s.server_peer.find("Player") == scene::kNullEntity); // the template is parked
    CHECK(s.server_peer.find("server:true:2") != scene::kNullEntity);
    CHECK(s.server_peer.find("fields:true:2") != scene::kNullEntity);

    Peer& pa = *s.peers[0];
    Peer& pb = *s.peers[1];
    CHECK(pa.find("client:false:2") != scene::kNullEntity);
    CHECK(a.clients().size() == 2);
    CHECK(b.clients().size() == 2);
    const Entity a_local = a.local_player();
    const Entity b_local = b.local_player();
    REQUIRE(!a_local.is_null());
    REQUIRE(!b_local.is_null());
    CHECK(is_local(pa.scene, a_local));
    CHECK_FALSE(has_authority(pa.scene, a_local));
    // Each client sees the other's player as a proxy.
    Entity a_view_of_b, b_view_of_a;
    for (const auto& c : a.clients())
        if (c.id == b.local_id()) a_view_of_b = c.player;
    for (const auto& c : b.clients())
        if (c.id == a.local_id()) b_view_of_a = c.player;
    REQUIRE(!a_view_of_b.is_null());
    REQUIRE(!b_view_of_a.is_null());
    CHECK_FALSE(is_local(pa.scene, a_view_of_b));
    REQUIRE(pa.scene.children(a_local).size() == 1); // the hierarchy came along
    CHECK(pa.scene.world().get<scene::Name>(pa.scene.children(a_local)[0])->value == "Badge");
    CHECK(pa.find("Player") == scene::kNullEntity);

    const Entity srv_a = s.server_player(a.local_id());
    const Entity srv_b = s.server_player(b.local_id());
    REQUIRE(!srv_a.is_null());
    const math::Vec3 start_a = s.server_peer.position(srv_a);
    CHECK(horizontal(start_a, s.server_peer.position(srv_b)) > 1.0f); // spawned apart

    // Alice holds D for two seconds: her input drives her player on the server only.
    pa.input.set_key("D", true);
    s.step(120);
    const math::Vec3 moved_a = s.server_peer.position(srv_a);
    CHECK(moved_a.x - start_a.x > 5.0f);
    CHECK(horizontal(s.server_peer.position(srv_b), s.server_peer.position(srv_b)) < 1e-4f);
    // Prediction: alice's own view is ahead of (not behind) the server by about her latency.
    CHECK(pa.position(a_local).x >= moved_a.x - 0.4f);
    CHECK(horizontal(pa.position(a_local), moved_a) < 1.0f);
    // Bob sees alice moving (interpolated ~0.1 s behind plus latency).
    CHECK(pb.position(b_view_of_a).x - start_a.x > 4.0f);
    pa.input.set_key("D", false);
    s.step(60);
    // At rest everything converges.
    const math::Vec3 rest_a = s.server_peer.position(srv_a);
    CHECK(horizontal(pa.position(a_local), rest_a) < 0.1f);
    CHECK(horizontal(pb.position(b_view_of_a), rest_a) < 0.1f);
    CHECK(a.diagnostics().rtt_ms > 40.0f);
    CHECK(a.diagnostics().snapshots_received > 30);
    CHECK(s.server->diagnostics().snapshots_sent > 60);

    // Replicated server objects: crates exist everywhere and proxies are not simulated.
    const Entity crate = pb.find("Crate 0");
    REQUIRE(crate != scene::kNullEntity);
    CHECK(pb.scene.world().get<physics::RigidBodyComponent>(crate)->type == physics::BodyType::Kinematic);
    CHECK(s.server_peer.scene.world().get<physics::RigidBodyComponent>(s.server_peer.find("Crate 0"))->type ==
          physics::BodyType::Dynamic);

    // Network variables: server writes, clients read; clients cannot write.
    REQUIRE(set_var(s.server_peer.scene, srv_a, "score", json::Value(5.0)).ok());
    s.step(20);
    CHECK(get_var(pb.scene, b_view_of_a, "score").as_number() == 5.0);
    CHECK(get_var(pa.scene, a_local, "score").as_number() == 5.0);
    CHECK_FALSE(set_var(pa.scene, a_local, "score", json::Value(99.0)).ok());
    // The relay script counted joins in a variable on a non-networked entity (server only).
    CHECK(get_var(s.server_peer.scene, s.server_peer.find("Relay"), "joined").as_number() == 2.0);

    // Script messages: client -> server script -> that client only.
    REQUIRE(a.send("ping", json::Value(21.0)).ok());
    s.step(30);
    CHECK(pa.find("pong 42") != scene::kNullEntity);
    CHECK(pb.find("pong 42") == scene::kNullEntity);
    // Server broadcast reaches everyone.
    REQUIRE(s.server->send("pong", json::Value(7.0)).ok());
    s.step(30);
    CHECK(pa.find("pong 7") != scene::kNullEntity);
    CHECK(pb.find("pong 7") != scene::kNullEntity);
    CHECK_FALSE(a.send("x", json::Value(std::string(kMaxMessageBytes + 10, 'x'))).ok());

    // Alice leaves: her player is despawned on the server and for bob.
    a.disconnect(0);
    s.step(30);
    CHECK(s.server->clients().size() == 1);
    CHECK_FALSE(s.server_peer.scene.world().alive(srv_a));
    CHECK_FALSE(pb.scene.world().alive(b_view_of_a));
    CHECK(b.clients().size() == 1);
}

TEST_CASE("session: a listen-server host plays alongside remote clients") {
    ServerOptions so;
    so.host_player = true;
    so.host_name = "  Hostess\n";
    Session s(so);
    s.step(1);
    // The host's character exists before anyone joins and is driven by the server's own input.
    const Entity host = s.server->local_player();
    REQUIRE(!host.is_null());
    CHECK(is_local(s.server_peer.scene, host));
    CHECK(has_authority(s.server_peer.scene, host));
    REQUIRE(s.server->clients().size() == 1);
    CHECK(s.server->clients()[0].id == kServerId);
    CHECK(s.server->clients()[0].name == "Hostess");
    CHECK(s.server->diagnostics().clients == 0); // network clients only
    CHECK(s.server_peer.find("server:true:1") != scene::kNullEntity);

    NetClient& a = s.add_client("alice");
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    REQUIRE(a.clients().size() == 2);
    Entity a_view_of_host;
    for (const auto& c : a.clients())
        if (c.id == kServerId) {
            CHECK(c.name == "Hostess");
            a_view_of_host = c.player;
        }
    REQUIRE(!a_view_of_host.is_null());
    CHECK_FALSE(is_local(pa.scene, a_view_of_host));
    CHECK(pa.find("client:false:2") != scene::kNullEntity);
    const Entity srv_a = s.server_player(a.local_id());
    REQUIRE(!srv_a.is_null());
    CHECK(horizontal(s.server_peer.position(srv_a), s.server_peer.position(host)) > 1.0f);

    // The host holds D: only the host's character moves, and alice sees it move.
    const math::Vec3 host_start = s.server_peer.position(host);
    const math::Vec3 a_start = s.server_peer.position(srv_a);
    s.server_peer.input.set_key("D", true);
    s.step(120);
    s.server_peer.input.set_key("D", false);
    const math::Vec3 host_moved = s.server_peer.position(host);
    CHECK(host_moved.x - host_start.x > 5.0f);
    CHECK(horizontal(s.server_peer.position(srv_a), a_start) < 1e-3f);
    s.step(30);
    const math::Vec3 host_rest = s.server_peer.position(host);
    CHECK(horizontal(pa.position(a_view_of_host), host_rest) < 0.1f);
    // Alice's input still drives only alice.
    pa.input.set_key("A", true);
    s.step(60);
    pa.input.set_key("A", false);
    CHECK(a_start.x - s.server_peer.position(srv_a).x > 2.0f);
    CHECK(horizontal(s.server_peer.position(host), host_rest) < 1e-3f);
    // The host's character survives clients leaving.
    a.disconnect(0);
    s.step(30);
    CHECK(s.server_peer.scene.world().alive(host));
    CHECK(s.server->clients().size() == 1);
}

std::size_t count_named(Scene& s, std::string_view name) {
    std::size_t n = 0;
    s.world().each<scene::Name>([&](Entity, scene::Name& nm) { n += nm.value == name; });
    return n;
}

TEST_CASE("session: a dropped client reconnects and gets its character back") {
    ServerOptions so;
    so.reconnect_grace = 5.0f;
    Session s(so);
    FlakyTransport* link = nullptr;
    NetClient& a = s.add_flaky_client("alice", link);
    NetClient& b = s.add_client("bob");
    s.step(60);
    REQUIRE(a.connected());
    REQUIRE(b.connected());
    Peer& pa = *s.peers[0];
    Peer& pb = *s.peers[1];
    const std::uint16_t a_id = a.local_id();
    const Entity srv_a = s.server_player(a_id);
    const Entity a_local = a.local_player();
    REQUIRE(!srv_a.is_null());
    REQUIRE(set_var(s.server_peer.scene, srv_a, "score", json::Value(7.0)).ok());
    pa.input.set_key("D", true);
    s.step(60);
    pa.input.set_key("D", false);
    s.step(20);
    const math::Vec3 before = s.server_peer.position(srv_a);

    SUBCASE("the server noticed the drop: the character is held, then reclaimed") {
        link->cut(true);
        s.step(5);
        CHECK(s.server->diagnostics().held_players == 1);
        CHECK(s.server->clients().size() == 1);              // bob only
        CHECK(s.server_peer.scene.world().alive(srv_a));     // still in the world, idle
        CHECK(b.clients().size() == 1);
        s.step(40);                                          // alice times out (0.5 s)
        CHECK_FALSE(a.connected());
        CHECK_FALSE(a.failed());
        CHECK(a.diagnostics().status.find("reconnecting") != std::string::npos);
        CHECK(horizontal(s.server_peer.position(srv_a), before) < 1e-3f);
    }
    SUBCASE("the server did not notice: the rejoin retires the stale connection") {
        link->cut(false);
        s.step(45);
        CHECK(s.server->clients().size() == 2);              // the server still thinks alice is there
        CHECK_FALSE(a.connected());
        CHECK_FALSE(a.failed());
    }
    link->down = false;
    s.step(60);
    REQUIRE(a.connected());
    CHECK(a.local_id() == a_id);
    CHECK(a.diagnostics().reconnects == 1);
    CHECK(a.diagnostics().status.find("reconnected") != std::string::npos);
    CHECK(s.server->diagnostics().held_players == 0);
    REQUIRE(s.server->clients().size() == 2);
    CHECK(s.server_player(a_id) == srv_a);                  // the same character, not a new one
    CHECK(a.local_player() == a_local);                     // and the same local entity
    CHECK(count_named(pa.scene, "alice") == 1);
    CHECK(count_named(s.server_peer.scene, "alice") == 1);
    CHECK(count_named(pb.scene, "alice") == 1);
    CHECK(a.clients().size() == 2);
    CHECK(get_var(pa.scene, a_local, "score").as_number() == 7.0);
    CHECK(horizontal(pa.position(a_local), before) < 0.2f);
    // Input flows again after the rejoin.
    pa.input.set_key("D", true);
    s.step(60);
    pa.input.set_key("D", false);
    s.step(30);
    CHECK(s.server_peer.position(srv_a).x - before.x > 2.0f);
    CHECK(horizontal(pa.position(a_local), s.server_peer.position(srv_a)) < 0.1f);
    CHECK(s.server->diagnostics().rejected_messages == 0);
}

TEST_CASE("session: held characters expire, and leaving on purpose is immediate") {
    ServerOptions so;
    so.reconnect_grace = 1.0f;
    Session s(so);
    FlakyTransport* link = nullptr;
    NetClient& a = s.add_flaky_client("alice", link);
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    const std::uint16_t old_id = a.local_id();
    const Entity srv_a = s.server_player(old_id);
    const Entity old_local = a.local_player();
    link->cut(true);
    s.step(90); // past the 1 s grace
    CHECK(s.server->diagnostics().held_players == 0);
    CHECK_FALSE(s.server_peer.scene.world().alive(srv_a));
    // Back within the client's window but after the grace: a fresh player, old copies pruned.
    link->down = false;
    s.step(60);
    REQUIRE(a.connected());
    CHECK(a.local_id() != old_id);
    CHECK_FALSE(pa.scene.world().alive(old_local));
    REQUIRE(!a.local_player().is_null());
    CHECK(is_local(pa.scene, a.local_player()));
    CHECK(count_named(pa.scene, "alice") == 1);
    CHECK(count_named(s.server_peer.scene, "alice") == 1);
    // A client that never gets back fails once its window is over.
    link->cut(true);
    s.step(60 * 4);
    CHECK(a.failed());
    CHECK(a.diagnostics().status.find("could not reconnect") != std::string::npos);
    CHECK(s.server->diagnostics().held_players == 0); // grace (1 s) ran out on the server too
    // Saying goodbye releases the character at once.
    NetClient& b = s.add_client("bob");
    s.step(30);
    REQUIRE(b.connected());
    const Entity srv_b = s.server_player(b.local_id());
    b.disconnect(0);
    s.step(2);
    CHECK(s.server->diagnostics().held_players == 0);
    CHECK_FALSE(s.server_peer.scene.world().alive(srv_b));
}

TEST_CASE("session: gamepad sticks and buttons reach the server's scripts") {
    Session s;
    LinkConditions lossy;
    lossy.latency_ms = 30;
    lossy.loss = 0.1f;
    lossy.seed = 3;
    NetClient& a = s.add_client("pad", lossy);
    s.step(60);
    REQUIRE(a.connected());
    Peer& pa = *s.peers[0];
    const Entity srv = s.server_player(a.local_id());
    REQUIRE(!srv.is_null());
    const math::Vec3 start = s.server_peer.position(srv);
    // Half tilt to the left for one second: about half speed (4 m/s * 0.5).
    pa.input.set_gamepad_axis(0, gameplay::gamepad_axis_index("LeftX"), -0.6f);
    s.step(60);
    const float moved = start.x - s.server_peer.position(srv).x;
    CAPTURE(moved);
    CHECK(moved == doctest::Approx(2.0f).epsilon(0.2));
    pa.input.set_gamepad_axis(0, gameplay::gamepad_axis_index("LeftX"), 0.0f);
    s.step(30);
    // Three taps of South: each press edge is seen once by the server despite packet loss and
    // the input redundancy that repeats frames.
    for (int i = 0; i < 3; ++i) {
        pa.input.set_gamepad_button(0, gameplay::gamepad_button_index("South"), true);
        s.step(6);
        pa.input.set_gamepad_button(0, gameplay::gamepad_button_index("South"), false);
        s.step(6);
    }
    s.step(30);
    CHECK(get_var(s.server_peer.scene, srv, "jumps").as_number() == 3);
    CHECK(s.server->diagnostics().rejected_messages == 0);
}

TEST_CASE("session: handshake validation and server capacity") {
    ServerOptions so;
    so.max_clients = 1;
    Session s(so);
    NetClient& wrong = s.add_client("eve", {}, "another-game");
    s.step(20);
    CHECK(wrong.failed());
    CHECK(wrong.diagnostics().status.find("rejected") != std::string::npos);
    CHECK(s.server->clients().empty());

    NetClient& first = s.add_client("first");
    s.step(20);
    REQUIRE(first.connected());
    NetClient& second = s.add_client("second");
    s.step(20);
    CHECK(second.failed());
    CHECK(second.diagnostics().status.find("full") != std::string::npos);
    CHECK(s.server->clients().size() == 1);
    CHECK(first.connected());
}

TEST_CASE("session: a peer that never sends hello is disconnected after hello_timeout (ADR-1269)") {
    ServerOptions so;
    so.hello_timeout = 0.5f;
    Session s(so);
    auto silent = s.network.endpoint();
    const PeerId sp = silent->connect("memory", 7777).value();
    (void)sp;
    std::vector<TransportEvent> ev;
    silent->poll(0, ev);
    s.step(2);
    silent->poll(0, ev);
    CHECK(s.server->diagnostics().pending_peers == 1);
    // A real client joining meanwhile is unaffected.
    NetClient& good = s.add_client("good");
    s.step(20); // about a third of a second: still within the timeout
    REQUIRE(good.connected());
    CHECK(s.server->diagnostics().pending_peers == 1);
    bool dropped = false;
    for (int i = 0; i < 40 && !dropped; ++i) {
        s.step(1);
        silent->poll(0, ev);
        for (const auto& e : ev) dropped |= e.type == TransportEvent::Type::Disconnected;
    }
    CHECK(dropped);
    const NetDiagnostics d = s.server->diagnostics();
    CHECK(d.pending_peers == 0);
    CHECK(d.hello_timeouts == 1);
    CHECK(d.clients == 1);
    s.step(60);
    CHECK(good.connected()); // welcomed clients never time out this way

    // 0 turns the timeout off.
    ServerOptions patient;
    patient.hello_timeout = 0;
    Session p(patient);
    auto idle = p.network.endpoint();
    (void)idle->connect("memory", 7777).value();
    std::vector<TransportEvent> iev;
    idle->poll(0, iev);
    p.step(120);
    idle->poll(0, iev);
    CHECK(p.server->diagnostics().pending_peers == 1);
    CHECK(p.server->diagnostics().hello_timeouts == 0);
}

TEST_CASE("session: malformed and abusive client traffic is dropped, then kicked") {
    ServerOptions so;
    so.max_violations = 5;
    Session s(so);
    NetClient& good = s.add_client("good");
    s.step(20);
    REQUIRE(good.connected());

    // A raw endpoint whose first message is garbage, then a truncated hello: refused.
    auto junk = s.network.endpoint();
    const PeerId jp = junk->connect("memory", 7777).value();
    std::vector<TransportEvent> jev;
    junk->poll(0, jev);
    s.step(2);
    const std::uint8_t garbage[5] = {0xFF, 1, 2, 3, 4};
    junk->send(jp, Channel::Reliable, garbage);
    const std::uint8_t short_hello[1] = {1};
    junk->send(jp, Channel::Reliable, short_hello);
    for (int i = 0; i < 5; ++i) junk->poll(0, jev), s.step(1);
    bool junk_dropped = false;
    for (const auto& e : jev) junk_dropped |= e.type == TransportEvent::Type::Disconnected;
    CHECK(junk_dropped);

    // A peer with a valid hello that then floods invalid messages is kicked after 5 violations.
    auto raw = s.network.endpoint();
    const PeerId sp = raw->connect("memory", 7777).value();
    std::vector<TransportEvent> ev;
    raw->poll(0, ev);
    s.step(2);
    ByteWriter hello;
    hello.u8(1);
    hello.u32(0x54434956);
    hello.u32(kProtocolVersion);
    hello.str("arena");
    hello.str("mallory");
    hello.u64(0); // no reconnect token
    raw->send(sp, Channel::Reliable, hello.data());
    for (int i = 0; i < 5; ++i) raw->poll(0, ev), s.step(1);
    CHECK(s.server->clients().size() == 2);
    for (int i = 0; i < 10; ++i) {
        const std::uint8_t bad[3] = {0xEE, 0, static_cast<std::uint8_t>(i)};
        raw->send(sp, Channel::Reliable, bad);
        const std::uint8_t bad_input[2] = {2, 9}; // truncated input frame
        raw->send(sp, Channel::Unreliable, bad_input);
        raw->poll(0, ev);
        s.step(1);
    }
    for (int i = 0; i < 5; ++i) raw->poll(0, ev), s.step(1);
    bool kicked = false;
    for (const auto& e : ev) kicked |= e.type == TransportEvent::Type::Disconnected;
    CHECK(kicked);
    CHECK(s.server->diagnostics().rejected_messages >= 6);
    CHECK(s.server->clients().size() == 1);
    s.step(30);
    CHECK(good.connected()); // the good client was never affected
    CHECK(good.clients().size() == 1); // mallory's player was removed for everyone
}

TEST_CASE("session: snapshot budget defers low-priority entities but keeps everything fresh") {
    ServerOptions so;
    so.snapshot_budget = 400;
    Session s(so, 150); // 150 spinning markers
    NetClient& c = s.add_client("viewer");
    s.step(90);
    REQUIRE(c.connected());
    const auto d = s.server->diagnostics();
    CHECK(d.snapshot_bytes <= 400 + 64);
    CHECK(d.entities_deferred > 0);
    CHECK(d.entities >= 150);
    // Every marker's rotation reached the client recently despite the budget.
    Peer& p = *s.peers[0];
    int fresh = 0;
    for (int i = 0; i < 150; ++i) {
        const Entity ms = s.server_peer.find("Marker " + std::to_string(i));
        const Entity mc = p.find("Marker " + std::to_string(i));
        REQUIRE(mc != scene::kNullEntity);
        const math::Quat a = s.server_peer.scene.world().get<Transform>(ms)->rotation;
        const math::Quat b = p.scene.world().get<Transform>(mc)->rotation;
        const float dot = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
        // 90 deg/s: within ~1 s of the server's angle.
        if (dot > std::cos(math::radians(90.0f) * 0.5f)) ++fresh;
    }
    CHECK(fresh == 150);
}

TEST_CASE("session: replication counters per entity and per client for debugging tools") {
    ServerOptions so;
    so.host_player = true;
    so.host_name = "Host";
    so.snapshot_budget = 400;
    Session s(so, 60); // 60 spinning markers: the budget defers some each snapshot
    NetClient& a = s.add_client("alice");
    s.step(90);
    REQUIRE(a.connected());

    // Server: every tracked entity is listed once, ordered by net id, with names and owners.
    const auto rows = s.server->replication();
    REQUIRE(rows.size() == s.server->diagnostics().entities);
    REQUIRE(std::is_sorted(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.net_id < y.net_id; }));
    const Entity srv_alice = s.server_player(a.local_id());
    const ReplicationInfo* alice_row = nullptr;
    const ReplicationInfo* host_row = nullptr;
    const ReplicationInfo* crate_row = nullptr;
    std::uint64_t updates = 0, deferred = 0;
    for (const auto& r : rows) {
        updates += r.updates;
        deferred += r.deferred;
        if (r.entity == srv_alice) alice_row = &r;
        if (r.entity == s.server->local_player()) host_row = &r;
        if (r.name == "Crate 0") crate_row = &r;
        CHECK(r.relevant_clients <= 1);
    }
    REQUIRE(alice_row);
    REQUIRE(host_row);
    REQUIRE(crate_row);
    CHECK(alice_row->player);
    CHECK_FALSE(alice_row->local);
    CHECK(alice_row->owner == a.local_id());
    CHECK(host_row->player);
    CHECK(host_row->local);
    CHECK(host_row->owner == kServerId);
    CHECK_FALSE(crate_row->player);
    CHECK(crate_row->relevant_clients == 1);
    CHECK(crate_row->updates >= 1); // its first position reaches the client
    CHECK(crate_row->bytes >= crate_row->updates);
    CHECK(updates > 60);  // spinning markers keep being sent
    CHECK(deferred > 0);  // ...and the 400-byte budget defers some of them
    // The busy markers were updated recently; an entity's last update is never in the future.
    for (const auto& r : rows) CHECK(r.last_update <= s.server_peer.sim.time().time + 1e-9);

    // Network variables count per entity: a jump sets alice's "jumps" variable on the server.
    Peer& pa = *s.peers[0];
    pa.input.set_key("Space", true);
    s.step(1);
    pa.input.set_key("Space", false);
    s.step(20);
    bool alice_listed = false;
    for (const auto& r : s.server->replication())
        if (r.entity == srv_alice) {
            alice_listed = true;
            CHECK(r.vars == 1);
            CHECK(r.var_updates == 1); // one client received one update
            CHECK(r.var_bytes > 0);
        }
    CHECK(alice_listed);

    // Client: it sees the same net ids, knows which one it predicts and counts what it received.
    const auto mine = a.replication();
    CHECK(mine.size() == s.server->replication().size());
    std::size_t local = 0;
    std::uint64_t received = 0, received_bytes = 0;
    for (const auto& r : mine) {
        local += r.local;
        received += r.updates;
        received_bytes += r.bytes;
        if (r.local) {
            CHECK(r.entity == a.local_player());
            CHECK(r.player);
            CHECK(r.owner == a.local_id());
            CHECK(r.vars == 1);
            CHECK(r.var_updates == 1);
        }
    }
    CHECK(local == 1);
    CHECK(received > 60);
    CHECK(received_bytes >= received);

    // Per-client diagnostics: alice is connected, acknowledges snapshots and has sent input.
    auto cd = s.server->client_diagnostics();
    REQUIRE(cd.size() == 1);
    CHECK(cd[0].id == a.local_id());
    CHECK(cd[0].name == "alice");
    CHECK(cd[0].player == srv_alice);
    CHECK_FALSE(cd[0].held);
    CHECK(cd[0].snapshot_seq > 0);
    CHECK(cd[0].snapshot_ack > 0);
    CHECK(cd[0].snapshot_ack <= cd[0].snapshot_seq);
    CHECK(cd[0].bytes_sent > 0);
    CHECK(cd[0].bytes_received > 0);
    CHECK(cd[0].violations == 0);
}

TEST_CASE("session: late joiners get the current world and prune destroyed scene objects") {
    Session s;
    s.step(5);
    s.server_peer.scene.destroy(s.server_peer.find("Crate 1"));
    {
        auto* t = s.server_peer.scene.world().get<Transform>(s.server_peer.find("Crate 2"));
        t->position = {2, 0.5f, 2};
    }
    s.step(5);
    NetClient& late = s.add_client("late");
    s.step(40);
    REQUIRE(late.connected());
    Peer& p = *s.peers[0];
    CHECK(p.find("Crate 1") == scene::kNullEntity);
    const Entity c2 = p.find("Crate 2");
    REQUIRE(c2 != scene::kNullEntity);
    CHECK(horizontal(p.position(c2), {2, 0, 2}) < 0.2f);
    CHECK(p.find("Crate 0") != scene::kNullEntity);
}

TEST_CASE("session: delta snapshots omit acknowledged state and stay exact under loss") {
    // Header of a snapshot without entries: type, tick, input ack, echo, held, seq, baseline, count.
    constexpr std::uint32_t kHeader = 1 + 4 + 4 + 8 + 8 + 4 + 4 + 2 + 1; // + the own-velocity flag (ADR-2615)
    Session s;
    LinkConditions lossy;
    lossy.latency_ms = 30;
    lossy.jitter_ms = 10;
    lossy.loss = 0.2f;
    lossy.seed = 11;
    NetClient& a = s.add_client("alice", lossy);
    NetClient& b = s.add_client("bob");
    s.step(90);
    REQUIRE(a.connected());
    REQUIRE(b.connected());
    Peer& pa = *s.peers[0];
    Peer& pb = *s.peers[1];
    // Alice walks (her packets and snapshots lose 20%), then everything comes to rest.
    pa.input.set_key("D", true);
    pa.input.set_key("S", true);
    s.step(90);
    pa.input.set_key("D", false);
    pa.input.set_key("S", false);
    s.step(120);
    CHECK(s.server->diagnostics().delta_snapshots > 100);
    CHECK(a.diagnostics().delta_snapshots > 30);
    CHECK(b.diagnostics().delta_snapshots > 30);
    // Every replicated entity decoded to the server's state (millimetre quantization) for both.
    const Entity srv_a = s.server_player(a.local_id());
    Entity b_view_of_a;
    for (const auto& c : b.clients())
        if (c.id == a.local_id()) b_view_of_a = c.player;
    REQUIRE(!b_view_of_a.is_null());
    CHECK(math::length(pb.position(b_view_of_a) - s.server_peer.position(srv_a)) < 2e-3f);
    CHECK(math::length(pa.position(a.local_player()) - s.server_peer.position(srv_a)) < 0.02f);
    for (int i = 0; i < 3; ++i) {
        const std::string name = "Crate " + std::to_string(i);
        const math::Vec3 truth = s.server_peer.position(s.server_peer.find(name));
        CHECK(math::length(pa.position(pa.find(name)) - truth) < 2e-3f);
        CHECK(math::length(pb.position(pb.find(name)) - truth) < 2e-3f);
    }
    // At rest, acknowledged entities are not repeated: snapshots carry only their header.
    s.step(30);
    CHECK(s.server->diagnostics().snapshot_bytes == kHeader);
    CHECK(b.diagnostics().snapshot_bytes == kHeader);
}

TEST_CASE("session: delta snapshots need less bandwidth than full snapshots") {
    // The same scripted minute-fraction (60 markers spinning in place, one player walking) with
    // and without delta encoding; reports the measured server bytes per snapshot.
    auto measure = [](bool delta) {
        ServerOptions so;
        so.delta_snapshots = delta;
        so.snapshot_budget = 4000;
        Session s(so, 60);
        NetClient& c = s.add_client("walker");
        s.step(60);
        REQUIRE(c.connected());
        const auto before = s.server->diagnostics();
        s.peers[0]->input.set_key("D", true);
        s.step(120);
        s.peers[0]->input.set_key("D", false);
        s.step(120);
        const auto after = s.server->diagnostics();
        CHECK(after.entities_deferred == 0);
        return static_cast<double>(after.bytes_sent - before.bytes_sent) /
               static_cast<double>(after.snapshots_sent - before.snapshots_sent);
    };
    const double full = measure(false);
    const double delta = measure(true);
    MESSAGE("bytes per snapshot (incl. reliable traffic): full " << full << ", delta " << delta);
    CHECK(delta < full * 0.6);
}

// ---- secure sessions (Slice 26) -----------------------------------------------------------------

namespace {

// Records what passes through to the wire and can inject packets (an on-path attacker).
class TapTransport final : public Transport {
public:
    explicit TapTransport(std::unique_ptr<Transport> inner) : inner_(std::move(inner)) {}
    Result<PeerId> connect(std::string_view host, std::uint16_t port) override { return inner_->connect(host, port); }
    void send(PeerId peer, Channel channel, std::span<const std::uint8_t> data) override {
        sent.push_back({channel, {data.begin(), data.end()}});
        inner_->send(peer, channel, data);
    }
    void disconnect(PeerId peer) override { inner_->disconnect(peer); }
    void poll(double now, std::vector<TransportEvent>& out) override { inner_->poll(now, out); }
    PeerStats stats(PeerId peer) const override { return inner_->stats(peer); }
    std::string_view name() const override { return inner_->name(); }
    void inject(PeerId peer, Channel channel, const std::vector<std::uint8_t>& data) { inner_->send(peer, channel, data); }
    std::vector<std::pair<Channel, std::vector<std::uint8_t>>> sent;

private:
    std::unique_ptr<Transport> inner_;
};

struct SecurePair {
    MemoryNetwork net;
    std::unique_ptr<Transport> server, client;
    TapTransport* tap{nullptr};
    PeerId to_server{0}, to_client{0};
    std::vector<TransportEvent> se, ce;
    KeyPair server_key = std::move(generate_key_pair()).value();

    SecurePair(SecureOptions co, std::string server_password = {}, bool secure_server = true, bool secure_client = true) {
        std::unique_ptr<Transport> s = std::move(net.listen(9)).value();
        if (secure_server) {
            SecureOptions so;
            so.server_secret = server_key.secret;
            so.password = std::move(server_password);
            s = with_encryption(std::move(s), so);
        }
        server = std::move(s);
        auto t = std::make_unique<TapTransport>(net.endpoint());
        tap = t.get();
        client = secure_client ? with_encryption(std::move(t), std::move(co)) : std::unique_ptr<Transport>(std::move(t));
        to_server = client->connect("memory", 9).value();
    }
    void pump(int rounds = 6, double now = 0) {
        for (int i = 0; i < rounds; ++i) {
            client->poll(now, ce);
            server->poll(now, se);
        }
        for (const auto& e : se)
            if (e.type == TransportEvent::Type::Connected) to_client = e.peer;
    }
    static int count(const std::vector<TransportEvent>& v, TransportEvent::Type t) {
        return static_cast<int>(std::count_if(v.begin(), v.end(), [&](const TransportEvent& e) { return e.type == t; }));
    }
};

std::vector<std::uint8_t> bytes(std::string_view s) { return {s.begin(), s.end()}; }

} // namespace

TEST_CASE("secure: keys, hex and key files") {
    const auto a = generate_key_pair().value();
    const auto b = generate_key_pair().value();
    CHECK(a.secret != b.secret);
    CHECK(public_key_of(a.secret) == a.public_key);
    CHECK(key_from_hex(key_to_hex(a.public_key)).value() == a.public_key);
    CHECK(key_from_hex(std::string(key_to_hex(a.public_key)) + "\n").ok());
    CHECK_FALSE(key_from_hex("abc").ok());
    CHECK_FALSE(key_from_hex(std::string(64, 'g')).ok());
    const auto file = script_dir() / "keys" / "server.key";
    std::filesystem::remove(file);
    const auto created = load_or_create_key(file).value();
    const auto loaded = load_or_create_key(file).value();
    CHECK(created.public_key == loaded.public_key);
    CHECK(created.secret == loaded.secret);
#if !defined(_WIN32)
    const auto perms = std::filesystem::status(file).permissions();
    CHECK((perms & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) == std::filesystem::perms::none);
#endif
    std::ofstream(file, std::ios::trunc) << "not a key";
    CHECK_FALSE(load_or_create_key(file).ok());
}

TEST_CASE("secure: handshake, encrypted exchange on both channels and pinned keys") {
    SecureOptions co;
    SecurePair p(co);
    p.pump();
    REQUIRE(SecurePair::count(p.se, TransportEvent::Type::Connected) == 1);
    REQUIRE(SecurePair::count(p.ce, TransportEvent::Type::Connected) == 1);
    CHECK(p.client->encrypted());
    CHECK(p.client->stats(p.to_server).encrypted);
    CHECK(p.client->stats(p.to_server).remote_key == key_to_hex(p.server_key.public_key));
    CHECK(p.client->max_payload() == 65535 - kSecureOverhead); // a Noise message is at most 65535 bytes
    p.se.clear(), p.ce.clear();
    const auto secret = bytes("attack at dawn, the password is swordfish");
    p.client->send(p.to_server, Channel::Reliable, secret);
    p.client->send(p.to_server, Channel::Unreliable, bytes("u1"));
    p.server->send(p.to_client, Channel::Unreliable, bytes("pong"));
    p.server->send(p.to_client, Channel::Reliable, {});
    p.pump();
    REQUIRE(p.se.size() == 2);
    CHECK(p.se[0].data == secret);
    CHECK(p.se[1].channel == Channel::Unreliable);
    CHECK(p.se[1].data == bytes("u1"));
    REQUIRE(p.ce.size() == 2);
    CHECK(p.ce[0].data == bytes("pong"));
    CHECK(p.ce[1].data.empty());
    // Nothing readable went over the wire.
    for (const auto& [ch, pkt] : p.tap->sent)
        CHECK(std::search(pkt.begin(), pkt.end(), secret.begin(), secret.begin() + 13) == pkt.end());

    // Pinning another key: refused before any data flows (the matching case is the next test).
    SecureOptions wrong_pin;
    wrong_pin.expected_server_key = generate_key_pair().value().public_key;
    SecurePair bad(wrong_pin);
    bad.pump();
    CHECK(SecurePair::count(bad.se, TransportEvent::Type::Connected) == 0);
    REQUIRE(SecurePair::count(bad.ce, TransportEvent::Type::Disconnected) == 1);
    CHECK(bad.ce.back().reason.find("server key mismatch") != std::string::npos);
}

TEST_CASE("secure: pinned server key matches across reconnects") {
    const auto kp = generate_key_pair().value();
    MemoryNetwork net;
    SecureOptions so;
    so.server_secret = kp.secret;
    auto server = with_encryption(std::move(net.listen(4)).value(), so);
    for (int i = 0; i < 2; ++i) {
        SecureOptions co;
        co.expected_server_key = kp.public_key;
        auto client = with_encryption(net.endpoint(), co);
        const PeerId sp = client->connect("memory", 4).value();
        std::vector<TransportEvent> se, ce;
        for (int r = 0; r < 6; ++r) client->poll(0, ce), server->poll(0, se);
        REQUIRE(SecurePair::count(ce, TransportEvent::Type::Connected) == 1);
        CHECK(client->stats(sp).remote_key == key_to_hex(kp.public_key));
    }
}

TEST_CASE("secure: passwords, plaintext peers and handshake timeouts") {
    SecureOptions right;
    right.password = "open sesame";
    SecurePair good(right, "open sesame");
    good.pump();
    CHECK(SecurePair::count(good.se, TransportEvent::Type::Connected) == 1);
    CHECK(SecurePair::count(good.ce, TransportEvent::Type::Connected) == 1);
    // The password itself never appears on the wire.
    const auto pw = bytes("open sesame");
    for (const auto& [ch, pkt] : good.tap->sent) CHECK(std::search(pkt.begin(), pkt.end(), pw.begin(), pw.end()) == pkt.end());

    SecureOptions wrong;
    wrong.password = "let me in";
    SecurePair bad(wrong, "open sesame");
    bad.pump(10);
    CHECK(SecurePair::count(bad.se, TransportEvent::Type::Connected) == 0);
    REQUIRE(SecurePair::count(bad.ce, TransportEvent::Type::Disconnected) == 1);
    CHECK(bad.ce.back().reason == "server refused the connection: wrong password");

    SecurePair none({}, "open sesame");
    none.pump(10);
    CHECK(SecurePair::count(none.ce, TransportEvent::Type::Disconnected) == 1);

    // A plaintext client is dropped by a secure server without reaching the session layer.
    SecurePair plain_client({}, {}, true, false);
    plain_client.pump();
    plain_client.client->send(plain_client.to_server, Channel::Reliable, bytes("hello?"));
    plain_client.pump(10);
    CHECK(plain_client.se.empty());
    CHECK(SecurePair::count(plain_client.ce, TransportEvent::Type::Disconnected) == 1);

    // A secure client facing a server that answers with something else gives up with a reason.
    SecurePair plain_server({}, {}, false, true);
    plain_server.pump();
    REQUIRE(plain_server.to_client != 0);
    plain_server.server->send(plain_server.to_client, Channel::Reliable, bytes("welcome, stranger"));
    plain_server.pump();
    REQUIRE(SecurePair::count(plain_server.ce, TransportEvent::Type::Disconnected) == 1);
    CHECK(plain_server.ce.back().reason.find("does not use encryption") != std::string::npos);

    // A server that never answers: the client times out after handshake_timeout.
    SecurePair silent({}, {}, false, true);
    silent.pump(2, 0.0);
    silent.pump(2, 6.0);
    REQUIRE(SecurePair::count(silent.ce, TransportEvent::Type::Disconnected) == 1);
    CHECK(silent.ce.back().reason == "secure handshake timed out");
}

TEST_CASE("secure: forged, corrupted and replayed packets are discarded") {
    SecurePair p({});
    p.pump();
    REQUIRE(p.to_client != 0);
    p.se.clear();
    p.tap->sent.clear();
    p.client->send(p.to_server, Channel::Reliable, bytes("transfer 10 coins"));
    p.client->send(p.to_server, Channel::Unreliable, bytes("move left"));
    p.pump();
    REQUIRE(p.se.size() == 2);
    REQUIRE(p.tap->sent.size() == 2);
    const auto reliable = p.tap->sent[0].second;
    const auto unreliable = p.tap->sent[1].second;
    p.se.clear();
    // Replays on either channel.
    p.tap->inject(p.to_server, Channel::Reliable, reliable);
    p.tap->inject(p.to_server, Channel::Unreliable, unreliable);
    // A flipped ciphertext bit, a flipped counter, a packet moved to the other channel, junk.
    auto flipped = reliable;
    flipped[12] ^= 0x01;
    auto recount = unreliable;
    recount[1] ^= 0x40;
    p.tap->inject(p.to_server, Channel::Reliable, flipped);
    p.tap->inject(p.to_server, Channel::Unreliable, recount);
    p.tap->inject(p.to_server, Channel::Unreliable, reliable);
    p.tap->inject(p.to_server, Channel::Unreliable, std::vector<std::uint8_t>(40, 0xA3));
    p.tap->inject(p.to_server, Channel::Unreliable, std::vector<std::uint8_t>(3, 0xA3));
    p.pump();
    CHECK(p.se.empty());
    CHECK(p.server->stats(p.to_client).packets_rejected == 7);
    // Out-of-order unreliable packets inside the window are still accepted once each.
    p.tap->sent.clear();
    for (int i = 0; i < 3; ++i) p.client->send(p.to_server, Channel::Unreliable, bytes("u" + std::to_string(i)));
    REQUIRE(p.tap->sent.size() == 3);
    auto late = p.tap->sent;
    p.tap->sent.clear();
    p.pump(); // delivered in order: u0 u1 u2
    p.se.clear();
    for (int i = 0; i < 40; ++i) p.client->send(p.to_server, Channel::Unreliable, bytes("n"));
    p.pump();
    CHECK(p.se.size() == 40);
    p.se.clear();
    p.tap->inject(p.to_server, Channel::Unreliable, late[1].second); // 41 packets old, already seen
    p.pump();
    CHECK(p.se.empty());
    // A forged reliable packet claiming a far-future counter must not advance the receiver: the
    // genuine next packet still opens (a failed decrypt never moves the Noise nonce).
    auto ahead = reliable;
    ahead[1] = 0x00, ahead[2] = 0x10; // counter 4096
    p.tap->inject(p.to_server, Channel::Reliable, ahead);
    p.pump();
    CHECK(p.se.empty());
    // The session still works afterwards.
    p.client->send(p.to_server, Channel::Reliable, bytes("still here"));
    p.pump();
    REQUIRE(p.se.size() == 1);
    CHECK(p.se[0].data == bytes("still here"));
}

TEST_CASE("secure: a full game session runs encrypted over a lossy link") {
    const auto kp = generate_key_pair().value();
    MemoryNetwork network;
    Peer server_peer;
    SecureOptions so;
    so.server_secret = kp.secret;
    so.password = "arena-pass";
    ServerOptions sopt;
    sopt.game_id = "arena";
    NetServer server(with_encryption(std::move(network.listen(7778)).value(), so), sopt);
    server.install(server_peer.sim);
    LinkConditions link;
    link.latency_ms = 40;
    link.jitter_ms = 10;
    link.loss = 0.05f;
    link.seed = 7;
    std::vector<std::unique_ptr<Peer>> peers;
    std::vector<std::unique_ptr<NetClient>> clients;
    for (const char* name : {"ann", "bob"}) {
        peers.push_back(std::make_unique<Peer>());
        SecureOptions co;
        co.expected_server_key = kp.public_key;
        co.password = "arena-pass";
        clients.push_back(std::make_unique<NetClient>(with_encryption(with_conditions(network.endpoint(), link), co),
                                                      client_options(7778, name)));
        clients.back()->install(peers.back()->sim);
    }
    // An intruder without the password never becomes a player.
    Peer intruder_peer;
    SecureOptions ico;
    ico.password = "guess";
    NetClient intruder(with_encryption(network.endpoint(), ico), client_options(7778, "eve"));
    intruder.install(intruder_peer.sim);
    for (int i = 0; i < 240; ++i) {
        peers[0]->input.set_key("D", true);
        server_peer.tick();
        for (auto& p : peers) p->tick();
        intruder_peer.tick();
    }
    REQUIRE(clients[0]->connected());
    REQUIRE(clients[1]->connected());
    CHECK(server.clients().size() == 2);
    CHECK(server.diagnostics().encrypted);
    const auto d = clients[0]->diagnostics();
    CHECK(d.encrypted);
    CHECK(d.server_key == key_to_hex(kp.public_key));
    CHECK(d.snapshots_received > 100);
    CHECK(intruder.failed());
    CHECK(intruder.diagnostics().status == "server refused the connection: wrong password");
    // Ann walked right on the server and Bob sees it.
    const Entity ann = [&] {
        for (const auto& c : server.clients())
            if (c.name == "ann") return c.player;
        return Entity{};
    }();
    REQUIRE_FALSE(ann.is_null());
    CHECK(server_peer.position(ann).x > 5.0f);
}

TEST_CASE("secure: encrypted UDP loopback over ENet") {
    const auto kp = generate_key_pair().value();
    UdpOptions so_udp;
    so_udp.port = 27991;
    so_udp.bind_address = "127.0.0.1";
    auto st = create_udp_transport(so_udp);
    REQUIRE(st);
    SecureOptions so;
    so.server_secret = kp.secret;
    auto server = with_encryption(std::move(*st), so);
    SecureOptions co;
    co.expected_server_key = kp.public_key;
    auto client = with_encryption(std::move(create_udp_transport({})).value(), co);
    const PeerId sp = client->connect("127.0.0.1", 27991).value();
    std::vector<TransportEvent> se, ce;
    PeerId cp = 0;
    const auto start = std::chrono::steady_clock::now();
    bool got = false;
    while (std::chrono::steady_clock::now() - start < std::chrono::seconds(5) && !got) {
        client->poll(0, ce);
        server->poll(0, se);
        for (auto& e : se) {
            if (e.type == TransportEvent::Type::Connected) {
                cp = e.peer;
                server->send(cp, Channel::Reliable, bytes("hello over udp"));
            }
        }
        se.clear();
        for (auto& e : ce)
            if (e.type == TransportEvent::Type::Received && e.data == bytes("hello over udp")) got = true;
        ce.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(got);
    CHECK(client->stats(sp).encrypted);
    CHECK(client->stats(sp).remote_key == key_to_hex(kp.public_key));
}

// ---- malformed traffic (roadmap priority 4) --------------------------------------------------

TEST_CASE("session fuzz: the server survives corrupted client packets") {
    MemoryNetwork network;
    Peer server_peer;
    auto listen = network.listen(7777);
    REQUIRE(listen.ok());
    auto server_link = std::make_unique<MutatingTransport>(std::move(*listen), 0x5EED0001, 30);
    MutatingTransport* mutator = server_link.get();
    ServerOptions so;
    so.game_id = "arena";
    so.max_violations = 1u << 30; // keep the corrupting client connected so every frame is exercised
    NetServer server(std::move(server_link), so);
    server.install(server_peer.sim);
    Peer client_peer;
    NetClient client(network.endpoint(), client_options(7777, "noisy"));
    client.install(client_peer.sim);
    // Run until the server has parsed at least fuzz_frames() corrupted packets (the roadmap
    // asks for 1 000 mutated inputs per parser under the sanitizers), with a frame cap so a
    // regression that stops packets flowing fails instead of hanging.
    const std::size_t target = fuzz_frames();
    const std::size_t cap = target * 50;
    for (std::size_t i = 0; mutator->mutated < target && i < cap; ++i) {
        client_peer.input.set_key("D", (i / 30) % 2 == 0);
        server_peer.tick();
        client_peer.tick();
    }
    CHECK(mutator->mutated >= target);
    MESSAGE("server: " << mutator->mutated << " corrupted packets, " << server.diagnostics().rejected_messages
                       << " rejected");
}

TEST_CASE("session fuzz: clients survive corrupted server snapshots") {
    MemoryNetwork network;
    Peer server_peer;
    ServerOptions so;
    so.game_id = "arena";
    NetServer server(std::move(network.listen(7777)).value(), so);
    server.install(server_peer.sim);
    // A clean client must keep working whatever happens to the corrupted ones.
    Peer clean_peer;
    NetClient clean(network.endpoint(), client_options(7777, "clean"));
    clean.install(clean_peer.sim);
    // A client gives up on a server that sends garbage, so a fresh victim joins every 40
    // frames: each one sees a corrupted handshake or corrupted snapshots after it joined.
    // As above: keep adding victims until fuzz_frames() corrupted packets reached clients.
    const std::size_t target = fuzz_frames();
    const std::size_t max_rounds = target * 4;
    std::size_t mutated = 0;
    std::size_t dropped = 0;
    for (std::size_t round = 0; mutated < target && round < max_rounds; ++round) {
        Peer victim_peer;
        auto link = std::make_unique<MutatingTransport>(network.endpoint(), 0x5EED0002 + round, round % 2 == 0 ? 5 : 40);
        MutatingTransport* mutator = link.get();
        {
            NetClient victim(std::move(link), client_options(7777, "victim"));
            victim.install(victim_peer.sim);
            for (int i = 0; i < 40; ++i) {
                server_peer.tick();
                victim_peer.tick();
                clean_peer.tick();
            }
            mutated += mutator->mutated;
            dropped += victim.connected() ? 0 : 1;
        }
    }
    CHECK(mutated >= target);
    CHECK(clean.connected());
    MESSAGE("clients: " << mutated << " corrupted packets, " << dropped << " victims disconnected");
}

TEST_CASE("session: attributes, inventories and tags replicate to clients (ADR-0258)") {
    Session s;
    NetClient& a = s.add_client("a");
    s.step(30);
    REQUIRE(a.connected());
    Scene& srv = s.server_peer.scene;
    Peer& p = *s.peers[0];
    const Entity crate = s.server_peer.find("Crate 0");
    const Entity mirror = p.find("Crate 0");
    REQUIRE(crate != scene::kNullEntity);
    REQUIRE(mirror != scene::kNullEntity);

    std::vector<std::string> client_events;
    std::vector<double> deltas;
    gameplay::listen(p.scene, "", [&](Scene&, const gameplay::GameplayEvent& ev) {
        client_events.push_back(ev.name);
        if (ev.name == "inventory_changed") deltas.push_back(ev.payload.find("delta")->as_number());
    });

    gameplay::set_attribute_base(srv, crate, "health", 100);
    gameplay::add_item(srv, crate, "coin", 5);
    gameplay::add_tag(srv, crate, "Loot");
    s.step(10);
    CHECK(gameplay::attribute(p.scene, mirror, "health").value_or(-1) == doctest::Approx(100));
    CHECK(gameplay::item_count(p.scene, mirror, "coin") == 5);
    CHECK(gameplay::has_tag(p.scene, mirror, "Loot"));
    REQUIRE(p.scene.world().get<gameplay::AttributesComponent>(mirror));
    CHECK(p.scene.world().get<gameplay::AttributesComponent>(mirror)->mirrored);
    CHECK(deltas == std::vector<double>{5});

    // Damage reaches the client as attribute_changed; a timed effect's ticking does not resend.
    client_events.clear();
    gameplay::modify_attribute(srv, crate, "health", -30);
    gameplay::EffectSpec slow;
    slow.name = "Slowed";
    slow.duration = 5;
    slow.grant_tag = "Status.Slowed";
    gameplay::apply_effect(srv, crate, slow);
    s.step(10);
    CHECK(gameplay::attribute(p.scene, mirror, "health").value_or(-1) == doctest::Approx(70));
    CHECK(std::count(client_events.begin(), client_events.end(), "attribute_changed") == 1);
    REQUIRE(gameplay::find_effect(p.scene, mirror, "Slowed"));
    const auto quiet = s.server->replication();
    std::uint64_t before = 0;
    for (const auto& r : quiet)
        if (r.entity == crate) before = r.component_updates;
    CHECK(before > 0);
    s.step(30); // half a second of effect timers only
    for (const auto& r : s.server->replication())
        if (r.entity == crate) CHECK(r.component_updates == before);
    const float left = gameplay::find_effect(p.scene, mirror, "Slowed")->remaining;
    CHECK(left < 4.7f); // the client counts the timer down itself
    CHECK(left > 3.5f);

    // A late joiner gets the current state; a server-side removal propagates.
    NetClient& late = s.add_client("late");
    s.step(40);
    REQUIRE(late.connected());
    Peer& q = *s.peers[1];
    const Entity late_mirror = q.find("Crate 0");
    CHECK(gameplay::attribute(q.scene, late_mirror, "health").value_or(-1) == doctest::Approx(70));
    CHECK(gameplay::item_count(q.scene, late_mirror, "coin") == 5);
    deltas.clear();
    gameplay::remove_item(srv, crate, "coin", 2);
    srv.world().remove<gameplay::TagsComponent>(crate);
    s.step(10);
    CHECK(gameplay::item_count(p.scene, mirror, "coin") == 3);
    CHECK(deltas == std::vector<double>{-2});
    CHECK_FALSE(gameplay::has_tag(p.scene, mirror, "Loot"));
    CHECK_FALSE(gameplay::has_tag(q.scene, late_mirror, "Loot"));

    // The server's expiry of the effect reaches clients.
    s.step(300);
    CHECK_FALSE(gameplay::find_effect(p.scene, mirror, "Slowed"));
    CHECK_FALSE(gameplay::has_tag(p.scene, mirror, "Status.Slowed"));
}

TEST_CASE("session: components outside the allow-lists are not replicated (ADR-0258)") {
    ServerOptions so;
    so.replicated_components = {"Inventory", "Attributes"};
    Session s(so);
    s.peers.push_back(std::make_unique<Peer>(0));
    auto o = client_options(7777, "picky");
    o.replicated_components = {"Inventory"};
    s.clients.push_back(std::make_unique<NetClient>(s.network.endpoint(), o));
    s.clients.back()->install(s.peers.back()->sim);
    s.step(30);
    REQUIRE(s.clients.back()->connected());
    Scene& srv = s.server_peer.scene;
    Peer& p = *s.peers[0];
    const Entity crate = s.server_peer.find("Crate 1");
    const Entity mirror = p.find("Crate 1");
    gameplay::add_item(srv, crate, "gem", 2);
    gameplay::set_attribute_base(srv, crate, "health", 10);
    gameplay::add_tag(srv, crate, "Loot");
    s.step(10);
    CHECK(gameplay::item_count(p.scene, mirror, "gem") == 2);
    CHECK_FALSE(gameplay::has_attribute(p.scene, mirror, "health")); // client refused it
    CHECK_FALSE(gameplay::has_tag(p.scene, mirror, "Loot"));         // server never sent it
}

namespace {
// A second level: the same layout with new scene entities (fresh UUIDs), a player template and
// a marker only this level has.
fs::Path second_level_file() {
    const fs::Path f = script_dir() / "arena_level2.vscene";
    static bool written = false; // once per run, after registering components (see arena_file)
    if (!written) {
        written = true;
        register_all();
        Scene s;
        build_arena(s, 2);
        const Entity m = s.create("Level2 Marker");
        s.world().get<Transform>(m)->position = {4, 1, -4};
        s.world().add<NetworkIdentityComponent>(m);
        s.update_transforms();
        REQUIRE(s.save_file(f).ok());
    }
    return f;
}
Status load_level(Peer& p, std::string_view level) {
    auto st = p.scene.load_file(script_dir() / std::string(level));
    if (!st.ok()) return st;
    p.physics_world->clear();
    p.scene.update_transforms();
    return {};
}
NetClient& add_travelling_client(Session& s, const char* name) {
    s.peers.push_back(std::make_unique<Peer>(0));
    Peer* peer = s.peers.back().get();
    auto o = client_options(7777, name);
    o.on_travel = [peer](std::string_view level, const json::Value&) { return load_level(*peer, level); };
    s.clients.push_back(std::make_unique<NetClient>(s.network.endpoint(), o));
    s.clients.back()->install(peer->sim);
    return *s.clients.back();
}
} // namespace

TEST_CASE("session: level travel moves every client to the next level (ADR-0259)") {
    ServerOptions so;
    so.host_player = true;
    Session s(so); // registers the components the level file needs
    second_level_file();
    NetClient& a = add_travelling_client(s, "a");
    s.step(30);
    REQUIRE(a.connected());
    Peer& p = *s.peers[0];
    const Entity old_player = a.local_player();
    REQUIRE(old_player != scene::kNullEntity);

    REQUIRE(load_level(s.server_peer, "arena_level2.vscene").ok());
    json::Value params = json::Value::object();
    params.set("round", 2.0);
    REQUIRE(s.server->travel(s.server_peer.scene, "arena_level2.vscene", params).ok());
    s.step(40);

    CHECK(a.connected());
    CHECK(a.level() == "arena_level2.vscene");
    CHECK(a.level_changes() == 1);
    CHECK(s.server->level() == "arena_level2.vscene");
    // The client loaded the level and mirrors its entities.
    const Entity marker = p.find("Level2 Marker");
    REQUIRE(marker != scene::kNullEntity);
    REQUIRE(p.scene.world().get<NetState>(marker));
    CHECK(p.scene.world().get<NetState>(marker)->net_id != 0);
    // Everyone has a new character in the level: the client (predicted), the host, and the
    // roster names them.
    const Entity mine = a.local_player();
    REQUIRE(mine != scene::kNullEntity);
    CHECK(p.scene.world().alive(mine));
    REQUIRE(s.server->local_player() != scene::kNullEntity);
    CHECK(s.server_peer.scene.world().alive(s.server->local_player()));
    const Entity server_copy = s.server_player(a.local_id());
    REQUIRE(server_copy != scene::kNullEntity);
    CHECK(s.server_peer.scene.world().alive(server_copy));
    std::size_t with_player = 0;
    for (const ClientInfo& c : a.clients()) with_player += c.player != scene::kNullEntity;
    CHECK(with_player == 2); // host and client

    // Replication keeps working: a crate the server moves shows up on the client.
    const Entity crate = s.server_peer.find("Crate 1");
    REQUIRE(crate != scene::kNullEntity);
    s.server_peer.scene.world().get<Transform>(crate)->position = {3, 0.5f, 3};
    s.step(30);
    const Entity mirror = p.find("Crate 1");
    REQUIRE(mirror != scene::kNullEntity);
    CHECK(horizontal(p.position(mirror), {3, 0, 3}) < 0.3f);

    // A later joiner starts in the first scene and is sent to the level before its world.
    NetClient& late = add_travelling_client(s, "late");
    s.step(40);
    REQUIRE(late.connected());
    CHECK(late.level() == "arena_level2.vscene");
    CHECK(s.peers[1]->find("Level2 Marker") != scene::kNullEntity);
    CHECK(late.local_player() != scene::kNullEntity);
}

TEST_CASE("session: a client without a level loader keeps its connection but warns (ADR-0259)") {
    Session s;
    second_level_file();
    NetClient& a = s.add_client("plain");
    s.step(30);
    REQUIRE(a.connected());
    REQUIRE(load_level(s.server_peer, "arena_level2.vscene").ok());
    CHECK_FALSE(s.server->travel(s.server_peer.scene, "").ok());
    REQUIRE(s.server->travel(s.server_peer.scene, "arena_level2.vscene").ok());
    s.step(20);
    CHECK(a.connected());
    CHECK(a.level_changes() == 1);
    CHECK(s.peers[0]->find("Level2 Marker") == scene::kNullEntity); // not loaded
}

// ---- behaviour under simulated network conditions ----------------------------------------------

namespace {

// Server positions of one entity per server tick, for comparing what clients show.
struct Truth {
    std::vector<std::pair<double, math::Vec3>> samples; // (server time, position)
    void add(double t, math::Vec3 p) { samples.emplace_back(t, p); }
    // Position at server time `t` (linear between ticks); nullopt outside the recorded range.
    std::optional<math::Vec3> at(double t) const {
        if (samples.size() < 2 || t < samples.front().first || t > samples.back().first) return std::nullopt;
        const auto it = std::lower_bound(samples.begin(), samples.end(), t, [](const auto& s, double k) { return s.first < k; });
        if (it == samples.begin()) return it->second;
        const auto& a = *(it - 1);
        const auto& b = *it;
        const double u = (t - a.first) / std::max(1e-9, b.first - a.first);
        return math::lerp(a.second, b.second, static_cast<float>(u));
    }
};

struct LinkReport {
    double corrections_per_s{0};
    std::uint64_t corrections{0};
    float max_prediction_error{0};
    double mean_interp_error{0}, max_interp_error{0}; // bob's view of alice vs the server at bob's view time
    int interp_samples{0};
    int proxy_jumps{0};      // frames where bob's view of alice moved more than twice her top speed
    double snapshot_kbps{0}; // server -> alice
    double bytes_per_snapshot{0};
    float final_local_error{0}, final_proxy_error{0};
    std::uint64_t dropped{0};
    std::uint64_t holds{0}, merges{0};
    double input_kbps{0}; // alice -> server
};

// Alice walks a fixed pattern over a symmetric link (both directions conditioned), bob watches
// with the same link. Everything is deterministic for a given seed.
LinkReport run_link(float rtt_ms, float jitter_ms, float loss, std::uint64_t seed, LinkConditions extra = {}) {
    LinkConditions up = extra;
    up.latency_ms = rtt_ms * 0.5f;
    up.jitter_ms = jitter_ms;
    up.loss = loss;
    up.seed = seed;
    LinkConditions down = up;
    down.seed = seed * 7919 + 13;
    Session s({}, 0, down);
    NetClient& a = s.add_client("alice", up);
    LinkConditions up_b = up;
    up_b.seed = seed * 104729 + 5;
    NetClient& b = s.add_client("bob", up_b);
    s.step(150);
    REQUIRE(a.connected());
    REQUIRE(b.connected());
    Peer& pa = *s.peers[0];
    Peer& pb = *s.peers[1];
    const Entity srv_a = s.server_player(a.local_id());
    Entity b_view_of_a;
    for (const auto& c : b.clients())
        if (c.id == a.local_id()) b_view_of_a = c.player;
    REQUIRE(!srv_a.is_null());
    REQUIRE(!b_view_of_a.is_null());
    Truth truth;
    LinkReport r;
    const auto c0 = a.diagnostics().corrections;
    std::uint64_t sent0 = 0, snaps0 = 0, recv0 = 0;
    for (const auto& c : s.server->client_diagnostics())
        if (c.id == a.local_id()) sent0 = c.bytes_sent, snaps0 = c.snapshot_seq, recv0 = c.bytes_received;
    const char* phases[][2] = {{"D", nullptr}, {"D", "S"}, {"S", nullptr}, {nullptr, nullptr},
                               {"A", nullptr}, {"A", "W"}, {"W", nullptr}, {nullptr, nullptr}};
    constexpr int kPhase = 45;
    const float top = 4.0f * std::sqrt(2.0f); // diagonal walking speed (player.luau)
    math::Vec3 last_view = pb.position(b_view_of_a);
    double sum = 0;
    const int frames = static_cast<int>(std::size(phases)) * kPhase + 180;
    for (int f = 0; f < frames; ++f) {
        if (f % kPhase == 0) {
            for (const char* k : {"W", "A", "S", "D"}) pa.input.set_key(k, false);
            const int ph = f / kPhase;
            if (ph < static_cast<int>(std::size(phases)))
                for (const char* k : phases[ph])
                    if (k) pa.input.set_key(k, true);
        }
        s.server_peer.tick();
        truth.add(static_cast<double>(s.server->diagnostics().tick) * kDt, s.server_peer.position(srv_a));
        for (auto& p : s.peers) p->tick();
        r.max_prediction_error = std::max(r.max_prediction_error, a.diagnostics().prediction_error);
        const math::Vec3 view = pb.position(b_view_of_a);
        if (horizontal(view, last_view) > 2.0f * top * kDt) ++r.proxy_jumps;
        last_view = view;
        if (const auto t = truth.at(b.diagnostics().view_time)) {
            const double e = horizontal(view, *t);
            sum += e;
            r.max_interp_error = std::max(r.max_interp_error, e);
            ++r.interp_samples;
        }
    }
    r.mean_interp_error = r.interp_samples ? sum / r.interp_samples : 0;
    r.corrections = a.diagnostics().corrections - c0;
    r.corrections_per_s = static_cast<double>(r.corrections) / (frames * kDt);
    for (const auto& c : s.server->client_diagnostics())
        if (c.id == a.local_id()) {
            r.snapshot_kbps = static_cast<double>(c.bytes_sent - sent0) * 8.0 / 1000.0 / (frames * kDt);
            r.bytes_per_snapshot = static_cast<double>(c.bytes_sent - sent0) / std::max(1.0, static_cast<double>(c.snapshot_seq - snaps0));
            r.dropped = c.packets_dropped;
            r.input_kbps = static_cast<double>(c.bytes_received - recv0) * 8.0 / 1000.0 / (frames * kDt);
            r.holds = c.input_holds;
            r.merges = c.input_merges;
        }
    const math::Vec3 rest = s.server_peer.position(srv_a);
    r.final_local_error = horizontal(pa.position(a.local_player()), rest);
    r.final_proxy_error = horizontal(pb.position(b_view_of_a), rest);
    return r;
}

void report(const char* label, const LinkReport& r) {
    std::ostringstream o;
    o << label << ": corrections " << r.corrections << " (" << r.corrections_per_s << "/s), max prediction error "
                  << r.max_prediction_error << " m, interpolation error mean " << r.mean_interp_error << " max "
                  << r.max_interp_error << " m (" << r.interp_samples << " frames), proxy jumps " << r.proxy_jumps
                  << ", server->client " << r.snapshot_kbps << " kbit/s (" << r.bytes_per_snapshot
                  << " B/snapshot), client->server " << r.input_kbps << " kbit/s, final error local " << r.final_local_error << " proxy " << r.final_proxy_error
      << ", input holds " << r.holds << " merges " << r.merges;
    MESSAGE(o.str());
}

} // namespace

TEST_CASE("conditions matrix: prediction, interpolation and bandwidth at 50/100/200 ms RTT with loss and jitter") {
    struct Row {
        const char* label;
        float rtt, jitter, loss;
    };
    const Row rows[] = {{"50 ms RTT, 5 ms jitter, 1% loss", 50, 5, 0.01f},
                        {"100 ms RTT, 10 ms jitter, 5% loss", 100, 10, 0.05f},
                        {"200 ms RTT, 20 ms jitter, 10% loss", 200, 20, 0.10f}};
    for (const Row& row : rows) {
        const LinkReport r = run_link(row.rtt, row.jitter, row.loss, 1234);
        report(row.label, r);
        CHECK(r.interp_samples > 400);
        CHECK(r.final_local_error < 0.02f);
        CHECK(r.final_proxy_error < 0.01f);
        CHECK(r.mean_interp_error < 0.01);
        CHECK(r.bytes_per_snapshot < 60);
        CHECK(r.snapshot_kbps < 16);
        CHECK(r.input_kbps < 60);
        if (row.rtt <= 100) {
            // Before the "unchanged = still there" rule a proxy resuming after a stop slid over the
            // whole pause: 0.131 / 0.107 m here (ADR-0271).
            CHECK(r.max_interp_error < 0.06);
            CHECK(r.corrections == 0);
            CHECK(r.proxy_jumps == 0);
        } else {
            CHECK(r.max_interp_error < 0.4);
            CHECK(r.corrections_per_s < 2.0);
            CHECK(r.max_prediction_error < 0.1f);
            CHECK(r.proxy_jumps <= 5);
        }
    }
}

TEST_CASE("conditions matrix: duplicated and reordered packets at 100 ms RTT with heavy jitter") {
    LinkConditions x;
    x.duplicate = 0.02f;
    x.reorder = 0.02f;
    x.reorder_ms = 30;
    for (const float jitter : {20.0f, 40.0f}) {
        const LinkReport r = run_link(100, jitter, 0.05f, 99, x);
        std::ostringstream label;
        label << "100 ms RTT, " << jitter << " ms jitter, 5% loss, 2% duplicate, 2% reorder";
        report(label.str().c_str(), r);
        CHECK(r.dropped > 0);
        CHECK(r.final_local_error < 0.02f);
        CHECK(r.final_proxy_error < 0.01f);
        CHECK(r.max_interp_error < 0.2);
        CHECK(r.corrections_per_s < 1.0);
        CHECK(r.proxy_jumps == 0);
    }
}

// ---- spawn ordering under reliable delay --------------------------------------------------

namespace {

// Holds back reliable messages a client receives by `delay` seconds (in order) while unreliable
// snapshots pass at once: the order a lossy link produces when a reliable spawn is retransmitted.
class SlowReliableTransport final : public Transport {
public:
    SlowReliableTransport(std::unique_ptr<Transport> inner, double delay) : inner_(std::move(inner)), delay_(delay) {}
    bool slow{false};
    Result<PeerId> connect(std::string_view host, std::uint16_t port) override { return inner_->connect(host, port); }
    void send(PeerId peer, Channel channel, std::span<const std::uint8_t> data) override { inner_->send(peer, channel, data); }
    void disconnect(PeerId peer) override { inner_->disconnect(peer); }
    void poll(double now, std::vector<TransportEvent>& out) override {
        std::vector<TransportEvent> got;
        inner_->poll(now, got);
        for (auto& e : got) {
            if (slow && e.type == TransportEvent::Type::Received && e.channel == Channel::Reliable) held_.emplace_back(now + delay_, std::move(e));
            else out.push_back(std::move(e));
        }
        while (!held_.empty() && held_.front().first <= now) {
            out.push_back(std::move(held_.front().second));
            held_.pop_front();
        }
    }
    PeerStats stats(PeerId peer) const override { return inner_->stats(peer); }
    std::string_view name() const override { return "slow-reliable"; }

private:
    std::unique_ptr<Transport> inner_;
    double delay_;
    std::deque<std::pair<double, TransportEvent>> held_;
};

// Rewrites the view time (last 8 bytes) of every input packet a client sends by `shift` seconds.
class ForgedViewTransport final : public Transport {
public:
    ForgedViewTransport(std::unique_ptr<Transport> inner, double shift) : inner_(std::move(inner)), shift_(shift) {}
    Result<PeerId> connect(std::string_view host, std::uint16_t port) override { return inner_->connect(host, port); }
    void send(PeerId peer, Channel channel, std::span<const std::uint8_t> data) override {
        if (channel != Channel::Unreliable || data.size() < 9) return inner_->send(peer, channel, data);
        std::vector<std::uint8_t> d(data.begin(), data.end());
        ByteReader r(std::span<const std::uint8_t>(d).subspan(d.size() - 8));
        const double view = r.f64();
        ByteWriter w;
        w.f64(view > 0 ? view + shift_ : view);
        std::copy(w.data().begin(), w.data().end(), d.end() - 8);
        inner_->send(peer, channel, d);
    }
    void disconnect(PeerId peer) override { inner_->disconnect(peer); }
    void poll(double now, std::vector<TransportEvent>& out) override { inner_->poll(now, out); }
    PeerStats stats(PeerId peer) const override { return inner_->stats(peer); }
    std::string_view name() const override { return "forged-view"; }

private:
    std::unique_ptr<Transport> inner_;
    double shift_;
};

Entity child_named(Scene& s, Entity parent, std::string_view name) {
    for (const Entity c : s.children(parent))
        if (const auto* n = s.world().get<scene::Name>(c); n && n->value == name) return c;
    return {};
}

} // namespace

TEST_CASE("a player that moves before its spawn reaches another client is shown where it stopped") {
    // Before protocol 5 the snapshot that carried bob's new position arrived before his spawn;
    // alice acknowledged it, the server never repeated the unchanged state and alice kept bob at
    // the spawn point for good.
    Session s;
    auto slow = std::make_unique<SlowReliableTransport>(s.network.endpoint(), 0.3);
    SlowReliableTransport* link = slow.get();
    s.peers.push_back(std::make_unique<Peer>(s.file));
    s.clients.push_back(std::make_unique<NetClient>(std::move(slow), client_options(7777, "alice")));
    s.clients.back()->install(s.peers.back()->sim);
    NetClient& a = *s.clients.back();
    s.step(60);
    REQUIRE(a.connected());
    link->slow = true;
    NetClient& b = s.add_client("bob");
    Peer& pb = *s.peers[1];
    for (int f = 0; f < 120 && !b.connected(); ++f) s.step();
    REQUIRE(b.connected());
    pb.input.set_key("D", true);
    s.step(12);
    pb.input.set_key("D", false);
    s.step(60);
    link->slow = false;
    s.step(60);
    const Entity srv_b = s.server_player(b.local_id());
    REQUIRE(!srv_b.is_null());
    Entity a_view_of_b;
    for (const auto& c : a.clients())
        if (c.id == b.local_id()) a_view_of_b = c.player;
    REQUIRE(!a_view_of_b.is_null());
    const math::Vec3 rest = s.server_peer.position(srv_b);
    const math::Vec3 seen = s.peers[0]->position(a_view_of_b);
    CHECK(horizontal(rest, s.peers[1]->position(b.local_player())) < 0.02f);
    CHECK(horizontal(rest, seen) < 0.02f);
}

// ---- lag compensation (ADR-0271) ---------------------------------------------------------------

namespace {

constexpr const char* kGunScript = R"lua(
local G = {}
function G:update(dt)
    if net.authority() and input.action_pressed("fire") then
        local hit = net.rewind_raycast(vector.create(0, 1, 0), vector.create(0, 0, -1), 50, nil, self.entity)
        self.entity:set_net("shots", (self.entity:get_net("shots") or 0) + 1)
        if hit and hit.entity.name == "Target" then
            self.entity:set_net("hits", (self.entity:get_net("hits") or 0) + 1)
            self.entity:set_net("rewind_ms", hit.rewind_ms)
        end
    end
end
return G
)lua";

constexpr float kBulletSpeed = 30.0f;

// The arena plus a networked target crossing x = 0 at z = -8 (5.65 m/s at the centre) and a
// gun script on the player template's badge that shoots along -z from (0, 1, 0).
fs::Path lag_arena_file() {
    const fs::Path f = script_dir() / "lag_arena.vscene";
    static bool written = false; // rewritten once per run (the temp folder outlives runs)
    if (!written) {
        written = true;
        std::ofstream(script_dir() / "scripts" / "gun.luau", std::ios::binary) << kGunScript;
        register_all();
        Scene s;
        build_arena(s);
        const Entity target = s.create("Target");
        s.world().get<Transform>(target)->position = {0, 1, -8};
        s.world().add<NetworkIdentityComponent>(target);
        s.world().add<physics::RigidBodyComponent>(target).type = physics::BodyType::Kinematic;
        s.world().add<physics::ColliderComponent>(target).size = {0.5f, 2.0f, 0.5f};
        s.world().add<gameplay::OscillatorComponent>(target) = {{3, 0, 0}, 0.3f, 0.0f, {}, false};
        auto& hp = s.world().add<script::HealthComponent>(target);
        hp.max = hp.current = 1000;
        hp.invulnerable_time = 0;
        hp.blink = false;
        s.world().add<gameplay::TagsComponent>(target).tags = "Enemy";
        attach(s, s.find_by_name("Badge"), "scripts/gun.luau");
        // The built-in Shooter behaviour on the same player: bullets along -z from 1 m up.
        const Entity gun = s.create("Gun", s.find_by_name("Player"));
        s.world().get<Transform>(gun)->position = {0, 1, 0};
        auto& sh = s.world().add<script::ShooterComponent>(gun);
        sh.direction = {0, 0, -1};
        sh.speed = kBulletSpeed;
        sh.cooldown = 0.05f;
        sh.target_tag = "Enemy";
        s.update_transforms();
        REQUIRE(s.save_file(f).ok());
    }
    return f;
}

struct LagResult {
    double bullet_hits{0}; // damage the target took from Shooter bullets
    int shots{0};
    double hits{0};
    double rewind_ms{0};
    ClientDiagnostics diag;
    LagView view; // the server's view for alice's badge at the end
};

// Alice clicks whenever her view of the target crosses the ray of the script gun (x = 0), or with
// `bullets`, when her view of it will cross her Shooter's line as the bullet gets there.
LagResult shoot_at_target(ServerOptions so, float rtt_ms, double forged_shift = 0, int want_shots = 6, bool bullets = false) {
    LinkConditions down;
    down.latency_ms = rtt_ms * 0.5f;
    down.jitter_ms = 4;
    down.seed = 77;
    LinkConditions up = down;
    up.seed = 78;
    Session s(lag_arena_file(), std::move(so), down);
    std::unique_ptr<Transport> t = with_conditions(s.network.endpoint(), up);
    if (forged_shift != 0) t = std::make_unique<ForgedViewTransport>(std::move(t), forged_shift);
    s.peers.push_back(std::make_unique<Peer>(s.file));
    s.clients.push_back(std::make_unique<NetClient>(std::move(t), client_options(7777, "alice")));
    s.clients.back()->install(s.peers.back()->sim);
    NetClient& a = *s.clients.back();
    Peer& pa = *s.peers.back();
    s.step(180);
    REQUIRE(a.connected());
    const Entity target_view = pa.find("Target");
    const Entity srv_player = s.server_player(a.local_id());
    REQUIRE(!target_view.is_null());
    REQUIRE(!srv_player.is_null());
    const Entity srv_badge = child_named(s.server_peer.scene, srv_player, "Badge");
    REQUIRE(!srv_badge.is_null());
    LagResult r;
    const Entity srv_target = s.server_peer.find("Target");
    float last_raw = pa.position(target_view).x, last_aimed = last_raw;
    int cooldown = 0;
    for (int f = 0; f < 60 * 30 && r.shots < want_shots; ++f) {
        const float raw = pa.position(target_view).x;
        float aimed = raw, line = 0;
        if (bullets) { // lead the target by the bullet's flight time
            const math::Vec3 gun = pa.position(a.local_player());
            aimed = raw + (raw - last_raw) / kDt * ((gun.z - 0.7f + 8.0f) / kBulletSpeed);
            line = gun.x;
        }
        const bool fire = cooldown <= 0 && (last_aimed < line) != (aimed < line) && std::fabs(aimed - line) < 0.15f;
        cooldown = fire ? 30 : cooldown - 1;
        last_raw = raw;
        last_aimed = aimed;
        pa.input.set_mouse(0, fire);
        r.shots += fire;
        s.step();
        pa.input.set_mouse(0, false);
    }
    s.step(60);
    const json::Value hits = get_var(s.server_peer.scene, srv_badge, "hits");
    r.hits = hits.is_number() ? hits.as_number() : 0;
    const json::Value rw = get_var(s.server_peer.scene, srv_badge, "rewind_ms");
    r.rewind_ms = rw.is_number() ? rw.as_number() : 0;
    for (const auto& c : s.server->client_diagnostics())
        if (c.id == a.local_id()) r.diag = c;
    r.view = s.server->lag_view(srv_badge);
    if (const auto* hp = s.server_peer.scene.world().get<script::HealthComponent>(srv_target)) r.bullet_hits = 1000 - hp->current;
    const json::Value shots = get_var(s.server_peer.scene, srv_badge, "shots");
    CHECK(shots.is_number());
    if (shots.is_number()) CHECK(static_cast<int>(shots.as_number()) == r.shots);
    return r;
}

} // namespace

TEST_CASE("lag compensation: a shot aimed at what the client saw hits only with rewind (100 ms RTT)") {
    ServerOptions with;
    const LagResult hit = shoot_at_target(with, 100);
    ServerOptions without;
    without.max_rewind = 0;
    const LagResult miss = shoot_at_target(without, 100);
    MESSAGE("rewind on: " << hit.hits << "/" << hit.shots << " hits, rewind " << hit.rewind_ms << " ms, view lag "
                          << hit.diag.view_lag_ms << " ms; rewind off: " << miss.hits << "/" << miss.shots << " hits");
    REQUIRE(hit.shots == 6);
    CHECK(hit.hits == hit.shots);
    CHECK(miss.shots == 6);
    CHECK(miss.hits == 0);
    CHECK(hit.rewind_ms > 100);
    CHECK(hit.rewind_ms < 250);
    CHECK(hit.diag.rewinds >= 6);
    CHECK(hit.diag.rewinds_clamped == 0);
    CHECK(miss.diag.rewinds == 0);
}

TEST_CASE("lag compensation: rewind is bounded and forged view times are clamped") {
    SUBCASE("200 ms RTT still within the 250 ms window") {
        const LagResult r = shoot_at_target({}, 200);
        MESSAGE("200 ms RTT: " << r.hits << "/" << r.shots << " hits, rewind " << r.rewind_ms << " ms");
        CHECK(r.hits == r.shots);
        CHECK(r.rewind_ms <= 250.0);
        CHECK(r.diag.rewinds_clamped == 0);
    }
    SUBCASE("a client claiming to see one second into the past gets at most max_rewind") {
        const LagResult r = shoot_at_target({}, 100, -1.0, 3);
        MESSAGE("forged -1 s: rewinds " << r.diag.rewinds << ", clamped " << r.diag.rewinds_clamped << ", view rewind "
                                        << r.view.rewind_ms << " ms");
        CHECK(r.diag.rewinds_clamped == r.diag.rewinds);
        CHECK(r.diag.rewinds >= 3);
        CHECK(r.view.clamped);
        CHECK(r.view.rewind_ms == doctest::Approx(250.0).epsilon(0.001));
        CHECK(r.hits < r.shots); // clamped to 250 ms the target is no longer where the ray goes
    }
    SUBCASE("a client claiming a future view time gets no rewind") {
        const LagResult r = shoot_at_target({}, 100, +1.0, 3);
        CHECK(r.view.clamped);
        CHECK(r.view.rewind_ms == 0.0f);
        CHECK(r.hits == 0);
    }
    SUBCASE("a smaller window bounds it further") {
        ServerOptions so;
        so.max_rewind = 0.05f;
        const LagResult r = shoot_at_target(so, 200, 0, 3);
        CHECK(r.view.rewind_ms <= 50.0f + 0.01f);
        CHECK(r.view.clamped);
        CHECK(r.hits == 0);
    }
}

TEST_CASE("conditions: profiles, duplication and reordering") {
    auto p = parse_conditions("profile=poor");
    REQUIRE(p.ok());
    CHECK(p->latency_ms == 100.0f);
    CHECK(p->loss == 0.05f);
    CHECK(p->duplicate > 0.0f);
    CHECK(p->reorder > 0.0f);
    auto o = parse_conditions("profile=good, loss=0.2, duplicate=0.1, reorder=0.3, reorder_ms=40");
    REQUIRE(o.ok());
    CHECK(o->latency_ms == 25.0f); // from the profile
    CHECK(o->loss == 0.2f);        // overridden
    CHECK(o->duplicate == 0.1f);
    CHECK(o->reorder == 0.3f);
    CHECK(o->reorder_ms == 40.0f);
    CHECK_FALSE(parse_conditions("loss=0.1,profile=lan").ok()); // profile must come first
    CHECK_FALSE(parse_conditions("profile=mars").ok());
    CHECK_FALSE(parse_conditions("duplicate=1.5").ok());
    CHECK(condition_profiles().size() == 5);

    // Over a link that duplicates and reorders, unreliable packets arrive more than once and out
    // of order, deterministically for a seed; reliable ones exactly once, in order.
    auto run = [](std::uint64_t seed) {
        MemoryNetwork net;
        auto server = std::move(net.listen(1)).value();
        LinkConditions lc;
        lc.latency_ms = 20;
        lc.duplicate = 0.2f;
        lc.reorder = 0.2f;
        lc.reorder_ms = 30;
        lc.seed = seed;
        auto client = with_conditions(net.endpoint(), lc);
        const PeerId sp = client->connect("memory", 1).value();
        std::vector<TransportEvent> ev, cev;
        double now = 0;
        for (int i = 0; i < 10; ++i, now += 0.01) {
            client->poll(now, cev);
            server->poll(now, ev);
        }
        ev.clear();
        for (int i = 0; i < 100; ++i) {
            const std::uint8_t b = static_cast<std::uint8_t>(i);
            client->send(sp, Channel::Unreliable, std::span(&b, 1));
            client->send(sp, Channel::Reliable, std::span(&b, 1));
            client->poll(now, cev);
            server->poll(now, ev);
            now += 0.005;
        }
        for (int i = 0; i < 100; ++i, now += 0.005) {
            client->poll(now, cev);
            server->poll(now, ev);
        }
        std::vector<int> unreliable, reliable;
        for (const auto& e : ev)
            if (e.type == TransportEvent::Type::Received) (e.channel == Channel::Reliable ? reliable : unreliable).push_back(e.data[0]);
        const PeerStats st = client->stats(sp);
        return std::tuple(unreliable, reliable, st.packets_duplicated, st.packets_reordered);
    };
    const auto [u, r, dup, reo] = run(5);
    CHECK(dup > 5);
    CHECK(reo > 5);
    CHECK(u.size() == 100 + dup);
    CHECK_FALSE(std::is_sorted(u.begin(), u.end()));
    REQUIRE(r.size() == 100);
    CHECK(std::is_sorted(r.begin(), r.end()));
    CHECK(run(5) == run(5));
    CHECK(run(5) != run(6));
}

TEST_CASE("session: reconnect over a delayed, lossy, jittery link") {
    ServerOptions so;
    so.reconnect_grace = 5.0f;
    LinkConditions down = *parse_conditions("latency=50,jitter=10,loss=0.05,seed=3");
    Session s(so, 0, down);
    s.peers.push_back(std::make_unique<Peer>(s.file));
    LinkConditions up = *parse_conditions("latency=50,jitter=10,loss=0.05,duplicate=0.02,reorder=0.02,seed=4");
    auto flaky = std::make_unique<FlakyTransport>(with_conditions(s.network.endpoint(), up));
    FlakyTransport* link = flaky.get();
    auto o = client_options(7777, "alice");
    o.timeout = 0.5;
    o.reconnect_window = 4.0;
    o.reconnect_interval = 0.25;
    s.clients.push_back(std::make_unique<NetClient>(std::move(flaky), o));
    s.clients.back()->install(s.peers.back()->sim);
    NetClient& a = *s.clients.back();
    Peer& pa = *s.peers.back();
    s.step(120);
    REQUIRE(a.connected());
    const std::uint16_t id = a.local_id();
    const Entity srv_a = s.server_player(id);
    pa.input.set_key("D", true);
    s.step(40);
    pa.input.set_key("D", false);
    s.step(40);
    link->cut(true);
    s.step(60);
    CHECK_FALSE(a.connected());
    link->down = false;
    for (int f = 0; f < 240 && !a.connected(); ++f) s.step();
    REQUIRE(a.connected());
    CHECK(a.local_id() == id);
    CHECK(a.diagnostics().reconnects == 1);
    CHECK(s.server_player(id) == srv_a);
    pa.input.set_key("W", true);
    s.step(40);
    pa.input.set_key("W", false);
    s.step(90);
    const math::Vec3 rest = s.server_peer.position(srv_a);
    CHECK(horizontal(pa.position(a.local_player()), rest) < 0.02f);
    CHECK(rest.z < -1.0f); // the walk after the rejoin reached the server
}

TEST_CASE("lag compensation: Shooter bullets fired by a client hit what it saw (100 ms RTT)") {
    const LagResult with = shoot_at_target({}, 100, 0, 4, true);
    ServerOptions off;
    off.max_rewind = 0;
    const LagResult without = shoot_at_target(off, 100, 0, 4, true);
    MESSAGE("bullets with rewind: " << with.bullet_hits << "/" << with.shots << ", without: " << without.bullet_hits << "/" << without.shots);
    REQUIRE(with.shots == 4);
    CHECK(with.bullet_hits == with.shots);
    CHECK(without.shots == 4);
    CHECK(without.bullet_hits == 0);
}

// ---- interest management and bandwidth (ADR-0506) ------------------------------------------------

namespace {

// A player template without a controller (the test places players), and markers with a relevancy
// radius: `grid` x `grid` of them `spacing` metres apart, centred on the origin, spinning at 90 deg/s.
fs::Path interest_file(const std::string& tag, int grid, float spacing, float radius) {
    register_all();
    const fs::Path f = script_dir() / ("interest_" + tag + ".vscene");
    Scene s;
    const Entity player = s.create("Player");
    s.world().add<NetworkIdentityComponent>(player).player_template = true;
    const float half = spacing * static_cast<float>(grid - 1) * 0.5f;
    for (int i = 0; i < grid * grid; ++i) {
        const Entity e = s.create("Marker " + std::to_string(i));
        s.world().get<Transform>(e)->position = {spacing * static_cast<float>(i % grid) - half, 1.0f, spacing * static_cast<float>(i / grid) - half};
        auto& ni = s.world().add<NetworkIdentityComponent>(e);
        ni.relevancy_radius = radius;
        s.world().add<gameplay::RotatorComponent>(e) = {{0, 1, 0}, 90.0f};
    }
    s.update_transforms();
    REQUIRE(s.save_file(f).ok());
    return f;
}

float rotation_dot(const math::Quat& a, const math::Quat& b) { return std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w); }

} // namespace

TEST_CASE("interest: far entities' variables and components wait for relevancy, then catch up (ADR-0506)") {
    // Two markers 200 m apart, each relevant within 20 m; the client's player stands at the first.
    ServerOptions so;
    so.spawn_spacing = 0;
    Session s(interest_file("catchup", 2, 200.0f, 20.0f), so);
    NetClient& c = s.add_client("viewer");
    s.step(30);
    REQUIRE(c.connected());
    Scene& srv = s.server_peer.scene;
    Peer& p = *s.peers[0];
    const Entity player = s.server_player(1);
    REQUIRE(player != scene::kNullEntity);
    const Entity near_s = s.server_peer.find("Marker 0"), far_s = s.server_peer.find("Marker 1");
    const Entity near_c = p.find("Marker 0"), far_c = p.find("Marker 1");
    REQUIRE(far_c != scene::kNullEntity);
    srv.world().get<Transform>(player)->position = srv.world().get<Transform>(near_s)->position;
    s.step(10);

    REQUIRE(set_var(srv, near_s, "hp", json::Value(10.0)).ok());
    REQUIRE(set_var(srv, far_s, "hp", json::Value(20.0)).ok());
    REQUIRE(set_var(srv, far_s, "gone", json::Value(true)).ok());
    gameplay::add_tag(srv, near_s, "Seen");
    gameplay::add_tag(srv, far_s, "Hidden");
    s.step(10);
    CHECK(get_var(p.scene, near_c, "hp").as_number() == doctest::Approx(10.0));
    CHECK(gameplay::has_tag(p.scene, near_c, "Seen"));
    // The far marker's state is held back...
    CHECK(get_var(p.scene, far_c, "hp").is_null());
    CHECK_FALSE(gameplay::has_tag(p.scene, far_c, "Hidden"));
    auto info = s.server->replication();
    const auto far_info = std::find_if(info.begin(), info.end(), [&](const ReplicationInfo& r) { return r.entity == far_s; });
    REQUIRE(far_info != info.end());
    CHECK(far_info->var_updates == 0);
    CHECK(far_info->component_updates == 0);
    CHECK(far_info->relevant_clients == 0);

    // ...including a key removed and a component taken away while out of range.
    REQUIRE(set_var(srv, far_s, "hp", json::Value(25.0)).ok());
    REQUIRE(set_var(srv, far_s, "gone", json::Value{}).ok());
    s.step(5);
    auto cd = s.server->client_diagnostics();
    REQUIRE(cd.size() == 1);
    CHECK(cd[0].state_catchups == 0);

    // Walking up to the far marker brings its latest state across once.
    srv.world().get<Transform>(player)->position = srv.world().get<Transform>(far_s)->position;
    s.step(15);
    CHECK(get_var(p.scene, far_c, "hp").as_number() == doctest::Approx(25.0));
    CHECK(get_var(p.scene, far_c, "gone").is_null());
    CHECK(gameplay::has_tag(p.scene, far_c, "Hidden"));
    cd = s.server->client_diagnostics();
    CHECK(cd[0].state_catchups == 2); // variables + components
    // Rotation of the far marker is fresh now; the near one is held at its last state.
    CHECK(rotation_dot(srv.world().get<Transform>(far_s)->rotation, p.scene.world().get<Transform>(far_c)->rotation) >
          std::cos(math::radians(30.0f) * 0.5f));

    // A component removed while away is removed on the client when it comes back.
    gameplay::add_tag(srv, near_s, "Later");
    srv.world().remove<gameplay::TagsComponent>(near_s);
    s.step(5);
    CHECK(gameplay::has_tag(p.scene, near_c, "Seen")); // still the old copy: not relevant
    srv.world().get<Transform>(player)->position = srv.world().get<Transform>(near_s)->position;
    s.step(15);
    CHECK_FALSE(gameplay::has_tag(p.scene, near_c, "Seen"));
    CHECK(s.server->client_diagnostics()[0].state_catchups == 3);
}

namespace {

// A player template relevant within `player_radius` and one marker 500 m out, relevant within 20 m.
fs::Path scoped_file(float player_radius) {
    register_all();
    const fs::Path f = script_dir() / "scoped_existence.vscene";
    Scene s;
    const Entity player = s.create("Player");
    auto& pi = s.world().add<NetworkIdentityComponent>(player);
    pi.player_template = true;
    pi.relevancy_radius = player_radius;
    const Entity m = s.create("Far Marker");
    s.world().get<Transform>(m)->position = {500, 1, 0};
    s.world().add<NetworkIdentityComponent>(m).relevancy_radius = 20.0f;
    s.update_transforms();
    REQUIRE(s.save_file(f).ok());
    return f;
}

int player_copies(Scene& sc, std::string_view name) {
    int n = 0;
    sc.world().each<NetworkIdentityComponent>([&](Entity e, NetworkIdentityComponent&) {
        if (const auto* nm = sc.world().get<scene::Name>(e); nm && nm->value == name) ++n;
    });
    return n;
}

} // namespace

TEST_CASE("interest: scoped existence hides far characters until they are relevant (ADR-0703)") {
    ServerOptions so;
    so.spawn_spacing = 0;
    so.scoped_existence = true;
    so.existence_hysteresis = 0.2f;
    Session s(scoped_file(30.0f), so);
    NetClient& a = s.add_client("alice");
    s.step(20);
    REQUIRE(a.connected());
    Scene& srv = s.server_peer.scene;
    const Entity pa = s.server_player(1);
    REQUIRE(pa != scene::kNullEntity);
    srv.world().get<Transform>(pa)->position = {0, 1, 0};
    // A variable on the far marker before bob joins: bob's join must not carry it.
    const Entity marker = s.server_peer.find("Far Marker");
    REQUIRE(set_var(srv, marker, "loot", json::Value(7.0)).ok());
    NetClient& b = s.add_client("bob");
    s.step(5);
    REQUIRE(b.connected());
    const Entity pb = s.server_player(2);
    REQUIRE(pb != scene::kNullEntity);
    srv.world().get<Transform>(pb)->position = {200, 1, 0}; // far from alice
    s.step(30);
    Peer& ca = *s.peers[0];
    Peer& cb = *s.peers[1];
    // Each knows only its own character.
    CHECK(player_copies(ca.scene, "alice") == 1);
    CHECK(player_copies(ca.scene, "bob") == 0);
    CHECK(player_copies(cb.scene, "bob") == 1);
    CHECK(player_copies(cb.scene, "alice") == 0);
    auto cd = s.server->client_diagnostics();
    REQUIRE(cd.size() == 2);
    CHECK(cd[0].hidden_players == 1);
    CHECK(cd[1].hidden_players == 1);
    // The roster still lists bob, without an entity.
    const auto roster = a.clients();
    REQUIRE(roster.size() == 2);
    CHECK(roster[1].player.is_null());
    // The far level entity is bound but its state waited.
    const Entity marker_b = cb.find("Far Marker");
    REQUIRE(marker_b != scene::kNullEntity);
    CHECK(get_var(cb.scene, marker_b, "loot").is_null());

    // Bob walks up to alice: both spawn on each other with their state, and the roster fills in.
    REQUIRE(set_var(srv, pb, "hp", json::Value(42.0)).ok());
    s.step(5);
    srv.world().get<Transform>(pb)->position = {10, 1, 0};
    s.step(20);
    REQUIRE(player_copies(ca.scene, "bob") == 1);
    CHECK(player_copies(cb.scene, "alice") == 1);
    const Entity bob_on_a = ca.find("bob");
    CHECK(get_var(ca.scene, bob_on_a, "hp").as_number() == doctest::Approx(42.0));
    CHECK(horizontal(ca.position(bob_on_a), {10, 1, 0}) < 0.05f);
    CHECK(a.clients()[1].player == bob_on_a);
    cd = s.server->client_diagnostics();
    CHECK(cd[0].hidden_players == 0);
    CHECK(cd[0].scoped_spawns == 1);

    // Inside the hysteresis band (30..36 m) bob stays; beyond it he is culled, then comes back.
    srv.world().get<Transform>(pb)->position = {33, 1, 0};
    s.step(15);
    CHECK(player_copies(ca.scene, "bob") == 1);
    srv.world().get<Transform>(pb)->position = {40, 1, 0};
    s.step(15);
    CHECK(player_copies(ca.scene, "bob") == 0);
    CHECK(a.clients()[1].player.is_null());
    CHECK(s.server->client_diagnostics()[0].scoped_despawns == 2); // bob also started next to alice
    // Moving him while hidden, then back: he reappears where he is, and keeps updating.
    REQUIRE(set_var(srv, pb, "hp", json::Value(5.0)).ok());
    srv.world().get<Transform>(pb)->position = {80, 1, 0};
    s.step(10);
    srv.world().get<Transform>(pb)->position = {-12, 1, 3};
    s.step(20);
    REQUIRE(player_copies(ca.scene, "bob") == 1);
    const Entity again = ca.find("bob");
    CHECK(get_var(ca.scene, again, "hp").as_number() == doctest::Approx(5.0));
    CHECK(horizontal(ca.position(again), {-12, 1, 3}) < 0.05f);
    srv.world().get<Transform>(pb)->position = {-6, 1, 6};
    s.step(30);
    CHECK(horizontal(ca.position(again), {-6, 1, 6}) < 0.05f);
    CHECK(a.diagnostics().snapshots_received > 0);

    // Bob reaches the far marker: its state catches up on him.
    srv.world().get<Transform>(pb)->position = {500, 1, 5};
    s.step(20);
    CHECK(get_var(cb.scene, marker_b, "loot").as_number() == doctest::Approx(7.0));
    CHECK(player_copies(ca.scene, "bob") == 0);

    // A hidden character leaving the game despawns only where it was known; nothing breaks.
    b.disconnect(0);
    s.step(20);
    CHECK(s.server->client_diagnostics().size() == 1);
    CHECK(s.server->client_diagnostics()[0].hidden_players == 0);
    CHECK(player_copies(ca.scene, "bob") == 0);
}

TEST_CASE("interest: without scoped existence every client knows every character (ADR-0703 default)") {
    ServerOptions so;
    so.spawn_spacing = 0;
    Session s(scoped_file(30.0f), so);
    NetClient& a = s.add_client("alice");
    NetClient& b = s.add_client("bob");
    s.step(20);
    REQUIRE(a.connected());
    REQUIRE(b.connected());
    s.server_peer.scene.world().get<Transform>(s.server_player(2))->position = {200, 1, 0};
    s.step(20);
    CHECK(player_copies(s.peers[0]->scene, "bob") == 1);
    CHECK(s.server->client_diagnostics()[0].hidden_players == 0);
}

TEST_CASE("interest: a per-client bandwidth cap holds, and nearby entities update more often (ADR-0506)") {
    ServerOptions so;
    so.spawn_spacing = 0;
    so.snapshot_budget = 1200;
    so.client_bandwidth_kbps = 48; // 6000 bytes/s: about 200 bytes per snapshot at 30 Hz
    so.priority_distance = 4;
    // 15 x 15 markers 2 m apart, always relevant (radius large), all spinning.
    Session s(interest_file("bandwidth", 15, 2.0f, 1000.0f), so);
    NetClient& c = s.add_client("viewer");
    s.step(60);
    REQUIRE(c.connected());
    Scene& srv = s.server_peer.scene;
    const Entity player = s.server_player(1);
    REQUIRE(player != scene::kNullEntity);
    srv.world().get<Transform>(player)->position = {-14, 1, -14}; // at the corner marker
    const auto before = s.server->replication();
    std::uint64_t sent_before = s.server->client_diagnostics()[0].bytes_sent;
    s.step(300); // 5 s
    const auto cd = s.server->client_diagnostics();
    REQUIRE(cd.size() == 1);
    const double kbps = static_cast<double>(cd[0].bytes_sent - sent_before) * 8.0 / 1000.0 / 5.0;
    MESSAGE("capped client: ", kbps, " kbit/s over 5 s, rolling ", cd[0].send_kbps, ", deferred ", cd[0].entities_deferred,
            " of ", cd[0].relevant_entities, ", throttled ", cd[0].snapshots_throttled);
    CHECK(kbps <= 48.0 * 1.05);
    CHECK(kbps >= 48.0 * 0.6); // the allowance is used, not wasted
    CHECK(cd[0].send_kbps <= 48.0f * 1.15f);
    CHECK(cd[0].entities_deferred > 0);
    CHECK(cd[0].relevant_entities >= 225);

    // Updates per marker over the window: the 9 nearest got clearly more than the 9 farthest.
    const auto after = s.server->replication();
    auto updates_of = [&](const std::string& name) {
        const Entity e = s.server_peer.find(name);
        std::uint64_t a = 0, b = 0;
        for (const auto& r : before)
            if (r.entity == e) a = r.updates;
        for (const auto& r : after)
            if (r.entity == e) b = r.updates;
        return b - a;
    };
    std::uint64_t near_updates = 0, far_updates = 0;
    for (int y = 0; y < 3; ++y)
        for (int x = 0; x < 3; ++x) {
            near_updates += updates_of("Marker " + std::to_string(y * 15 + x));
            far_updates += updates_of("Marker " + std::to_string((14 - y) * 15 + (14 - x)));
        }
    MESSAGE("updates: 9 nearest ", near_updates, ", 9 farthest ", far_updates);
    CHECK(far_updates > 0);                // nothing starves
    CHECK(near_updates > far_updates * 3); // but distance decides the share
}

TEST_CASE("interest grid: queries match a brute-force scan for mixed radii and cell sizes (ADR-0594)") {
    for (const float cell : {0.0f, 3.0f, 40.0f}) {
        CAPTURE(cell);
        ServerOptions so;
        so.spawn_spacing = 0;
        so.interest_cell = cell;
        so.snapshot_budget = 60000;
        // 20 x 20 markers 5 m apart; radii cycle through always (0), small, medium and huge.
        Session s(interest_file("grid", 20, 5.0f, 10.0f), so);
        s.add_client("viewer");
        s.step(60);
        Scene& srv = s.server_peer.scene;
        const Entity player = s.server_player(1);
        REQUIRE(player != scene::kNullEntity);
        const float radii[] = {0.0f, 4.0f, 12.0f, 30.0f, 500.0f, 7.5f};
        std::vector<Entity> markers;
        for (int i = 0; i < 400; ++i) {
            const Entity m = s.server_peer.find("Marker " + std::to_string(i));
            REQUIRE(m != scene::kNullEntity);
            srv.world().get<NetworkIdentityComponent>(m)->relevancy_radius = radii[i % 6];
            markers.push_back(m);
        }
        auto expected_markers = [&](math::Vec3 at) {
            std::uint32_t n = 0;
            for (const Entity m : markers) {
                const float r = srv.world().get<NetworkIdentityComponent>(m)->relevancy_radius;
                n += r <= 0 || math::length(srv.world().get<Transform>(m)->position - at) <= r;
            }
            return n;
        };
        // Far away only the always-relevant markers and the non-marker entities count.
        srv.world().get<Transform>(player)->position = {10000, 1, 10000};
        s.step(3);
        const std::uint32_t others = s.server->client_diagnostics()[0].relevant_entities - expected_markers({10000, 1, 10000});
        const math::Vec3 path[] = {{0, 1, 0}, {-47.5f, 1, -47.5f}, {13.1f, 1, -22.7f}, {48, 1, 3}, {-200, 1, 60}, {2.5f, 9, 2.5f}};
        const auto tests_before = s.server->diagnostics().interest_tests;
        for (const math::Vec3& at : path) {
            CAPTURE(at.x);
            CAPTURE(at.z);
            srv.world().get<Transform>(player)->position = at;
            s.step(3);
            CHECK(s.server->client_diagnostics()[0].relevant_entities == others + expected_markers(at));
        }
        const auto d = s.server->diagnostics();
        CHECK(d.interest_cell >= 1.0f);
        if (cell > 0) CHECK(d.interest_cell == doctest::Approx(cell));
        // The grid visits fewer entities than testing all 400 markers on every tick would.
        if (cell == 0) CHECK(d.interest_tests - tests_before < 400u * 3u * std::size(path));
    }
}

TEST_CASE("interest grid: positions too far out for a cell index use the brute-force path (ADR-1406)") {
    ServerOptions so;
    so.spawn_spacing = 0;
    so.interest_cell = 3.0f;
    so.snapshot_budget = 60000;
    Session s(interest_file("far", 4, 5.0f, 10.0f), so);
    s.add_client("viewer");
    s.step(60);
    Scene& srv = s.server_peer.scene;
    const Entity player = s.server_player(1);
    REQUIRE(player != scene::kNullEntity);
    std::vector<Entity> markers;
    for (int i = 0; i < 16; ++i) {
        const Entity m = s.server_peer.find("Marker " + std::to_string(i));
        REQUIRE(m != scene::kNullEntity);
        srv.world().get<NetworkIdentityComponent>(m)->relevancy_radius = 4.0f;
        markers.push_back(m);
    }
    srv.world().get<Transform>(player)->position = {10000, 1, 10000};
    s.step(3);
    const std::uint32_t others = s.server->client_diagnostics()[0].relevant_entities;
    // A marker at 1e30 used to overflow the int64 cell cast; it must still be found next to the viewer.
    srv.world().get<Transform>(markers[0])->position = {1e30f, 0, 1e30f};
    srv.world().get<Transform>(markers[1])->position = {-1e30f, 0, 5};
    srv.world().get<Transform>(player)->position = {1e30f, 1, 1e30f};
    s.step(3);
    CHECK(s.server->client_diagnostics()[0].relevant_entities == others + 1);
    srv.world().get<Transform>(player)->position = {10000, 1, 10000};
    s.step(3);
    CHECK(s.server->client_diagnostics()[0].relevant_entities == others);
}

TEST_CASE("interest soak: 100 clients over a 200 m world stay within budget and converge (ADR-0506)") {
    const char* env = std::getenv("GAMUT_NET_SOAK_SECONDS"); // NOLINT(concurrency-mt-unsafe)
    const int seconds = env != nullptr && *env != '\0' ? std::max(3, std::atoi(env)) : 6;
    constexpr int kClients = 100;
    constexpr float kRadius = 30.0f;
    ServerOptions so;
    so.max_clients = kClients;
    so.spawn_spacing = 0;
    so.client_bandwidth_kbps = 96;
    so.priority_distance = 10;
    so.replicated_components = {"Tags"};
    // 400 markers 10 m apart over 190 m x 190 m, each relevant within 30 m.
    Session s(interest_file("soak", 20, 10.0f, kRadius), so);
    for (int i = 0; i < kClients; ++i) s.add_client(("p" + std::to_string(i)).c_str());
    s.step(60);
    for (const auto& c : s.clients) REQUIRE(c->connected());
    Scene& srv = s.server_peer.scene;
    // Spread the players over the world (deterministically) and keep them walking slowly.
    std::vector<Entity> players;
    std::vector<math::Vec3> heading;
    for (std::uint16_t id = 1; id <= kClients; ++id) {
        const Entity e = s.server_player(id);
        REQUIRE(e != scene::kNullEntity);
        players.push_back(e);
        const float a = static_cast<float>(id) * 2.39996f;
        const float r = 90.0f * std::sqrt(static_cast<float>(id) / kClients);
        srv.world().get<Transform>(e)->position = {r * std::sin(a), 1, r * std::cos(a)};
        heading.push_back(math::Vec3{std::cos(a), 0, -std::sin(a)} * 1.5f);
    }
    std::vector<Entity> markers;
    for (int i = 0; i < 400; ++i) markers.push_back(s.server_peer.find("Marker " + std::to_string(i)));

    using clock = std::chrono::steady_clock;
    double server_ms = 0, worst_ms = 0;
    std::vector<std::uint64_t> sent_at(kClients, 0);
    const int frames = seconds * 60;
    const int warmup = 60;
    for (int f = 0; f < frames; ++f) {
        for (std::size_t i = 0; i < players.size(); ++i) srv.world().get<Transform>(players[i])->position += heading[i] * kDt;
        // Gameplay state: 20 markers change a variable every tick, a tag every second; nothing
        // changes in the last second so every client can settle.
        if (f < frames - 60) {
            for (int k = 0; k < 20; ++k) {
                const std::size_t m = static_cast<std::size_t>((f * 20 + k) * 7919) % markers.size();
                REQUIRE(set_var(srv, markers[m], "hp", json::Value(static_cast<double>(f))).ok());
            }
            if (f % 60 == 0) {
                const std::size_t m = static_cast<std::size_t>(f / 60) * 37 % markers.size();
                gameplay::add_tag(srv, markers[m], "Wave" + std::to_string(f / 60));
            }
        }
        if (f == warmup)
            for (const auto& cd : s.server->client_diagnostics()) sent_at[cd.id - 1] = cd.bytes_sent;
        const auto t0 = clock::now();
        s.server_peer.tick();
        const double ms = std::chrono::duration<double, std::milli>(clock::now() - t0).count();
        if (f >= warmup) {
            server_ms += ms;
            worst_ms = std::max(worst_ms, ms);
        }
        for (auto& p : s.peers) p->tick();
    }
    for (const auto& c : s.clients) CHECK(c->connected());

    // Bandwidth: every client within its cap over the measured window.
    const double window = static_cast<double>(frames - warmup) / 60.0;
    double most_kbps = 0, total_kbps = 0;
    std::uint64_t catchups = 0;
    const auto cds = s.server->client_diagnostics();
    REQUIRE(cds.size() == kClients);
    for (const auto& cd : cds) {
        const double kbps = static_cast<double>(cd.bytes_sent - sent_at[cd.id - 1]) * 8.0 / 1000.0 / window;
        most_kbps = std::max(most_kbps, kbps);
        total_kbps += kbps;
        catchups += cd.state_catchups;
    }
    CHECK(most_kbps <= 96.0 * 1.05);

    // Convergence: every marker relevant to a client shows the server's variable and tags, and a
    // rotation from the last second; markers out of range received no variable traffic since
    // they left (spot-checked through the replication counters below).
    std::size_t relevant_pairs = 0, var_ok = 0, tag_ok = 0, fresh = 0;
    for (int ci = 0; ci < kClients; ++ci) {
        Peer& p = *s.peers[static_cast<std::size_t>(ci)];
        const math::Vec3 at = srv.world().get<Transform>(players[static_cast<std::size_t>(ci)])->position;
        for (std::size_t m = 0; m < markers.size(); ++m) {
            const auto* xf = srv.world().get<Transform>(markers[m]);
            if (math::length(xf->position - at) > kRadius - 3.0f) continue; // well inside the radius
            ++relevant_pairs;
            const Entity mc = p.find("Marker " + std::to_string(m));
            REQUIRE(mc != scene::kNullEntity);
            const json::Value want = get_var(srv, markers[m], "hp");
            const json::Value got = get_var(p.scene, mc, "hp");
            var_ok += want.is_null() ? got.is_null() : (got.is_number() && got.as_number() == want.as_number());
            tag_ok += gameplay::tags_of(srv, markers[m]) == gameplay::tags_of(p.scene, mc);
            fresh += rotation_dot(xf->rotation, p.scene.world().get<Transform>(mc)->rotation) > std::cos(math::radians(90.0f) * 0.5f);
        }
    }
    // What broadcasting every variable change to every client would have cost.
    std::uint64_t var_updates = 0;
    for (const auto& r : s.server->replication()) var_updates += r.var_updates;
    const std::uint64_t broadcast_updates = static_cast<std::uint64_t>(frames - 60) * 20 * kClients;
    MESSAGE("soak ", seconds, " s, ", kClients, " clients, 400 markers: server tick mean ", server_ms / (frames - warmup),
            " ms, worst ", worst_ms, " ms; client kbit/s max ", most_kbps, ", mean ", total_kbps / kClients, "; ",
            relevant_pairs, " relevant pairs, var ok ", var_ok, ", tags ok ", tag_ok, ", fresh ", fresh, "; variable updates sent ",
            var_updates, " vs ", broadcast_updates, " broadcast; catch-ups ", catchups);
    REQUIRE(relevant_pairs > 0);
    CHECK(var_ok == relevant_pairs);
    CHECK(tag_ok == relevant_pairs);
    CHECK(fresh == relevant_pairs);
    CHECK(var_updates * 4 < broadcast_updates); // interest management cut variable traffic by > 4x
    CHECK(catchups > 0);
}

// ---- run-time spawned networked entities (ADR-0709) --------------------------------------------

namespace {
int named(Scene& sc, std::string_view name) {
    int n = 0;
    sc.world().each<scene::Name>([&](Entity, scene::Name& nm) {
        if (nm.value == name) ++n;
    });
    return n;
}
} // namespace

TEST_CASE("spawned: entities the server creates at run time appear on clients with their subtree") {
    Session s(scoped_file(0.0f), ServerOptions{});
    NetClient& a = s.add_client("alice");
    s.step(20);
    REQUIRE(a.connected());
    Scene& srv = s.server_peer.scene;
    // A server script would instantiate a prefab; build the same thing by hand.
    const Entity crate = srv.create("Crate");
    srv.world().get<Transform>(crate)->position = {3, 0, 4};
    srv.world().add<NetworkIdentityComponent>(crate);
    const Entity lid = srv.create("Lid", crate);
    srv.world().get<Transform>(lid)->scale = {2, 0.5f, 2};
    REQUIRE(set_var(srv, crate, "hp", json::Value(3.0)).ok());
    s.step(10);
    Peer& ca = *s.peers[0];
    REQUIRE(named(ca.scene, "Crate") == 1);
    const Entity crate_a = ca.find("Crate");
    CHECK(ca.scene.uuid(crate_a) == srv.uuid(crate));
    const Entity lid_a = ca.scene.find_descendant(crate_a, "Lid");
    REQUIRE_FALSE(lid_a.is_null());
    CHECK(ca.scene.world().get<Transform>(lid_a)->scale.x == doctest::Approx(2.0f));
    CHECK(horizontal(ca.position(crate_a), {3, 0, 4}) < 0.05f);
    CHECK(get_var(ca.scene, crate_a, "hp").as_number() == doctest::Approx(3.0));
    // It moves with the server.
    srv.world().get<Transform>(crate)->position = {8, 0, -2};
    s.step(30);
    CHECK(horizontal(ca.position(crate_a), {8, 0, -2}) < 0.05f);
    // A spawned child with its own identity binds to the copy built with its parent.
    const Entity gem = srv.create("Gem", crate);
    srv.world().add<NetworkIdentityComponent>(gem);
    s.step(10);
    CHECK(named(ca.scene, "Gem") == 1);
    // A late joiner gets the current state, built once.
    NetClient& b = s.add_client("bob");
    s.step(20);
    REQUIRE(b.connected());
    Peer& cb = *s.peers[1];
    CHECK(named(cb.scene, "Crate") == 1);
    CHECK(named(cb.scene, "Gem") == 1);
    CHECK(named(cb.scene, "Lid") == 1);
    CHECK(horizontal(cb.position(cb.find("Crate")), {8, 0, -2}) < 0.05f);
    CHECK(get_var(cb.scene, cb.find("Crate"), "hp").as_number() == doctest::Approx(3.0));
    // Destroying it removes it everywhere, children included.
    srv.destroy(crate);
    s.step(10);
    CHECK(named(ca.scene, "Crate") == 0);
    CHECK(named(ca.scene, "Lid") == 0);
    CHECK(named(ca.scene, "Gem") == 0);
    CHECK(named(cb.scene, "Crate") == 0);
    // Level entities are still bound, not rebuilt.
    CHECK(named(ca.scene, "Far Marker") == 1);
}

TEST_CASE("spawned: scoped existence builds a spawned entity only near the player and rebuilds it on return") {
    ServerOptions so;
    so.spawn_spacing = 0;
    so.scoped_existence = true;
    Session s(scoped_file(30.0f), so);
    NetClient& a = s.add_client("alice");
    s.step(20);
    REQUIRE(a.connected());
    Scene& srv = s.server_peer.scene;
    const Entity pa = s.server_player(1);
    REQUIRE(pa != scene::kNullEntity);
    srv.world().get<Transform>(pa)->position = {0, 1, 0};
    const Entity pickup = srv.create("Pickup");
    srv.world().get<Transform>(pickup)->position = {300, 1, 0};
    srv.world().add<NetworkIdentityComponent>(pickup).relevancy_radius = 20.0f;
    s.step(10);
    Peer& ca = *s.peers[0];
    CHECK(named(ca.scene, "Pickup") == 0); // far: not even built
    srv.world().get<Transform>(pa)->position = {290, 1, 0};
    s.step(20);
    REQUIRE(named(ca.scene, "Pickup") == 1);
    CHECK(horizontal(ca.position(ca.find("Pickup")), {300, 1, 0}) < 0.05f);
    srv.world().get<Transform>(pa)->position = {0, 1, 0};
    s.step(20);
    CHECK(named(ca.scene, "Pickup") == 0); // culled
    srv.world().get<Transform>(pickup)->position = {10, 1, 5}; // moved while hidden
    s.step(20);
    REQUIRE(named(ca.scene, "Pickup") == 1);
    CHECK(horizontal(ca.position(ca.find("Pickup")), {10, 1, 5}) < 0.05f);
}

TEST_CASE("world streaming: the server streams cells around players and replicates their networked entities (ADR-0714)") {
    register_all();
    world::register_components();
    // One cell 0..100 in X with static ground (not networked) and a networked barrel with a hoop.
    const fs::Path root = script_dir() / "net_world";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "cells");
    Uuid barrel_id;
    {
        Scene cs;
        const Entity ground = cs.create("Ground");
        cs.world().get<Transform>(ground)->position = {50, 0, 0};
        const Entity barrel = cs.create("Barrel");
        cs.world().get<Transform>(barrel)->position = {40, 1, 0};
        cs.world().add<NetworkIdentityComponent>(barrel);
        cs.create("Hoop", barrel);
        barrel_id = cs.uuid(barrel);
        REQUIRE(cs.save_file(root / "cells" / "c0.vscene").ok());
    }
    world::WorldDesc desc;
    desc.load_radius = 30.0f;
    desc.unload_margin = 10.0f;
    world::CellDesc cell;
    cell.id = Uuid::generate();
    cell.name = "c0";
    cell.scene = "cells/c0.vscene";
    cell.bounds.min = {0, -10, -50};
    cell.bounds.max = {100, 10, 50};
    desc.cells.push_back(cell);

    ServerOptions so;
    so.spawn_spacing = 0;
    so.streamed = [](const Scene& sc, Entity e) { return sc.world().get<world::CellMember>(e) != nullptr; };
    Session s(scoped_file(0.0f), so);
    Scene& srv = s.server_peer.scene;
    world::StreamerSettings server_settings;
    server_settings.skip_existing = true;
    world::WorldStreamer server_world(desc, root, nullptr, {}, server_settings);
    auto near = [](float x) { return std::vector<world::StreamingSource>{world::StreamingSource{{x, 1, 0}, 1.0f}}; };
    // The cell is already loaded on the server when the session begins (first tick), so without
    // `streamed` its barrel would be announced as a level entity clients cannot find.
    server_world.update(srv, near(50));
    REQUIRE(server_world.state(cell.id) == world::CellState::Active);

    NetClient& a = s.add_client("alice");
    Peer& ca = *s.peers[0];
    world::StreamerSettings client_settings;
    client_settings.skip_components = {"NetworkIdentity"};
    client_settings.skip_existing = true;
    world::WorldStreamer client_world(desc, root, nullptr, {}, client_settings);
    auto both = [&](int frames, float server_x, float client_x) {
        for (int i = 0; i < frames; ++i) {
            s.step();
            server_world.update(srv, near(server_x));
            client_world.update(ca.scene, near(client_x));
        }
    };
    both(20, 50, 50);
    REQUIRE(a.connected());
    REQUIRE(client_world.state(cell.id) == world::CellState::Active);
    // Exactly one barrel and one hoop on the client: built by the network, not by the cell.
    CHECK(named(ca.scene, "Barrel") == 1);
    CHECK(named(ca.scene, "Hoop") == 1);
    CHECK(named(ca.scene, "Ground") == 1);
    const Entity barrel_a = ca.find("Barrel");
    CHECK(ca.scene.uuid(barrel_a) == barrel_id);
    CHECK(ca.scene.world().get<world::CellMember>(barrel_a) == nullptr);
    CHECK(client_world.stats().skipped_entities == 2);
    // The server moves it; the client follows.
    srv.world().get<Transform>(srv.find(barrel_id))->position = {60, 1, 5};
    both(30, 50, 50);
    CHECK(horizontal(ca.position(barrel_a), {60, 1, 5}) < 0.05f);

    // The client walks away: its cell unloads, the server-owned barrel stays and keeps updating.
    both(5, 50, 500);
    CHECK(client_world.state(cell.id) == world::CellState::Unloaded);
    CHECK(named(ca.scene, "Ground") == 0);
    REQUIRE(named(ca.scene, "Barrel") == 1);
    srv.world().get<Transform>(srv.find(barrel_id))->position = {20, 1, -5};
    both(30, 50, 500);
    CHECK(horizontal(ca.position(ca.find("Barrel")), {20, 1, -5}) < 0.05f);
    // Coming back reloads only the static content; still one barrel.
    both(5, 50, 50);
    CHECK(client_world.state(cell.id) == world::CellState::Active);
    CHECK(named(ca.scene, "Ground") == 1);
    CHECK(named(ca.scene, "Barrel") == 1);

    // The server's players leave the cell: the server unloads it, keeping the barrel's state,
    // and the barrel leaves every client. When they come back it is replicated again where the
    // server last had it.
    both(20, 1000, 50);
    CHECK(server_world.state(cell.id) == world::CellState::Unloaded);
    CHECK(named(ca.scene, "Barrel") == 0);
    CHECK(named(ca.scene, "Hoop") == 0);
    both(30, 50, 50);
    REQUIRE(server_world.state(cell.id) == world::CellState::Active);
    REQUIRE(named(ca.scene, "Barrel") == 1);
    CHECK(named(ca.scene, "Hoop") == 1);
    CHECK(horizontal(ca.position(ca.find("Barrel")), {20, 1, -5}) < 0.05f);
    std::filesystem::remove_all(root);
}

TEST_CASE("profile link answers scene and entity requests for the remote inspector (ADR-1069)") {
    MemoryNetwork network;
    ProfileServerOptions so;
    so.port = 27962;
    so.interval = 0.25;
    auto server = ProfileServer::listen(so, std::move(network.listen(27962)).value());
    REQUIRE(server);
    scene::Scene world;
    const scene::Entity root = world.create("Arena");
    const scene::Entity lamp = world.create("Lamp", root);
    world.world().add<scene::LightComponent>(lamp).intensity = 7.5f;
    world.create("Player");
    const auto make = [] { return profiler::FrameReport{}; };
    auto client = ProfileClient::connect("memory", 27962, network.endpoint());
    REQUIRE(client);
    CHECK_FALSE((*client)->request_scene()); // not connected yet
    double t = 0.0;
    const auto pump = [&](int frames) {
        for (int i = 0; i < frames; ++i) {
            t += 1.0 / 60.0;
            (*client)->update(t);
            (*server)->update(t, make, &world);
        }
        (*client)->update(t);
    };
    pump(10);
    REQUIRE((*client)->connected());
    REQUIRE((*client)->request_scene());
    pump(5);
    REQUIRE((*client)->scene());
    const json::Value& tree = *(*client)->scene();
    CHECK(tree["total"].as_int() == 3);
    CHECK_FALSE(tree["truncated"].as_bool());
    const json::Value& list = tree["entities"];
    REQUIRE(list.size() == 3);
    std::int64_t lamp_index = -1;
    for (std::size_t i = 0; i < list.size(); ++i)
        if (list[i]["name"].as_string_or("") == "Lamp") lamp_index = static_cast<std::int64_t>(i);
    REQUIRE(lamp_index >= 0);
    const json::Value& lamp_item = list[static_cast<std::size_t>(lamp_index)];
    const std::int64_t parent = lamp_item["parent"].as_int(-1);
    REQUIRE(parent >= 0);
    CHECK(list[static_cast<std::size_t>(parent)]["name"].as_string_or("") == "Arena");
    CHECK(lamp_item["id"].as_string_or("") == world.uuid(lamp).to_string());
    // One entity's components come back as the serializer saves them.
    REQUIRE((*client)->request_entity(world.uuid(lamp)));
    pump(5);
    REQUIRE((*client)->entity());
    const json::Value& ent = *(*client)->entity();
    CHECK(ent["found"].as_bool());
    CHECK(ent["name"].as_string_or("") == "Lamp");
    bool saw_intensity = false;
    for (const auto& [name, data] : ent["components"].as_object())
        if (const json::Value* v = data.find("intensity")) saw_intensity = saw_intensity || v->as_number() == doctest::Approx(7.5);
    if (!saw_intensity) MESSAGE(json::stringify(ent, false));
    CHECK(saw_intensity);
    // A destroyed entity is reported as gone, not as stale values.
    const Uuid lamp_id = world.uuid(lamp);
    world.destroy(lamp);
    REQUIRE((*client)->request_entity(lamp_id));
    pump(5);
    REQUIRE((*client)->entity());
    CHECK_FALSE((*(*client)->entity())["found"].as_bool());
    // The frame-report-only overload holds requests until a scene is offered.
    const auto received = (*client)->scenes_received();
    REQUIRE((*client)->request_scene());
    for (int i = 0; i < 5; ++i) {
        t += 1.0 / 60.0;
        (*client)->update(t);
        (*server)->update(t, make);
    }
    (*client)->update(t);
    CHECK((*client)->scenes_received() == received);
    pump(3);
    CHECK((*client)->scenes_received() == received + 1);
    CHECK((*(*client)->scene())["total"].as_int() == 2);
}

TEST_CASE("profile link streams frame reports to a viewer (ADR-0964)") {
    MemoryNetwork network;
    ProfileServerOptions so;
    so.port = 27961;
    so.target = "arena (Vulkan)";
    so.interval = 0.25;
    auto server = ProfileServer::listen(so, std::move(network.listen(27961)).value());
    REQUIRE(server);
    int made = 0;
    const auto make = [&] {
        ++made;
        profiler::FrameReport r;
        r.frames = 120;
        r.mean_ms = 16.6;
        r.p95_ms = 18.0;
        r.last_ms = 15.0 + made;
        r.scopes.push_back({.name = "sim.tick", .mean_ms = 2.5, .p95_ms = 3.0, .max_ms = 4.0, .last_ms = 2.0, .calls_per_frame = 1.0});
        r.gpu_frames = 100;
        r.gpu_mean_ms = 6.0;
        r.gpu_passes.push_back({.name = "main", .mean_ms = 4.0});
        r.counters.emplace_back("frame.draw_calls", 42.0);
        return r;
    };
    // No reports are built before anyone watches.
    (*server)->update(0.0, make);
    CHECK(made == 0);
    auto client = ProfileClient::connect("memory", 27961, network.endpoint());
    REQUIRE(client);
    double t = 0.0;
    for (int i = 0; i < 20 && !(*client)->latest(); ++i) {
        t += 1.0 / 60.0;
        (*server)->update(t, make);
        (*client)->update(t);
    }
    REQUIRE((*client)->connected());
    CHECK((*server)->viewers() == 1);
    CHECK((*client)->target() == "arena (Vulkan)");
    REQUIRE((*client)->latest());
    const profiler::FrameReport& got = *(*client)->latest();
    CHECK(got.frames == 120);
    CHECK(got.p95_ms == doctest::Approx(18.0));
    REQUIRE(got.scopes.size() == 1);
    CHECK(got.scopes[0].name == "sim.tick");
    CHECK(got.scopes[0].mean_ms == doctest::Approx(2.5));
    CHECK(got.gpu_mean_ms == doctest::Approx(6.0));
    REQUIRE(got.counters.size() == 1);
    CHECK(got.counters[0].second == doctest::Approx(42.0));
    // The interval paces reports: one second of frames gives about four.
    const auto before = (*client)->reports_received();
    for (int i = 0; i < 60; ++i) {
        t += 1.0 / 60.0;
        (*server)->update(t, make);
        (*client)->update(t);
    }
    CHECK((*client)->reports_received() - before >= 3);
    CHECK((*client)->reports_received() - before <= 5);
    CHECK((*client)->history().size() == (*client)->reports_received());
    // A reset request reaches the player.
    (*client)->request_reset();
    for (int i = 0; i < 5; ++i) {
        t += 1.0 / 60.0;
        (*client)->update(t);
        (*server)->update(t, make);
    }
    CHECK((*server)->take_reset_request());
    CHECK_FALSE((*server)->take_reset_request());
    // The player going away is reported, not silently stale.
    server->reset();
    for (int i = 0; i < 600 && (*client)->connected(); ++i) {
        t += 0.05;
        (*client)->update(t);
    }
    CHECK_FALSE((*client)->connected());
    CHECK_FALSE((*client)->status().empty());
}

TEST_CASE("profile link trims an oversized report to the payload limit") {
    MemoryNetwork network;
    auto server = ProfileServer::listen({}, std::move(network.listen(27961)).value());
    REQUIRE(server);
    auto client = ProfileClient::connect("memory", 27961, network.endpoint());
    REQUIRE(client);
    const auto make = [] {
        profiler::FrameReport r;
        r.frames = 10;
        for (int i = 0; i < 4000; ++i)
            r.scopes.push_back({.name = "scope.with.a.fairly.long.name." + std::to_string(i), .mean_ms = 4000.0 - i});
        return r;
    };
    double t = 0.0;
    for (int i = 0; i < 30 && !(*client)->latest(); ++i) {
        t += 1.0 / 60.0;
        (*server)->update(t, make);
        (*client)->update(t);
    }
    REQUIRE((*client)->latest());
    const auto& scopes = (*client)->latest()->scopes;
    CHECK(scopes.size() < 4000);
    CHECK(scopes.size() > 100);
    CHECK(scopes.front().name == "scope.with.a.fairly.long.name.0"); // the most expensive kept
}

TEST_CASE("profile link with a password is encrypted and keeps strangers out (ADR-1226)") {
    MemoryNetwork network;
    ProfileServerOptions so;
    so.target = "arena (Vulkan)";
    so.password = "hunter2";
    so.interval = 0.1;
    auto server = ProfileServer::listen(so, std::move(network.listen(27963)).value());
    REQUIRE(server);
    CHECK((*server)->encrypted());
    const auto make = [] {
        profiler::FrameReport r;
        r.frames = 60;
        r.last_ms = 16.0;
        return r;
    };
    const auto run = [&](ProfileClient& c, double& t, int frames) {
        for (int i = 0; i < frames; ++i) {
            t += 1.0 / 30.0;
            (*server)->update(t, make);
            c.update(t);
        }
    };
    double t = 0.0;

    // The right password: reports arrive, and the client knows the link is encrypted.
    auto good = ProfileClient::connect("memory", 27963, network.endpoint(), "hunter2");
    REQUIRE(good);
    CHECK((*good)->encrypted());
    for (int i = 0; i < 120 && !(*good)->latest(); ++i) run(**good, t, 1);
    REQUIRE((*good)->latest());
    CHECK((*good)->target() == "arena (Vulkan)");
    CHECK((*server)->viewers() == 1);

    // A wrong password is turned away and told why; it never sees a report.
    auto wrong = ProfileClient::connect("memory", 27963, network.endpoint(), "letmein");
    REQUIRE(wrong);
    for (int i = 0; i < 300 && (*wrong)->status().empty(); ++i) run(**wrong, t, 1);
    CHECK_FALSE((*wrong)->connected());
    CHECK((*wrong)->status().find("password") != std::string::npos);
    CHECK_FALSE((*wrong)->latest());

    // A plain viewer cannot complete the handshake, cannot ask for the scene, and gets a hint.
    auto plain = ProfileClient::connect("memory", 27963, network.endpoint());
    REQUIRE(plain);
    CHECK_FALSE((*plain)->encrypted());
    for (int i = 0; i < 600 && (*plain)->status().empty(); ++i) run(**plain, t, 1);
    CHECK_FALSE((*plain)->latest());
    CHECK((*plain)->target().empty());
    CHECK((*server)->viewers() == 1);
}
