// SPDX-License-Identifier: Apache-2.0
// collab::Session: share with one call, join with an invite code (ADR-2607).
#include "gamut/collab/session.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <format>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace gamut::collab {

namespace {

constexpr std::string_view kScheme = "gamut://collab/";
constexpr int kPortAttempts = 16;
// A Studio frame can take seconds (loading a large scene, a shader compile, a slow laptop), and
// the secure handshake only advances once per frame on each side: 5 s (the game default) cut off
// joins on busy machines. Joining waits for the handshake and then the host's welcome.
constexpr double kHandshakeTimeout = 20.0;
constexpr double kJoinTimeout = 30.0;

// Letters and digits that cannot be mistaken for each other when read aloud or retyped.
constexpr std::string_view kPasswordAlphabet = "abcdefghjkmnpqrstuvwxyz23456789";

Result<std::string> random_password() {
    std::array<std::uint8_t, 16> bytes{};
    GAMUT_TRY_STATUS(net::random_bytes(bytes));
    std::string out;
    for (const std::uint8_t b : bytes)
        out.push_back(kPasswordAlphabet[b % kPasswordAlphabet.size()]);
    return out;
}

std::string_view trim(std::string_view s) {
    const auto junk = [](char c) {
        return std::isspace(static_cast<unsigned char>(c)) || c == '"' || c == '\'' || c == '<' || c == '>' || c == '`';
    };
    while (!s.empty() && junk(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && (junk(s.back()) || s.back() == '/' || s.back() == '.'))
        s.remove_suffix(1);
    return s;
}

bool usable_ipv4(std::uint32_t host_order) {
    const std::uint32_t a = host_order >> 24;
    if (a == 0 || a == 127) return false;                        // unspecified, loopback
    if ((host_order & 0xFFFF0000u) == 0xA9FE0000u) return false; // 169.254/16 link-local (no DHCP)
    return a < 224;                                              // not multicast / reserved
}

std::string ipv4_string(std::uint32_t host_order) {
    return std::format("{}.{}.{}.{}", host_order >> 24, (host_order >> 16) & 255u, (host_order >> 8) & 255u,
                       host_order & 255u);
}

#ifdef _WIN32
struct WinsockScope {
    bool ok{false};
    WinsockScope() {
        WSADATA data{};
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockScope() {
        if (ok) WSACleanup();
    }
};
using socket_t = SOCKET;
constexpr socket_t kBadSocket = INVALID_SOCKET;
void close_socket(socket_t s) { closesocket(s); }
#else
using socket_t = int;
constexpr socket_t kBadSocket = -1;
void close_socket(socket_t s) { ::close(s); }
#endif

// The source address the OS would use for the default route. A UDP "connect" sends nothing.
std::optional<std::uint32_t> default_route_address() {
    const socket_t s = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (s == kBadSocket) return std::nullopt;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    to.sin_addr.s_addr = htonl(0x08080808u); // any routable address works; nothing is sent
    std::optional<std::uint32_t> out;
    if (::connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof to) == 0) {
        sockaddr_in me{};
#ifdef _WIN32
        int len = sizeof me;
#else
        socklen_t len = sizeof me;
#endif
        if (::getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0) out = ntohl(me.sin_addr.s_addr);
    }
    close_socket(s);
    return out;
}

} // namespace

std::string format_invite(const Invite& invite) {
    const bool v6 = invite.host.find(':') != std::string::npos;
    return std::format("{}{}{}{}:{}/{}/{}", kScheme, v6 ? "[" : "", invite.host, v6 ? "]" : "", invite.port,
                       net::key_to_hex(invite.server_key), invite.password);
}

Result<Invite> parse_invite(std::string_view text) {
    const auto bad = [](std::string_view why) {
        return make_error(ErrorCode::InvalidArgument, std::format("that is not a Gamut invite ({})", why));
    };
    std::string_view s = trim(text);
    if (s.size() < kScheme.size() || !std::equal(kScheme.begin(), kScheme.end(), s.begin(), [](char a, char b) {
            return a == std::tolower(static_cast<unsigned char>(b));
        }))
        return bad("it should start with gamut://collab/");
    s.remove_prefix(kScheme.size());
    Invite out;
    // host
    if (!s.empty() && s.front() == '[') {
        const auto close = s.find(']');
        if (close == std::string_view::npos) return bad("unclosed [ in the address");
        out.host = std::string(s.substr(1, close - 1));
        s.remove_prefix(close + 1);
    } else {
        const auto colon = s.find_first_of(":/");
        out.host = std::string(s.substr(0, colon));
        s.remove_prefix(colon == std::string_view::npos ? s.size() : colon);
    }
    if (out.host.empty()) return bad("no address");
    if (!s.empty() && s.front() == ':') {
        s.remove_prefix(1);
        const auto slash = s.find('/');
        const std::string_view p = s.substr(0, slash);
        unsigned port = 0;
        const auto [end, ec] = std::from_chars(p.data(), p.data() + p.size(), port);
        if (ec != std::errc{} || end != p.data() + p.size() || port == 0 || port > 65535) return bad("bad port");
        out.port = static_cast<std::uint16_t>(port);
        s.remove_prefix(slash == std::string_view::npos ? s.size() : slash);
    }
    if (s.empty() || s.front() != '/') return bad("the key is missing");
    s.remove_prefix(1);
    const auto slash = s.find('/');
    auto key = net::key_from_hex(s.substr(0, slash));
    if (!key) return bad("the key is damaged; copy the whole invite");
    out.server_key = *key;
    if (slash == std::string_view::npos) return bad("the password is missing");
    out.password = std::string(s.substr(slash + 1));
    if (out.password.empty() || out.password.size() > 128 || out.password.find('/') != std::string::npos)
        return bad("the password is damaged; copy the whole invite");
    return out;
}

std::vector<std::string> local_addresses() {
#ifdef _WIN32
    WinsockScope ws;
#endif
    std::vector<std::uint32_t> found;
    if (const auto primary = default_route_address(); primary && usable_ipv4(*primary)) found.push_back(*primary);
#ifndef _WIN32
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) == 0) {
        for (const ifaddrs* i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP)) continue;
            sockaddr_in a{};
            std::memcpy(&a, i->ifa_addr, sizeof a);
            const std::uint32_t h = ntohl(a.sin_addr.s_addr);
            if (usable_ipv4(h) && std::find(found.begin(), found.end(), h) == found.end()) found.push_back(h);
        }
        ::freeifaddrs(list);
    }
