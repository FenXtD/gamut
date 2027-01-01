// SPDX-License-Identifier: Apache-2.0
// collab::Session: one-call share and join with invite codes (ADR-2607).
#include "doctest.h"

#include "gamut/collab/session.hpp"

#include <chrono>
#include <ostream>
#include <thread>
#include <vector>

using namespace gamut;
namespace collab = gamut::collab;
using json::Value;

namespace {

Value crate_snapshot(const Uuid& id, double hp) {
    Value health = Value::object();
    health.set("hp", hp);
    Value comps = Value::object();
    comps.set("TestHealth", health);
    Value e = Value::object();
    e.set("uuid", id.to_string());
    e.set("name", "Crate");
    e.set("components", comps);
    return e;
}

double hp(const scene::Scene& s, const Uuid& id) {
    const auto e = s.find(id);
    if (e.is_null()) return -1;
    return s.save_entity(e)["components"]["TestHealth"]["hp"].as_number(-1);
}

// What Studio does after an edit: apply it, then submit the undo step.
bool set_hp(scene::Scene& s, collab::Session& session, const Uuid& id, double value) {
    collab::EntityEdit e;
    e.uuid = id;
    e.before = collab::capture(s, {id}).front().snapshot;
    e.after = crate_snapshot(id, value);
    if (!collab::apply_states(s, {{id, e.after}})) return false;
    return session.submit(collab::Change{0, "Set hp", {e}});
}

struct Pump {
    double now{0};
    template <typename... S> void run(int frames, S&... sessions) {
        for (int i = 0; i < frames; ++i) {
            now += 0.01;
            (sessions.update(now), ...);
            if (i % 8 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    template <typename Pred, typename... S> bool until(Pred pred, S&... sessions) {
        for (int i = 0; i < 800; ++i) {
            if (pred()) return true;
            run(1, sessions...);
        }
        return pred();
    }
};

} // namespace

TEST_CASE("collab invite: format and parse round trip, tolerant of pasting") {
    collab::Invite in;
    in.host = "192.168.1.20";
    in.port = 27971;
    for (std::size_t i = 0; i < in.server_key.size(); ++i)
        in.server_key[i] = static_cast<std::uint8_t>(i * 7);
    in.password = "k3m9pqr2";
    const std::string text = collab::format_invite(in);
    CHECK(text.starts_with("gamut://collab/192.168.1.20:27971/"));
    auto back = collab::parse_invite(text);
    REQUIRE(back);
    CHECK(*back == in);
    // Chat apps add quotes, angle brackets, whitespace and trailing punctuation.
    for (const auto& pasted : std::vector<std::string>{"  " + text + "\n", "\"" + text + "\"", "<" + text + ">",
                                                       text + "/", text + ".", "GAMUT://COLLAB/" + text.substr(15)}) {
        auto p = collab::parse_invite(pasted);
        REQUIRE_MESSAGE(p, pasted);
        CHECK(*p == in);
    }
    // IPv6 and host names
    in.host = "fe80::1";
    auto v6 = collab::parse_invite(collab::format_invite(in));
    REQUIRE(v6);
    CHECK(v6->host == "fe80::1");
    in.host = "studio.example.com";
    CHECK(collab::parse_invite(collab::format_invite(in))->host == "studio.example.com");
    // a missing port means the default
    auto noport = collab::parse_invite("gamut://collab/10.0.0.2/" + net::key_to_hex(in.server_key) + "/pw");
    REQUIRE(noport);
    CHECK(noport->port == collab::kDefaultPort);
}

TEST_CASE("collab invite: damaged invites explain what is wrong") {
    const std::string key(64, 'a');
    for (const auto& bad : std::vector<std::string>{
             std::string(""), std::string("hello"), std::string("https://example.com"), "gamut://collab/",
             "gamut://collab/:27970/" + key + "/pw", "gamut://collab/1.2.3.4:0/" + key + "/pw",
             "gamut://collab/1.2.3.4:99999/" + key + "/pw", "gamut://collab/1.2.3.4:27970/abc/pw",
             "gamut://collab/1.2.3.4:27970/" + key, "gamut://collab/1.2.3.4:27970/" + key + "/",
             "gamut://collab/[::1/" + key + "/pw", "gamut://collab/1.2.3.4:27970/" + key + "/a/b"}) {
        auto p = collab::parse_invite(bad);
        CHECK_MESSAGE(!p, bad);
        if (!p) CHECK(p.error().message.find("not a Gamut invite") != std::string::npos);
    }
}

TEST_CASE("collab: local addresses are never empty") {
    const auto a = collab::local_addresses();
    REQUIRE_FALSE(a.empty());
    for (const auto& s : a)
        CHECK(collab::parse_invite("gamut://collab/" + s + ":1/" + std::string(64, '0') + "/p"));
}

TEST_CASE("collab session: share, join with the invite, and edit together over UDP") {
    scene::Scene host_doc;
    const Uuid crate = Uuid::generate();
    REQUIRE(host_doc.restore_entity(crate_snapshot(crate, 1)));
    collab::ShareOptions so;
    so.name = "Ana";
    so.port = 41910;
    so.advertised_host = "127.0.0.1";
    auto host = collab::Session::share(host_doc, so);
    REQUIRE(host);
    collab::Session& h = **host;
    CHECK(h.is_host());
    CHECK(h.live());
    CHECK(h.can_edit());
    CHECK(h.me() == collab::kHostUser);
    CHECK(h.status() == "Sharing: only you");
    auto inv = collab::parse_invite(h.invite());
    REQUIRE(inv);
    CHECK(inv->host == "127.0.0.1");
    CHECK(inv->port == h.port());
    CHECK(inv->password.size() == 16); // generated

    // A second share on the same port moves to the next free one.
    scene::Scene other_doc;
    auto second = collab::Session::share(other_doc, so);
    REQUIRE(second);
    CHECK((*second)->port() != h.port());
    second->reset();

    scene::Scene doc;
    auto joined = collab::Session::join(doc, "  " + h.invite() + "\n", {.name = "Ben"});
    REQUIRE(joined);
    collab::Session& c = **joined;
    CHECK_FALSE(c.is_host());
    Pump pump;
    REQUIRE(pump.until([&] { return c.live(); }, h, c));
    CHECK(hp(doc, crate) == 1); // the whole scene arrived
    CHECK(c.can_edit());
    CHECK(c.users().size() == 2);
    CHECK(h.status() == "Sharing: 2 people");
    CHECK(c.status().find("2 people") != std::string::npos);

    REQUIRE(set_hp(doc, c, crate, 5));
    REQUIRE(pump.until([&] { return hp(host_doc, crate) == 5; }, h, c));
    REQUIRE(set_hp(host_doc, h, crate, 9));
    REQUIRE(pump.until([&] { return hp(doc, crate) == 9; }, h, c));

    // Leaving as host ends it for everyone.
    h.leave();
    CHECK(h.closed());
    CHECK_FALSE(h.submit({}));
    REQUIRE(pump.until([&] { return c.closed(); }, c));
    CHECK(c.status().starts_with("Session ended"));
}

TEST_CASE("collab session: any clock works, including seconds since boot") {
    // Studio passes seconds since it started and a game might pass seconds since boot; a join made
    // before the first update must not look that old and time out at once.
    scene::Scene host_doc;
    const Uuid crate = Uuid::generate();
    REQUIRE(host_doc.restore_entity(crate_snapshot(crate, 3)));
    collab::ShareOptions so;
    so.name = "Ana";
    so.port = 41950;
    so.advertised_host = "127.0.0.1";
    auto host = collab::Session::share(host_doc, so);
    REQUIRE(host);
    scene::Scene doc;
    auto joined = collab::Session::join(doc, (*host)->invite(), {.name = "Ben"});
    REQUIRE(joined);
    Pump pump;
    pump.now = 86400.0 * 3; // three days of uptime
    REQUIRE(pump.until([&] { return (*joined)->live(); }, **host, **joined));
    CHECK(hp(doc, crate) == 3);
    REQUIRE(set_hp(doc, **joined, crate, 4));
    REQUIRE(pump.until([&] { return hp(host_doc, crate) == 4; }, **host, **joined));
}

TEST_CASE("collab session: a wrong password or an impostor host never gets in") {
    scene::Scene host_doc;
    collab::ShareOptions so;
    so.port = 41930;
    so.advertised_host = "127.0.0.1";
    so.password = "right-one";
    auto host = collab::Session::share(host_doc, so);
    REQUIRE(host);
    auto inv = collab::parse_invite((*host)->invite());
    REQUIRE(inv);

    collab::Invite wrong_pw = *inv;
    wrong_pw.password = "guess";
    collab::Invite wrong_key = *inv;
    wrong_key.server_key[0] ^= 0xFF;
    for (const auto& bad : {wrong_pw, wrong_key}) {
        scene::Scene doc;
        REQUIRE(doc.restore_entity(crate_snapshot(Uuid::generate(), 3)));
        auto joined = collab::Session::join(doc, collab::format_invite(bad), {.name = "Mallory"});
        REQUIRE(joined); // joining starts; the handshake fails
        Pump pump;
        for (int i = 0; i < 300; ++i)
            pump.run(1, **host, **joined);
        CHECK_FALSE((*joined)->live());
        CHECK((*host)->users().size() == 1);
    }
    CHECK_FALSE(collab::Session::join(host_doc, "not an invite"));
}
