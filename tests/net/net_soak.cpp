// SPDX-License-Identifier: Apache-2.0
// Real-socket network soak (ADR-2617): a dedicated server and N clients over ENet UDP with
// encryption, in one process, in real time at 60 Hz. Clients connect to --connect, normally a
// tools/net/udp_proxy.py in front of --port that delays, drops, reorders and duplicates
// datagrams. Each client walks a Jolt character in circles, stops, jumps and looks around with
// a gamepad, so prediction, reconciliation, held and merged input and jitter buffers all work.
//
// Every --interval seconds a line of JSON goes to stdout; at the end a summary with every bound
// checked goes to --report. Exit code 0 = all bounds held, 1 = a bound failed, 2 = setup error.
// tools/net/soak.py runs the proxy and this program together.
#include "gamut/core/fs.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/net/net.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/script/script.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace gamut;
using namespace gamut::net;
using scene::Entity;
using scene::Scene;
using scene::Transform;

namespace {

constexpr float kDt = 1.0f / 60.0f;

struct Args {
    int clients{4};
    double seconds{60};
    double interval{60};
    std::uint16_t port{47000};
    std::string connect{"127.0.0.1:47001"};
    std::string report;
    // Published bounds (docs/NETWORKING.md, ADR-2617).
    double max_corrections_per_s{1.0};
    double max_p99_error{0.25};
    double max_final_gap{0.05};
    double max_rss_growth_mb{64};
    double max_server_p99_ms{8};
};

bool parse(int argc, char** argv, Args& a) {
    for (int i = 1; i < argc; ++i) {
        const std::string_view k = argv[i];
        const auto val = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
        const char* v = nullptr;
        if (k == "--help") {
            std::printf("gamut_net_soak [--clients N] [--seconds S] [--interval S] [--port P] [--connect HOST:PORT]\n"
                        "               [--report FILE] [--max-corrections-per-s X] [--max-p99-error M] [--max-final-gap M]\n"
                        "               [--max-rss-growth-mb MB] [--max-server-p99-ms MS]\n");
            std::exit(0);
        }
        if (!(v = val())) return false;
        if (k == "--clients") a.clients = std::atoi(v);
        else if (k == "--seconds") a.seconds = std::atof(v);
        else if (k == "--interval") a.interval = std::atof(v);
        else if (k == "--port") a.port = static_cast<std::uint16_t>(std::atoi(v));
        else if (k == "--connect") a.connect = v;
        else if (k == "--report") a.report = v;
        else if (k == "--max-corrections-per-s") a.max_corrections_per_s = std::atof(v);
        else if (k == "--max-p99-error") a.max_p99_error = std::atof(v);
        else if (k == "--max-final-gap") a.max_final_gap = std::atof(v);
        else if (k == "--max-rss-growth-mb") a.max_rss_growth_mb = std::atof(v);
        else if (k == "--max-server-p99-ms") a.max_server_p99_ms = std::atof(v);
        else return false;
    }
    return a.clients > 0 && a.clients <= 32 && a.seconds > 0 && a.interval > 0;
}

double rss_mb() {
#if defined(__linux__)
    std::ifstream f("/proc/self/statm");
    long pages = 0, resident = 0;
    if (f >> pages >> resident) return static_cast<double>(resident) * 4096.0 / (1024.0 * 1024.0);
#endif
    return 0;
}

void register_all() {
    physics::register_components();
    script::register_components();
    net::register_components();
    gameplay::register_components();
}

fs::Path work_dir() {
    const fs::Path d = std::filesystem::temp_directory_path() / "gamut_net_soak";
    std::filesystem::create_directories(d / "scripts");
    return d;
}

// A large floor and a first-person character template with a character controller.
Result<fs::Path> write_scene() {
    Scene s;
    const Entity floor = s.create("Floor");
    s.world().get<Transform>(floor)->position = {0, -0.5f, 0};
    s.world().add<physics::RigidBodyComponent>(floor).type = physics::BodyType::Static;
    s.world().add<physics::ColliderComponent>(floor).size = {400, 1, 400};
    const Entity player = s.create("Player");
    s.world().add<NetworkIdentityComponent>(player).player_template = true;
    s.world().add<physics::CharacterControllerComponent>(player);
    auto& fp = s.world().add<script::FirstPersonMovementComponent>(player);
    fp.head_bob = 0;
    fp.sway = 0;
    s.update_transforms();
    const fs::Path file = work_dir() / "soak.vscene";
    if (auto st = s.save_file(file); !st) return std::move(st).error();
    return file;
}

struct Machine {
    Scene scene;
    std::unique_ptr<script::ScriptHost> host;
    std::unique_ptr<physics::PhysicsWorld> physics_world;
    gameplay::ManualInput input;
    gameplay::Simulation sim;