#else
    char name[256] = {};
    if (ws.ok && ::gethostname(name, sizeof name) == 0) {
        addrinfo hints{};
        hints.ai_family = AF_INET;
        addrinfo* res = nullptr;
        if (::getaddrinfo(name, nullptr, &hints, &res) == 0) {
            for (const addrinfo* r = res; r; r = r->ai_next) {
                sockaddr_in a{};
                std::memcpy(&a, r->ai_addr, sizeof a);
                const std::uint32_t h = ntohl(a.sin_addr.s_addr);
                if (usable_ipv4(h) && std::find(found.begin(), found.end(), h) == found.end()) found.push_back(h);
            }
            ::freeaddrinfo(res);
        }
    }
#endif
    std::vector<std::string> out;
    for (const std::uint32_t h : found)
        out.push_back(ipv4_string(h));
    if (out.empty()) out.emplace_back("127.0.0.1");
    return out;
}

// ---- Session ----------------------------------------------------------------------------------

Session::~Session() = default;

Result<std::unique_ptr<Session>> Session::share(scene::Scene& scene, ShareOptions options) {
    auto keys = net::generate_key_pair();
    if (!keys) return std::move(keys).error();
    if (options.password.empty()) {
        auto p = random_password();
        if (!p) return std::move(p).error();
        options.password = std::move(p).value();
    }
    if (options.name.empty()) options.name = "Host";
    // Find a free port: a second Studio on the same machine (or a game server) may hold the default.
    std::unique_ptr<net::Transport> transport;
    std::uint16_t port = options.port ? options.port : kDefaultPort;
    std::string last_error;
    for (int attempt = 0; attempt < kPortAttempts && !transport; ++attempt) {
        net::UdpOptions udp;
        udp.port = static_cast<std::uint16_t>(port + attempt);
        udp.bind_address = options.bind_address;
        udp.max_peers = static_cast<std::uint32_t>(std::clamp<std::size_t>(options.max_users, 1, kMaxUsers));
        udp.max_peers_per_address = 0; // a team behind one router shares one address
        auto t = net::create_udp_transport(udp);
        if (t) {
            transport = std::move(t).value();
            port = udp.port;
        } else {
            last_error = t.error().message;
        }
    }
    if (!transport)
        return make_error(ErrorCode::IoError, std::format("could not open a UDP port {}-{} for sharing: {}",
                                                          options.port, options.port + kPortAttempts - 1, last_error));
    net::SecureOptions secure;
    secure.server_secret = keys->secret;
    secure.password = options.password;
    secure.handshake_timeout = kHandshakeTimeout;
    transport = net::with_encryption(std::move(transport), std::move(secure));

    HostOptions host;
    host.host_name = options.name;
    host.host_color = options.color;
    host.session_name = options.session_name.empty() ? options.name + "'s session" : options.session_name;
    host.editor_password = options.password;
    host.max_users = options.max_users;
    auto h = Host::create(std::move(transport), scene, std::move(host));
    if (!h) return std::move(h).error();

    std::unique_ptr<Session> s(new Session());
    s->host_ = std::move(h).value();
    s->addresses_ =
        options.advertised_host.empty() ? local_addresses() : std::vector<std::string>{options.advertised_host};
    s->invite_ = Invite{s->addresses_.front(), port, keys->public_key, options.password};
    s->invite_text_ = format_invite(s->invite_);
    return s;
}

