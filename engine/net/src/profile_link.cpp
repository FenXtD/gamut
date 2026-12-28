// SPDX-License-Identifier: Apache-2.0
// Remote profiling link (ADR-0964); see profile_link.hpp for the protocol.
#include "gamut/net/profile_link.hpp"

#include "gamut/core/json.hpp"
#include "gamut/core/log.hpp"

#include <algorithm>
#include <cstdlib>
#include <format>
#include <span>

namespace gamut::net {

namespace {

std::span<const std::uint8_t> bytes(const std::string& s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

// The report message, dropping the cheapest scopes until it fits `limit` bytes.
std::string report_message(profiler::FrameReport report, std::size_t limit) {
    for (;;) {
        json::Value msg = json::Value::object();
        msg.set("type", "report");
        msg.set("report", profiler::report_value(report));
        std::string text = json::stringify(msg, false);
        if (text.size() <= limit || (report.scopes.empty() && report.gpu_passes.empty() && report.custom.empty())) return text;
        // scopes are sorted by mean time: drop the tail half
        if (!report.scopes.empty()) report.scopes.resize(report.scopes.size() / 2);
        else if (!report.custom.empty()) report.custom.resize(report.custom.size() / 2);
        else report.gpu_passes.resize(report.gpu_passes.size() / 2);
    }
}

std::string scene_message(const scene::Scene& scene, std::size_t limit) {
    for (std::size_t n = 4000;; n /= 2) {
        json::Value msg = json::Value::object();
        msg.set("type", "scene");
        msg.set("scene", scene_tree_value(scene, n));
        std::string text = json::stringify(msg, false);
        if (text.size() <= limit || n == 0) return text;
    }
}

std::string entity_message(const scene::Scene& scene, const Uuid& id, std::size_t limit) {
    json::Value msg = json::Value::object();
    msg.set("type", "entity");
    msg.set("entity", entity_value(scene, id));
    std::string text = json::stringify(msg, false);
    if (text.size() <= limit) return text;
    json::Value small = entity_value(scene, Uuid{});
    small.set("id", id.to_string());
    small.set("error", "the entity's components are larger than the link's packet limit");
    msg.set("entity", std::move(small));
    return json::stringify(msg, false);
}

} // namespace

std::string profile_password_from_env() {
    const char* v = std::getenv("GAMUT_PROFILE_PASSWORD");
    return v ? std::string(v) : std::string();
}

json::Value scene_tree_value(const scene::Scene& scene, std::size_t limit) {
    json::Value list = json::Value::array();
    std::size_t total = 0;
    const auto& serializers = scene::SerializerRegistry::instance().all();
    const auto visit = [&](auto&& self, scene::Entity e, std::int64_t parent) -> void {
        ++total;
        std::int64_t index = -1;
        if (list.size() < limit) {
            index = static_cast<std::int64_t>(list.size());
            json::Value item = json::Value::object();
            item.set("id", scene.uuid(e).to_string());
            const auto* name = scene.world().get<scene::Name>(e);
            item.set("name", name ? name->value : std::string());
            item.set("parent", static_cast<double>(parent));
            json::Value comps = json::Value::array();
            for (const scene::ComponentSerializer& sc : serializers)
                if (scene.world().get_raw(e, sc.id)) comps.push(json::Value(sc.name));
            item.set("components", std::move(comps));
            list.push(std::move(item));
        }
        for (const scene::Entity c : scene.children(e)) self(self, c, index);
    };
    for (const scene::Entity r : scene.roots()) visit(visit, r, -1);
    json::Value out = json::Value::object();
    out.set("entities", std::move(list));
    out.set("total", static_cast<double>(total));
    out.set("truncated", total > limit);
    return out;
}

json::Value entity_value(const scene::Scene& scene, const Uuid& id) {
    json::Value out = json::Value::object();
    out.set("id", id.to_string());
    const scene::Entity e = id.is_nil() ? scene::Entity{} : scene.find(id);
    const bool found = !e.is_null() && scene.world().alive(e);
    out.set("found", found);
    json::Value comps = json::Value::object();
    if (found) {
        const auto* name = scene.world().get<scene::Name>(e);
        out.set("name", name ? name->value : std::string());
        for (const scene::ComponentSerializer& sc : scene::SerializerRegistry::instance().all())
            if (const void* c = scene.world().get_raw(e, sc.id)) comps.set(sc.name, sc.save(c));
    }
    out.set("components", std::move(comps));
    return out;
}

Result<std::unique_ptr<ProfileServer>> ProfileServer::listen(const ProfileServerOptions& options, std::unique_ptr<Transport> transport) {
    auto server = std::unique_ptr<ProfileServer>(new ProfileServer());
    server->options_ = options;
    if (!transport) {
        UdpOptions udp;
        udp.port = options.port;
        udp.max_peers = 4;
        auto t = create_udp_transport(udp);
        if (!t) return make_error(t.error().code, std::format("profile server on port {}: {}", options.port, t.error().message));
        transport = std::move(t).value();
    }
    const std::string password = options.password.empty() ? profile_password_from_env() : options.password;
    if (!password.empty()) {
        auto keys = generate_key_pair();
        if (!keys) return make_error(keys.error().code, std::format("profile server: {}", keys.error().message));
        SecureOptions secure;
        secure.server_secret = keys->secret;
        secure.password = password;
        transport = with_encryption(std::move(transport), std::move(secure));
    }
    server->options_.password.clear(); // the secure layer keeps (and wipes) its own copy
    server->transport_ = std::move(transport);
    return server;
}

void ProfileServer::update(double now, const std::function<profiler::FrameReport()>& make) { update(now, make, nullptr); }

void ProfileServer::update(double now, const std::function<profiler::FrameReport()>& make, const scene::Scene* scene) {
    events_.clear();
    transport_->poll(now, events_);
    for (TransportEvent& e : events_) {
        if (e.type == TransportEvent::Type::Connected) {
            viewers_.push_back(e.peer);
            json::Value hello = json::Value::object();
            hello.set("type", "hello");
            hello.set("version", static_cast<double>(kProfileLinkVersion));
            hello.set("target", options_.target);
            transport_->send(e.peer, Channel::Reliable, bytes(json::stringify(hello, false)));
            last_sent_ = -1e9; // the first report goes out right away
            GAMUT_LOG_INFO("profile", "a profiler connected ({} watching)", viewers_.size());
        } else if (e.type == TransportEvent::Type::Disconnected) {
            std::erase(viewers_, e.peer);
            std::erase(scene_requests_, e.peer);
            std::erase_if(entity_requests_, [&](const auto& r) { return r.first == e.peer; });
        } else if (e.type == TransportEvent::Type::Received) {
            auto v = json::parse(std::string_view(reinterpret_cast<const char*>(e.data.data()), e.data.size()));
            const std::string type = v && v->find("type") ? v->find("type")->as_string_or("") : std::string();
            if (type == "reset") reset_requested_ = true;
            else if (type == "scene_request" && std::ranges::find(scene_requests_, e.peer) == scene_requests_.end())
                scene_requests_.push_back(e.peer);
            else if (type == "entity_request" && v->find("id")) {
                Uuid id;
                if (Uuid::parse(v->find("id")->as_string_or(""), id)) {
                    std::erase_if(entity_requests_, [&](const auto& r) { return r.first == e.peer; }); // latest wins
                    entity_requests_.emplace_back(e.peer, id);
                }
            }
        }
    }
    if (scene && (!scene_requests_.empty() || !entity_requests_.empty())) {
        if (!scene_requests_.empty()) {
            const std::string msg = scene_message(*scene, transport_->max_payload());
            for (const PeerId p : scene_requests_) transport_->send(p, Channel::Reliable, bytes(msg));
        }
        for (const auto& [p, id] : entity_requests_) transport_->send(p, Channel::Reliable, bytes(entity_message(*scene, id, transport_->max_payload())));
        scene_requests_.clear();
        entity_requests_.clear();
        transport_->poll(now, events_);
    }
    if (viewers_.empty() || !make || now - last_sent_ < options_.interval) return;
    last_sent_ = now;
    const std::string msg = report_message(make(), transport_->max_payload());
    for (const PeerId p : viewers_) transport_->send(p, Channel::Reliable, bytes(msg));
    transport_->poll(now, events_); // flush now rather than a frame later
    ++sent_;
}

Result<std::unique_ptr<ProfileClient>> ProfileClient::connect(std::string_view host, std::uint16_t port, std::unique_ptr<Transport> transport,
                                                              std::string password) {
    auto client = std::unique_ptr<ProfileClient>(new ProfileClient());
    if (!transport) {
        auto t = create_udp_transport(UdpOptions{});
        if (!t) return std::move(t).error();
        transport = std::move(t).value();
    }
    if (password.empty()) password = profile_password_from_env();
    if (!password.empty()) {
        SecureOptions secure;
        secure.password = std::move(password);
        transport = with_encryption(std::move(transport), std::move(secure));
        client->encrypted_ = true;
    }
    auto peer = transport->connect(host, port);
    if (!peer) return std::move(peer).error();
    client->server_ = *peer;
    client->transport_ = std::move(transport);
    client->address_ = std::format("{}:{}", host, port);
    return client;
}

void ProfileClient::update(double now) {
    if (closed_) return;
    events_.clear();
    transport_->poll(now, events_);
    for (TransportEvent& e : events_) {
        if (e.peer != server_) continue;
        if (e.type == TransportEvent::Type::Connected) {
            connected_ = true;
            status_.clear();
        } else if (e.type == TransportEvent::Type::Disconnected) {
            status_ = connected_ ? "the player closed the connection" : "could not reach a player at " + address_;
            if (!e.reason.empty()) status_ += " (" + e.reason + ")";
            // A plain viewer cannot tell an encrypted player from a missing one; say what to try.
            if (!hello_ && e.reason.empty())
                status_ += encrypted_ ? "; check that the player was started with the same profile password"
                                      : "; if the player was started with a profile password, set GAMUT_PROFILE_PASSWORD";
            connected_ = false;
            closed_ = true;
        } else if (e.type == TransportEvent::Type::Received) {
            auto v = json::parse(std::string_view(reinterpret_cast<const char*>(e.data.data()), e.data.size()));
            if (!v || !v->find("type")) continue;
            const std::string type = v->find("type")->as_string_or("");
            if (type == "hello") {
                hello_ = true;
                if (const json::Value* t = v->find("target")) target_ = t->as_string_or("");
                const json::Value* ver = v->find("version");
                if (ver && ver->as_int() != kProfileLinkVersion)
                    status_ = std::format("the player speaks profile link version {}, Studio {}", ver->as_int(),
                                          kProfileLinkVersion);
            } else if (type == "report") {
                if (const json::Value* r = v->find("report")) {
                    latest_ = profiler::report_from_value(*r);
                    history_.push_back(static_cast<float>(latest_->last_ms));
                    if (history_.size() > 600) history_.erase(history_.begin());
                    ++received_;
                }
            } else if (type == "scene") {
                if (const json::Value* sc = v->find("scene")) {
                    scene_ = *sc;
                    ++scenes_received_;
                }
            } else if (type == "entity") {
                if (const json::Value* en = v->find("entity")) entity_ = *en;
            }
        }
    }
}

bool ProfileClient::request_scene() {
    if (!connected_) return false;
    json::Value msg = json::Value::object();
    msg.set("type", "scene_request");
    transport_->send(server_, Channel::Reliable, bytes(json::stringify(msg, false)));
    return true;
}

bool ProfileClient::request_entity(const Uuid& id) {
    if (!connected_) return false;
    json::Value msg = json::Value::object();
    msg.set("type", "entity_request");
    msg.set("id", id.to_string());
    transport_->send(server_, Channel::Reliable, bytes(json::stringify(msg, false)));
    return true;
}

void ProfileClient::request_reset() {
    if (!connected_) return;
    json::Value msg = json::Value::object();
    msg.set("type", "reset");
    transport_->send(server_, Channel::Reliable, bytes(json::stringify(msg, false)));
    history_.clear();
}

} // namespace gamut::net