    Status open(const fs::Path& file) {
        if (auto st = scene.load_file(file); !st) return st;
        script::HostOptions so;
        so.assets_root = work_dir();
        auto h = script::ScriptHost::create(so);
        if (!h) return std::move(h).error();
        host = std::move(*h);
        auto p = physics::PhysicsWorld::create();
        if (!p) return std::move(p).error();
        physics_world = std::move(*p);
        gameplay::add_builtin_systems(sim);
        script::add_script_systems(sim, *host);
        physics::add_physics_systems(sim, *physics_world);
        sim.input = &input;
        sim.fixed_frames = true; // as the player and `gamut serve` run network sessions (ADR-2613)
        return {};
    }
    void tick() {
        sim.tick(scene, kDt);
        input.end_frame();
    }
    math::Vec3 position(Entity e) {
        const auto* t = scene.world().get<Transform>(e);
        return t ? t->position : math::Vec3{};
    }
};

// What client `i` does at `t` seconds: walk in circles of its own size, stop for two seconds
// out of every twenty, jump now and then, and look up and down.
void drive(gameplay::ManualInput& in, int i, double t, bool moving) {
    const int right_x = gameplay::gamepad_axis_index("RightX");
    const int right_y = gameplay::gamepad_axis_index("RightY");
    in.set_gamepad_connected(0, true);
    const bool paused = std::fmod(t + i * 3.0, 20.0) > 18.0;
    const bool walk = moving && !paused;
    in.set_key("W", walk);
    in.set_key("LeftShift", walk && std::fmod(t + i, 9.0) < 3.0); // sprint a third of the time
    in.set_gamepad_axis(0, right_x, walk ? 0.25f + 0.05f * static_cast<float>(i % 4) : 0.0f);
    in.set_gamepad_axis(0, right_y, moving ? 0.3f * static_cast<float>(std::sin(t * 0.7 + i)) : 0.0f);
    const double period = 3.0 + static_cast<double>(i % 5);
    const double phase = std::fmod(t + i * 0.37, period);
    in.set_key("Space", moving && phase < kDt * 1.5);
}

double percentile(std::vector<float> v, double q) {
    if (v.empty()) return 0;
    const auto k = static_cast<std::size_t>(std::clamp(q, 0.0, 1.0) * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return v[k];
}

} // namespace

int main(int argc, char** argv) {
    Args a;
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr, "gamut_net_soak: bad arguments (see --help)\n");
        return 2;
    }
    register_all();
    auto file = write_scene();
    if (!file) return std::fprintf(stderr, "scene: %s\n", file.error().message.c_str()), 2;
    auto addr = parse_address(a.connect);
    if (!addr) return std::fprintf(stderr, "--connect: %s\n", addr.error().message.c_str()), 2;

    auto keys = generate_key_pair();
    if (!keys) return std::fprintf(stderr, "keys: %s\n", keys.error().message.c_str()), 2;
    Machine server_machine;
    if (auto st = server_machine.open(*file); !st) return std::fprintf(stderr, "server: %s\n", st.error().message.c_str()), 2;
    UdpOptions uo;
    uo.port = a.port;
    uo.bind_address = "127.0.0.1";
    uo.max_peers = static_cast<std::uint32_t>(a.clients) + 4;
    uo.max_peers_per_address = static_cast<std::uint32_t>(a.clients) + 4; // every client comes from the proxy
    auto st_udp = create_udp_transport(uo);
    if (!st_udp) return std::fprintf(stderr, "server udp: %s\n", st_udp.error().message.c_str()), 2;
    SecureOptions sso;
    sso.server_secret = keys->secret;
    ServerOptions so;
    so.game_id = "soak";
    so.max_clients = static_cast<std::uint16_t>(a.clients);
    NetServer server(with_encryption(std::move(*st_udp), sso), so);
    server.install(server_machine.sim);

    std::vector<std::unique_ptr<Machine>> machines;
    std::vector<std::unique_ptr<NetClient>> clients;
    for (int i = 0; i < a.clients; ++i) {
        auto m = std::make_unique<Machine>();
        if (auto st = m->open(*file); !st) return std::fprintf(stderr, "client: %s\n", st.error().message.c_str()), 2;
        auto t = create_udp_transport({});
        if (!t) return std::fprintf(stderr, "client udp: %s\n", t.error().message.c_str()), 2;
        SecureOptions cs;
        cs.expected_server_key = keys->public_key;
        ClientOptions co;
        co.host = addr->first;
        co.port = addr->second;
        co.name = std::format("soak{}", i);
        co.game_id = "soak";
        clients.push_back(std::make_unique<NetClient>(with_encryption(std::move(*t), cs), co));
        clients.back()->install(m->sim);
        machines.push_back(std::move(m));
    }

    using clock = std::chrono::steady_clock;
    const auto tick_all = [&](double t, bool moving, std::vector<float>* server_ms) {
        const auto s0 = clock::now();
        server_machine.tick();
        if (server_ms) server_ms->push_back(std::chrono::duration<float, std::milli>(clock::now() - s0).count());
        for (int i = 0; i < a.clients; ++i) {
            drive(machines[static_cast<std::size_t>(i)]->input, i, t, moving);
            machines[static_cast<std::size_t>(i)]->tick();
        }
    };
    // Join: everyone connected within 20 s.
    auto next = clock::now();
    const auto join_deadline = clock::now() + std::chrono::seconds(20);
    double t = 0;
    while (clock::now() < join_deadline) {
        tick_all(t, false, nullptr);
        t += kDt;
        next += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(next);
        if (std::all_of(clients.begin(), clients.end(), [](const auto& c) { return c->connected() && !c->local_player().is_null(); }) &&
            server.clients().size() == static_cast<std::size_t>(a.clients))
            break;
    }
    const auto joined = static_cast<int>(std::count_if(clients.begin(), clients.end(), [](const auto& c) { return c->connected(); }));
    if (joined != a.clients) {
        std::fprintf(stderr, "only %d of %d clients joined\n", joined, a.clients);
        return 1;
    }

    const double rss0 = rss_mb();
    std::vector<std::uint64_t> corr0(clients.size()), vcorr0(clients.size());
    std::vector<std::uint32_t> reconnect0(clients.size());
    for (std::size_t i = 0; i < clients.size(); ++i) {
        const auto d = clients[i]->diagnostics();
        corr0[i] = d.corrections;
        vcorr0[i] = d.velocity_corrections;
        reconnect0[i] = d.reconnects;
    }
    std::vector<float> errors, server_ms, rtts, window_errors, window_server_ms;
    int disconnected_frames = 0;
    const auto start = clock::now();
    auto next_report = start + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(a.interval));
    std::uint64_t frames = 0;
    double late_ms = 0;
    while (clock::now() - start < std::chrono::duration<double>(a.seconds)) {
        tick_all(t, true, &window_server_ms);
        t += kDt;
        ++frames;
        for (const auto& c : clients) {
            if (!c->connected()) ++disconnected_frames;
            const float e = c->diagnostics().prediction_error;
            window_errors.push_back(e);
        }
        next += std::chrono::microseconds(16667);
        const auto now = clock::now();
        if (now > next + std::chrono::milliseconds(100)) { // fell behind (a slow machine): do not spiral
            late_ms += std::chrono::duration<double, std::milli>(now - next).count();
            next = now;
        }
        std::this_thread::sleep_until(next);
        if (clock::now() >= next_report) {
            next_report += std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>(a.interval));
            const double elapsed = std::chrono::duration<double>(clock::now() - start).count();
            std::uint64_t corr = 0, vcorr = 0;
            float rtt = 0;
            for (std::size_t i = 0; i < clients.size(); ++i) {
                const auto d = clients[i]->diagnostics();
                corr += d.corrections - corr0[i];
                vcorr += d.velocity_corrections - vcorr0[i];
                rtt = std::max(rtt, d.rtt_ms);
            }
            std::printf("{\"t\": %.0f, \"corrections_per_client_s\": %.3f, \"velocity_corrections\": %llu, \"p99_error_m\": %.4f, "
                        "\"server_p99_ms\": %.3f, \"max_rtt_ms\": %.1f, \"rss_mb\": %.1f, \"disconnected_frames\": %d}\n",
                        elapsed, static_cast<double>(corr) / (elapsed * static_cast<double>(clients.size())),
                        static_cast<unsigned long long>(vcorr), percentile(window_errors, 0.99), percentile(window_server_ms, 0.99),
                        static_cast<double>(rtt), rss_mb(), disconnected_frames);
            std::fflush(stdout);
            errors.insert(errors.end(), window_errors.begin(), window_errors.end());
            server_ms.insert(server_ms.end(), window_server_ms.begin(), window_server_ms.end());
            window_errors.clear();
            window_server_ms.clear();
        }
    }
    errors.insert(errors.end(), window_errors.begin(), window_errors.end());
    server_ms.insert(server_ms.end(), window_server_ms.begin(), window_server_ms.end());
    const double elapsed = std::chrono::duration<double>(clock::now() - start).count();

    // Settle: everyone stops and the predictions must land where the server has them.
    for (int f = 0; f < 180; ++f) {
        tick_all(t, false, nullptr);
        t += kDt;
        next += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(next);
    }
    double corrections = 0, worst_gap = 0;
    std::uint64_t velocity_corrections = 0, holds = 0, merges = 0, violations = 0;
    std::uint32_t reconnects = 0;
    double max_rtt = 0;
    const auto server_clients = server.client_diagnostics();
    for (const auto& cd : server_clients) {
        holds += cd.input_holds;
        merges += cd.input_merges;
        violations += cd.violations;
    }
    for (std::size_t i = 0; i < clients.size(); ++i) {
        const auto d = clients[i]->diagnostics();
        corrections += static_cast<double>(d.corrections - corr0[i]);
        velocity_corrections += d.velocity_corrections - vcorr0[i];
        reconnects += d.reconnects - reconnect0[i];
        max_rtt = std::max(max_rtt, static_cast<double>(d.rtt_ms));
        const Entity local = clients[i]->local_player();
        Entity remote;
        for (const auto& c : server.clients())
            if (c.id == clients[i]->local_id()) remote = c.player;
        if (local.is_null() || remote.is_null()) {
            worst_gap = 1e9;
            continue;
        }
        worst_gap = std::max(worst_gap, static_cast<double>(math::length(machines[i]->position(local) - server_machine.position(remote))));
    }
    const double per_client_s = corrections / (elapsed * static_cast<double>(clients.size()));
    const double p99_error = percentile(errors, 0.99), p50_error = percentile(errors, 0.5);
    const double server_p99 = percentile(server_ms, 0.99);
    const double rss_growth = rss_mb() - rss0;
    struct Bound {
        const char* name;
        double value, limit;
        bool ok;
    };
    const std::vector<Bound> bounds{
        {"disconnected_frames", static_cast<double>(disconnected_frames), 0, disconnected_frames == 0},
        {"reconnects", static_cast<double>(reconnects), 0, reconnects == 0},
        {"corrections_per_client_s", per_client_s, a.max_corrections_per_s, per_client_s <= a.max_corrections_per_s},
        {"p99_prediction_error_m", p99_error, a.max_p99_error, p99_error <= a.max_p99_error},
        {"final_gap_m", worst_gap, a.max_final_gap, worst_gap <= a.max_final_gap},
        {"rss_growth_mb", rss_growth, a.max_rss_growth_mb, rss_growth <= a.max_rss_growth_mb},
        {"server_p99_ms", server_p99, a.max_server_p99_ms, server_p99 <= a.max_server_p99_ms},
        {"violations", static_cast<double>(violations), 0, violations == 0},
    };
    std::string json = std::format("{{\n  \"seconds\": {:.1f},\n  \"clients\": {},\n  \"frames\": {},\n  \"late_ms\": {:.1f},\n"
                                   "  \"p50_prediction_error_m\": {:.4f},\n  \"velocity_corrections\": {},\n  \"input_holds\": {},\n"
                                   "  \"input_merges\": {},\n  \"max_rtt_ms\": {:.1f},\n  \"bounds\": [\n",
                                   elapsed, a.clients, frames, late_ms, p50_error, velocity_corrections, holds, merges, max_rtt);
    bool ok = true;
    for (std::size_t i = 0; i < bounds.size(); ++i) {
        const Bound& b = bounds[i];
        ok = ok && b.ok;
        json += std::format("    {{\"name\": \"{}\", \"value\": {:.4f}, \"limit\": {:.4f}, \"ok\": {}}}{}\n", b.name, b.value, b.limit,
                            b.ok ? "true" : "false", i + 1 < bounds.size() ? "," : "");
    }
    json += std::format("  ],\n  \"ok\": {}\n}}\n", ok ? "true" : "false");
    std::fputs(json.c_str(), stdout);
    if (!a.report.empty()) std::ofstream(a.report) << json;
    for (auto& c : clients) c->disconnect(t);
    return ok ? 0 : 1;
}