Result<std::unique_ptr<Session>> Session::join(scene::Scene& scene, std::string_view invite, JoinOptions options) {
    auto parsed = parse_invite(invite);
    if (!parsed) return std::move(parsed).error();
    auto t = net::create_udp_transport(net::UdpOptions{});
    if (!t) return std::move(t).error();
    net::SecureOptions secure;
    secure.expected_server_key = parsed->server_key;
    secure.password = parsed->password;
    secure.handshake_timeout = kHandshakeTimeout;
    auto transport = net::with_encryption(std::move(t).value(), std::move(secure));
    ClientOptions client;
    client.connect_timeout = kJoinTimeout;
    client.name = options.name.empty() ? "Guest" : options.name;
    client.color = options.color;
    client.password = parsed->password;
    auto c = Client::create(std::move(transport), parsed->host, parsed->port, scene, std::move(client));
    if (!c) return std::move(c).error();
    std::unique_ptr<Session> s(new Session());
    s->client_ = std::move(c).value();
    s->invite_ = std::move(parsed).value();
    s->invite_text_ = format_invite(s->invite_);
    return s;
}

void Session::update(double now) {
    if (host_)
        host_->update(now);
    else if (client_)
        client_->update(now);
}

bool Session::submit(Change change) {
    if (left_) return false;
    if (host_) {
        if (change.id == 0) change.id = 1; // ids only matter to clients; the host's are never replayed
        (void)host_->submit_local(change);
        return true;
    }
    if (!client_ || !client_->can_edit() || client_->state() == Client::State::Closed) return false;
    if (change.id == 0) change.id = client_->next_change_id();
    return client_->submit(std::move(change));
}

void Session::set_presence(const Presence& presence) {
    if (host_)
        host_->set_presence(presence);
    else if (client_)
        client_->set_presence(presence);
}

std::vector<Event> Session::take_events() {
    if (host_) return host_->take_events();
    if (client_) return client_->take_events();
    return {};
}

void Session::leave() {
    if (left_) return;
    left_ = true;
    if (client_) client_->leave();
    host_.reset(); // the destructor tells every client the session ended
}

bool Session::is_host() const noexcept { return host_ != nullptr || (left_ && !client_); }
bool Session::live() const noexcept {
    if (left_) return false;
    if (host_) return true;
    return client_ && client_->state() == Client::State::Live;
}
bool Session::closed() const noexcept { return left_ || (client_ && client_->state() == Client::State::Closed); }
bool Session::can_edit() const noexcept {
    if (left_) return false;
    if (host_) return true;
    return client_ && client_->can_edit() && client_->state() != Client::State::Closed;
}
UserId Session::me() const noexcept {
    if (host_) return kHostUser;
    return client_ ? client_->id() : kNoUser;
}
const std::vector<User>& Session::users() const noexcept {
    static const std::vector<User> none;
    if (host_) return host_->users();
    return client_ ? client_->users() : none;
}
const std::string& Session::session_name() const noexcept {
    static const std::string none;
    if (host_) return host_->session_name();
    return client_ ? client_->session_name() : none;
}

std::string Session::status() const {
    const auto people = [&] {
        const std::size_t n = static_cast<std::size_t>(
            std::count_if(users().begin(), users().end(), [](const User& u) { return u.connected; }));
        return n == 1 ? std::string("only you") : std::format("{} people", n);
    };
    if (left_) return "Session ended";
    if (host_) return "Sharing: " + people();
    if (!client_) return "Not in a session";
    switch (client_->state()) {
    case Client::State::Connecting:
        return "Joining...";
    case Client::State::Live:
        return std::format("In {}: {}{}", client_->session_name(), people(), client_->can_edit() ? "" : " (view only)");
    case Client::State::Reconnecting:
        return "Connection lost, reconnecting...";
    case Client::State::Closed:
        return client_->last_error().empty() ? std::string("Session ended") : "Session ended: " + client_->last_error();
    }
    return {};
}

const std::string& Session::invite() const noexcept { return invite_text_; }
std::vector<std::string> Session::invites() const {
    if (!host_) return {invite_text_};
    std::vector<std::string> out;
    for (const auto& a : addresses_) {
        Invite i = invite_;
        i.host = a;
        out.push_back(format_invite(i));
    }
    return out;
}
std::uint16_t Session::port() const noexcept { return invite_.port; }
Host* Session::host() noexcept { return host_.get(); }
Client* Session::client() noexcept { return client_.get(); }

} // namespace gamut::collab
