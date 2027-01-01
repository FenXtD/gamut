// SPDX-License-Identifier: Apache-2.0
// The one-step way to collaborate (ADR-2607): share a scene and get an invite code, or paste an
// invite code and join. Everything else (the UDP socket, encryption, the server key, the
// password, picking a free port, reconnecting) is handled here.
//
//     auto s = collab::Session::share(scene, {.name = "Ana"});   // s->invite() -> send it to people
//     auto s = collab::Session::join(scene, invite, {.name = "Ben"});
//     every frame: s->update(seconds); for (auto& e : s->take_events()) ...
//     after every edit: s->submit(change);
//
// An invite looks like `gamut://collab/192.168.1.20:27970/<server key>/<password>`. The server
// key (a fresh one per share) makes the joiner refuse anyone impersonating the host, and the
// password keeps strangers on the same network out; both travel only inside the invite.
#pragma once
#include "gamut/collab/collab.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::collab {

struct Invite {
    std::string host; // address or name the joiner connects to
    std::uint16_t port{kDefaultPort};
    net::Key server_key{}; // the host's public key
    std::string password;  // gives Editor permission
    friend bool operator==(const Invite&, const Invite&) = default;
};
[[nodiscard]] std::string format_invite(const Invite& invite);
// Accepts the format above with surrounding whitespace, quotes or a trailing slash (what chat
// apps add when the code is pasted).
[[nodiscard]] Result<Invite> parse_invite(std::string_view text);

// This machine's IPv4 addresses that others on the network can reach, the most likely first
// (the address of the default route). Never empty: "127.0.0.1" when nothing else is found.
[[nodiscard]] std::vector<std::string> local_addresses();

struct ShareOptions {
    std::string name{"Host"};         // shown to everyone
    std::uint32_t color{0};           // 0: the first colour of the palette
    std::string session_name;         // e.g. the scene path; empty: "<name>'s session"
    std::uint16_t port{kDefaultPort}; // tries the next 15 ports when this one is busy
    std::string bind_address;         // empty: every interface
    std::string advertised_host;      // the address put in the invite; empty: local_addresses()[0]
    std::size_t max_users{16};
    std::string password; // empty: a random one
};

struct JoinOptions {
    std::string name{"Guest"};
    std::uint32_t color{0}; // 0: the host chooses
};

class Session {
  public:
    [[nodiscard]] static Result<std::unique_ptr<Session>> share(scene::Scene& scene, ShareOptions options = {});
    [[nodiscard]] static Result<std::unique_ptr<Session>> join(scene::Scene& scene, std::string_view invite,
                                                               JoinOptions options = {});
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Call once per frame with a monotonic time in seconds.
    void update(double now);
    // Sends one edit (an undo step). False when this participant may not edit or the session
    // has closed; the edit then stays local and the next sync replaces it.
    bool submit(Change change);
    void set_presence(const Presence& presence);
    [[nodiscard]] std::vector<Event> take_events();
    // Ends the session (a host tells everyone; a client says goodbye).
    void leave();

    [[nodiscard]] bool is_host() const noexcept;
    [[nodiscard]] bool live() const noexcept; // connected and in sync (always true for a host)
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] bool can_edit() const noexcept;
    [[nodiscard]] UserId me() const noexcept;
    [[nodiscard]] const std::vector<User>& users() const noexcept;
    [[nodiscard]] const std::string& session_name() const noexcept;
    // One line for a status bar: "Sharing: 3 people", "Connecting...", "Reconnecting (2)..."
    [[nodiscard]] std::string status() const;
    // Host: the invite to hand out (and one per local address); clients: the invite they used.
    [[nodiscard]] const std::string& invite() const noexcept;
    [[nodiscard]] std::vector<std::string> invites() const;
    [[nodiscard]] std::uint16_t port() const noexcept;

    Host* host() noexcept;     // null for clients
    Client* client() noexcept; // null for hosts

  private:
    Session() = default;
    std::unique_ptr<Host> host_;
    std::unique_ptr<Client> client_;
    Invite invite_;
    std::string invite_text_;
    std::vector<std::string> addresses_;
    bool left_{false};
};

} // namespace gamut::collab
