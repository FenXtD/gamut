// SPDX-License-Identifier: Apache-2.0
// Studio collaboration (ADR-2607): several people edit one scene at the same time.
//
// One Studio (or the headless `gamut collab host`) hosts a session: its scene is the
// authoritative document. Others join with a Client, receive the whole scene, and from then on
// every edit anyone makes is sent as a Change (the per-entity before/after snapshots Studio's
// undo stack already records). The host merges each change field by field onto the current
// document in the order changes arrive, gives it a sequence number and broadcasts the resulting
// entity states as a Commit. Clients apply their own edits at once (optimistically) and rebase
// them onto commits from others until the host confirms them, so every participant converges on
// the host's document.
//
// Fields are an entity's name, parent, sibling order ("next") and each component, so two
// people editing different components of one entity both keep their edit; two edits of the
// same field resolve to the later one at the host, and the overwritten user is told (Conflict).
// Editing an entity someone deleted is dropped and reported; deleting an entity someone edited
// deletes it and reports the lost edit.
//
// Sessions also carry presence (name, colour, selection, camera, scene and activity), per-user
// permissions (Owner, Editor, Viewer; viewers receive edits but cannot make them), and recover
// from dropped connections: a client reconnects with its session token and the last sequence it
// applied, the host replays the missed commits (or the whole scene when they left its history)
// and the client resends its unconfirmed edits, which the host applies exactly once.
//
// The protocol runs over any net::Transport (reliable channel for edits, unreliable for
// presence). Passwords travel inside the transport, so use net::with_encryption over UDP; Studio
// and the CLI always do.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/math.hpp"
#include "gamut/core/result.hpp"
#include "gamut/net/net.hpp"
#include "gamut/scene/scene.hpp"

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::collab {

// 1: first version (ADR-2607)
inline constexpr std::uint32_t kProtocolVersion = 1;
inline constexpr std::uint16_t kDefaultPort = 27970;
inline constexpr std::size_t kMaxUsers = 64;
// Largest single message (a whole scene or one change) accepted from the network, after
// reassembly. Larger scenes need a newer protocol with streamed snapshots.
inline constexpr std::size_t kMaxMessageBytes = 256u * 1024u * 1024u;

using UserId = std::uint16_t;
inline constexpr UserId kHostUser = 1;
inline constexpr UserId kNoUser = 0;

enum class Permission : std::uint8_t { Viewer = 0, Editor = 1, Owner = 2 };
[[nodiscard]] const char* to_string(Permission p) noexcept;

// ---- document edits ---------------------------------------------------------------------------

// One entity's transition, as scene::Scene::save_entity snapshots (nullopt: absent). `before`
// is what the author saw when making the edit; the host merges only the fields that differ
// between `before` and `after`.
struct EntityEdit {
    Uuid uuid;
    std::optional<json::Value> before;
    std::optional<json::Value> after;
};

// One user action (an undo step). Edits are ordered parents before children, as Studio records
// them. `id` increases by one per change of a client, from 1.
struct Change {
    std::uint64_t id{0};
    std::string label;
    std::vector<EntityEdit> edits;
};

struct EntityState {
    Uuid uuid;
    std::optional<json::Value> snapshot; // nullopt: the entity does not exist
};

enum class ConflictKind : std::uint8_t {
    FieldOverwritten, // the same field had been changed by someone else since the author saw it
    EditedDeleted,    // the entity had been deleted; the edit was dropped
    DeletedEdited,    // the author deleted an entity someone else had changed since
    Invalid,          // the edit could not be applied (missing parent, cycle, bad snapshot)
};
[[nodiscard]] const char* to_string(ConflictKind k) noexcept;

struct Conflict {
    ConflictKind kind{ConflictKind::FieldOverwritten};
    Uuid entity;
    std::string field;      // "name", "parent", "next" or "components.<Name>"; empty for whole entities
    std::string message;    // a readable sentence for the notification
    UserId author{kNoUser}; // whose change caused it (set by the host)
    UserId other{kNoUser};  // whose earlier edit was overwritten or lost, when known
};

// The result of merging one change at the host, in sequence order.
struct Commit {
    std::uint64_t seq{0};
    UserId author{kNoUser};
    std::uint64_t change_id{0};
    std::string label;
    std::vector<EntityState> states; // the authoritative entity states after the change
    std::vector<Conflict> conflicts;
};

// Three-way merge of one edit onto the current state of its entity. Pure; used by the host and
// by clients rebasing their unconfirmed edits. `conflicts` receives what was overwritten or lost.
struct MergeOutcome {
    std::optional<json::Value> snapshot; // the merged state
    bool changed{false};                 // differs from `current`
};
[[nodiscard]] MergeOutcome merge_edit(const std::optional<json::Value>& current, const EntityEdit& edit,
                                      std::vector<Conflict>& conflicts);

// Applies states to a scene: removes entities that must be absent (children first), then
// restores present ones in order and fixes sibling order. Same contract as Studio's undo.
[[nodiscard]] Status apply_states(scene::Scene& scene, const std::vector<EntityState>& states);
// Current snapshots (with "next" sibling) of the given entities; absent ones have no snapshot.
[[nodiscard]] std::vector<EntityState> capture(const scene::Scene& scene, const std::vector<Uuid>& entities);

// ---- presence ---------------------------------------------------------------------------------

struct Presence {
    std::string scene;           // project-relative path of the scene being edited
    std::vector<Uuid> selection; // at most 256 entities are sent
    bool has_camera{false};
    math::Vec3 camera_position{};
    math::Quat camera_rotation{};
    std::string activity; // short status, e.g. "Moving Crate" or "Playing"
    friend bool operator==(const Presence&, const Presence&) = default;
};

struct User {
    UserId id{kNoUser};
    std::string name;
    std::uint32_t color{0}; // 0xRRGGBB
    Permission permission{Permission::Viewer};
    bool connected{false};
    Presence presence;
};

// Events for the UI (notifications, redraws, selection fixes). Drained with take_events().
struct Event {
    enum class Type : std::uint8_t {
        Synced,       // client: the whole scene was (re)loaded from the host
        RemoteCommit, // another user's change was applied to the local scene (`commit`)
        Confirmed,    // client: the host merged one of this client's own changes (`commit`)
        Conflict,     // `conflict` concerns this participant
        UserJoined,   // `user`
        UserLeft,     // `user`
        UserChanged,  // `user`'s permission changed
        Disconnected, // client: the connection dropped (`message`); reconnecting follows
        Reconnected,  // client: back in the session without reloading the scene
        Closed,       // client: the session ended or was refused (`message`); no more updates
        Refused,      // host: a change of `user` was refused (`message`, e.g. viewer)
    };
    Type type{Type::Synced};
    UserId user{kNoUser};
    std::optional<Commit> commit;
    std::optional<Conflict> conflict;
    std::string message;
};

// ---- host -------------------------------------------------------------------------------------

struct HostOptions {
    std::string session_name{"Gamut session"};
    std::string host_name{"Host"};
    std::uint32_t host_color{0};
    // Joining as an editor needs `editor_password` when it is not empty. Viewers join with
    // `viewer_password` (when not empty) or, with `open_viewing`, without any password.
    std::string editor_password;
    std::string viewer_password;
    bool open_viewing{false};
    std::size_t max_users{16};
    // Commits kept for reconnecting clients; older ones are dropped and a client that missed
    // them receives the whole scene again.
    std::size_t history{4096};
    // How long a disconnected user's token stays valid, in seconds of the caller's clock.
    double rejoin_window{600.0};
    double presence_interval{0.1};
};

class Host {
  public:
    // `document` is the authoritative scene; it must outlive the host. Remote changes are merged
    // into it during update().
    [[nodiscard]] static Result<std::unique_ptr<Host>> create(std::unique_ptr<net::Transport> transport,
                                                              scene::Scene& document, HostOptions options = {});
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // Polls the transport, merges incoming changes, sends commits and presence. `now` is in
    // seconds and must not decrease.
    void update(double now);

    // The host's own edit, already applied to the document (Studio pushed it on its undo
    // stack). Broadcast as a commit with the document's current states of the edited entities.
    Commit submit_local(const Change& change);
    // The whole document was replaced (reloaded, reverted): every client reloads it.
    void resync_all();

    void set_presence(const Presence& presence);
    // Owner only: changes a connected or rejoinable user's permission. False for unknown users
    // or the host itself.
    bool set_permission(UserId user, Permission permission);
    // Disconnects a user and forgets its token, so it cannot rejoin.
    bool kick(UserId user, std::string_view reason = "removed by the host");

    [[nodiscard]] const std::vector<User>& users() const noexcept; // the host first
    [[nodiscard]] std::uint64_t sequence() const noexcept;         // last commit
    [[nodiscard]] std::vector<Event> take_events();
    [[nodiscard]] const std::string& session_name() const noexcept;

    struct Impl;

  private:
    explicit Host(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// ---- client -----------------------------------------------------------------------------------

struct ClientOptions {
    std::string name{"Guest"};
    std::uint32_t color{0}; // 0: the host chooses one
    std::string password;
    // Reconnect attempts after the connection drops, `retry_interval` seconds apart. 0 = none.
    int max_reconnects{30};
    double retry_interval{1.0};
    // Giving up on a connection that never answers, in seconds.
    double connect_timeout{10.0};
};

class Client {
  public:
    enum class State : std::uint8_t { Connecting, Live, Reconnecting, Closed };

    // Connects to `host:port` through `transport` (for the in-memory network, host "memory").
    // `document` is replaced by the host's scene once joined and must outlive the client.
    [[nodiscard]] static Result<std::unique_ptr<Client>> create(std::unique_ptr<net::Transport> transport,
                                                                std::string host, std::uint16_t port,
                                                                scene::Scene& document, ClientOptions options = {});
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    void update(double now);

    // A local edit, already applied to the document. Returns false (and changes nothing in the
    // session) when this user may not edit or the session is closed; the caller should then undo
    // it locally. Edits made while reconnecting are queued and sent after rejoining.
    bool submit(Change change);
    // Builds the next change id for submit().
    [[nodiscard]] std::uint64_t next_change_id() const noexcept;

    void set_presence(const Presence& presence);
    // Owners may change other users' permissions through the host.
    bool request_permission(UserId user, Permission permission);
    void leave();

    [[nodiscard]] State state() const noexcept;
    [[nodiscard]] UserId id() const noexcept;
    [[nodiscard]] Permission permission() const noexcept;
    [[nodiscard]] bool can_edit() const noexcept { return permission() != Permission::Viewer; }
    [[nodiscard]] const std::vector<User>& users() const noexcept;
    [[nodiscard]] std::uint64_t sequence() const noexcept;      // last applied commit
    [[nodiscard]] std::size_t pending_changes() const noexcept; // sent but not confirmed
    [[nodiscard]] const std::string& session_name() const noexcept;
    [[nodiscard]] const std::string& last_error() const noexcept;
    [[nodiscard]] std::vector<Event> take_events();

    struct Impl;

  private:
    explicit Client(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Colour for a user id from a fixed palette of distinguishable hues (0xRRGGBB).
[[nodiscard]] std::uint32_t default_color(UserId user) noexcept;

} // namespace gamut::collab
