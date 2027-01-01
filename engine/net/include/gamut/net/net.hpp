// SPDX-License-Identifier: Apache-2.0
// Networking: transports, a server-authoritative client/server session and entity replication.
//
// Layers:
//   Transport        - connection-oriented datagrams with a reliable-ordered and an unreliable
//                      channel. Implementations: UDP (ENet), an in-memory network for tests and
//                      tools, and a decorator that emulates latency/jitter/loss/bandwidth.
//   wire.hpp         - bounds-checked binary serialization of untrusted payloads.
//   NetServer        - authoritative simulation: accepts clients, spawns a player per client from
//                      the scene's player template, applies each client's input to the entities
//                      it owns, replicates spawns/despawns, transforms (snapshots within a
//                      bandwidth budget with relevancy and priority) and script variables.
//   NetClient        - connects, mirrors the server's entities, predicts its own player with local
//                      input, reconciles against server snapshots and interpolates the others.
// Both install systems into a gameplay::Simulation and publish a NetContext on the scene that
// scripts use (`net.*` in Luau). Without a session a scene runs offline: player templates are
// ordinary entities and every script has authority.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::physics {
class PhysicsWorld;
}

namespace gamut::net {

using scene::Entity;

// 2: gamepad state in input frames; 3: delta snapshots against acknowledged baselines
inline constexpr std::uint32_t kProtocolVersion = 13; // 4: reconnect tokens; 5: view time in input (ADR-0271); 6: kCull (ADR-0703); 7: spawned entities (ADR-0709); 8: mouse delta in input (ADR-1272); 9: wheel and pointer position in input (ADR-1459); 10: touch and text in input (ADR-1465); 11: IME composition in input (ADR-1470); 12: view after each input frame (ADR-2614); 13: own movement velocity in snapshots (ADR-2615)
inline constexpr std::uint16_t kDefaultPort = 27960;
inline constexpr std::uint16_t kServerId = 0;      // sender id of messages from the server
inline constexpr std::uint16_t kAllClients = 0xFFFF;

// ---- components -------------------------------------------------------------------------------

// Marks an entity as networked. Scene entities with this component are mirrored on clients and
// driven by the server; a `player_template` entity is instead instantiated once per connected
// client (that client owns the copy: its input drives the copy's scripts on the server and it
// predicts the copy locally). Offline, a template is just a normal entity (single-player).
struct NetworkIdentityComponent {
    bool player_template{false};
    bool replicate_transform{true};
    float relevancy_radius{0.0f}; // transforms, network variables and replicated components are
                                  // sent to clients whose player is within this distance (the
                                  // owner always; state catches up on re-entry, ADR-0506);
                                  // 0 = always relevant
    float priority{1.0f};         // relative share of the snapshot budget
    friend bool operator==(const NetworkIdentityComponent&, const NetworkIdentityComponent&) = default;
};

// Runtime state of a networked entity (not serialized). Present on entities a session tracks
// and on any entity a script stored a network variable on.
struct NetState {
    std::uint32_t net_id{0};      // 0 = not (yet) replicated
    std::uint16_t owner{kServerId};
    bool local{false};            // client: this machine owns and predicts it
    bool proxy{false};            // client: driven by snapshots, simulation disabled
    json::Value vars = json::Value::object(); // replicated script variables (server -> clients)
};

void register_components(); // "NetworkIdentity"

// ---- transport --------------------------------------------------------------------------------

enum class Channel : std::uint8_t { Reliable = 0, Unreliable = 1 };
using PeerId = std::uint32_t; // 0 = invalid

struct TransportEvent {
    enum class Type : std::uint8_t { Connected, Disconnected, Received };
    Type type{Type::Received};
    PeerId peer{0};
    Channel channel{Channel::Reliable};
    std::vector<std::uint8_t> data;
    std::string reason; // Disconnected: why, when the transport knows (e.g. "wrong password")
};

struct PeerStats {
    float rtt_ms{0};               // transport round-trip estimate (0 when unknown)
    std::uint64_t bytes_sent{0}, bytes_received{0};
    std::uint64_t packets_sent{0}, packets_received{0};
    std::uint64_t packets_dropped{0}; // emulated drops (LinkConditions)
    std::uint64_t packets_duplicated{0}, packets_reordered{0}; // emulated (LinkConditions)
    bool encrypted{false};            // an encrypted, authenticated session is open with the peer
    std::string remote_key;           // client: the server's public key (hex) once verified
    std::uint64_t packets_rejected{0}; // forged, corrupted or replayed packets discarded
};

class Transport {
public:
    virtual ~Transport() = default;
    // Starts connecting to a server; a Connected (or Disconnected on failure) event follows.
    [[nodiscard]] virtual Result<PeerId> connect(std::string_view host, std::uint16_t port) = 0;
    virtual void send(PeerId peer, Channel channel, std::span<const std::uint8_t> data) = 0;
    virtual void disconnect(PeerId peer) = 0;
    // Sends queued data and appends received events. `now` is the caller's clock in seconds
    // (used by emulation; real transports keep their own timers).
    virtual void poll(double now, std::vector<TransportEvent>& out) = 0;
    [[nodiscard]] virtual PeerStats stats(PeerId peer) const = 0;
    [[nodiscard]] virtual std::string_view name() const = 0;
    // Largest payload accepted per send (larger sends are dropped and logged).
    [[nodiscard]] virtual std::size_t max_payload() const { return 64 * 1024; }
    // True when every session on this transport is encrypted and authenticated.
    [[nodiscard]] virtual bool encrypted() const { return false; }
};

struct UdpOptions {
    std::uint16_t port{0};          // listen port (server); 0 = client (ephemeral port)
    std::string bind_address;       // empty = any
    std::uint32_t max_peers{32};
    // ENet drops a peer whose reliable packets stay unacknowledged after its retransmit limit,
    // but never sooner than `connect_timeout`, and always after `peer_timeout`. Both are wall-clock
    // seconds measured between poll() calls, and ENet checks them before it reads waiting
    // acknowledgements, so a single frame longer than `peer_timeout` (a level load, a debugger
    // pause, a slow software GPU) drops every peer. Keep `peer_timeout` above the longest expected
    // hitch; session-level liveness is ClientOptions::timeout / ServerOptions on simulation time.
    double connect_timeout{5.0};    // seconds (ENet timeoutMinimum)
    double peer_timeout{30.0};      // seconds (ENet timeoutMaximum; ENet's own default)
    // Abuse limits (ADR-1270). Connections the server accepts from one IP address (players
    // behind one NAT share an address, so keep this above the expected household; 0 = no
    // limit), and the buffer space one peer may hold in packets waiting to be delivered or
    // reassembled (ENet's own default is 32 MiB per peer).
    std::uint32_t max_peers_per_address{8};
    std::size_t max_waiting_bytes{8u << 20};
};
// UDP transport over ENet 1.3 (reliable/unreliable channels, fragmentation, RTT, timeouts).
[[nodiscard]] Result<std::unique_ptr<Transport>> create_udp_transport(const UdpOptions& options);

// Deterministic in-memory network: endpoints connect by port number and exchange packets on
// poll(). Reliable data is delivered in order; nothing is lost unless wrapped with conditions.
class MemoryNetwork {
public:
    MemoryNetwork();
    ~MemoryNetwork();
    // A server endpoint listening on `port` (fails if taken).
    [[nodiscard]] Result<std::unique_ptr<Transport>> listen(std::uint16_t port);
    // A client endpoint; call connect("memory", port).
    [[nodiscard]] std::unique_ptr<Transport> endpoint();
    struct State;

private:
    std::shared_ptr<State> state_;
};

// Network emulation applied to everything a transport sends (a link conditioner, like Unreal's
// PktLag/PktLoss or Unity Transport's simulator). Unreliable packets can be lost, duplicated and
// reordered (by jitter or `reorder`); reliable packets are never lost or duplicated (a "lost" one
// is delayed by a retransmit round trip, as a reliable protocol would) and stay in order. All
// random choices come from `seed`, so a run repeats exactly. Wrap both ends for symmetric links:
// the round trip is then twice `latency_ms`.
struct LinkConditions {
    float latency_ms{0};      // one-way base delay
    float jitter_ms{0};       // uniform extra delay 0..jitter
    float loss{0};            // 0..1 probability per packet
    float bandwidth_kbps{0};  // outgoing cap in kilobits per second; 0 = unlimited
    float duplicate{0};       // 0..1 probability that an unreliable packet arrives twice
    float reorder{0};         // 0..1 probability that an unreliable packet is held back by reorder_ms
    float reorder_ms{20};     // extra delay of a reordered packet (later packets overtake it)
    std::uint64_t seed{1};
    [[nodiscard]] bool active() const noexcept {
        return latency_ms > 0 || jitter_ms > 0 || loss > 0 || bandwidth_kbps > 0 || duplicate > 0 || reorder > 0;
    }
};
[[nodiscard]] std::unique_ptr<Transport> with_conditions(std::unique_ptr<Transport> inner, const LinkConditions& conditions);
// Live conditions (ADR-1560): always wraps, and every send and poll reads `*live`, so changing it
// (the player's `net.conditions` console variable) takes effect at once; `seed` is read once.
// While the conditions are inactive and nothing is queued, sends go straight to `inner`.
[[nodiscard]] std::unique_ptr<Transport> with_conditions(std::unique_ptr<Transport> inner,
                                                         std::shared_ptr<const LinkConditions> live);
// Parses "latency=80,jitter=10,loss=0.05,bandwidth=256,duplicate=0.01,reorder=0.02,reorder_ms=30,seed=7"
// (any subset). `profile=NAME` starts from a named preset that later keys override:
//   lan       latency 1,  jitter 0                                        (~2 ms RTT)
//   good      latency 25, jitter 5,  loss 0.01                            (~50 ms RTT)
//   average   latency 50, jitter 10, loss 0.02                            (~100 ms RTT)
//   poor      latency 100, jitter 20, loss 0.05, duplicate 0.01, reorder 0.02 (~200 ms RTT)
//   terrible  latency 150, jitter 50, loss 0.10, duplicate 0.02, reorder 0.05, bandwidth 256
// Latencies are one way: each end conditions what it sends, so the RTT shown needs both ends conditioned.
[[nodiscard]] Result<LinkConditions> parse_conditions(std::string_view text);
// Names accepted by `profile=` in order ("lan", "good", ...).
[[nodiscard]] std::span<const std::string_view> condition_profiles() noexcept;

// ---- session context (scripts, gameplay) ------------------------------------------------------

enum class Role : std::uint8_t { Offline, Server, Client };
[[nodiscard]] const char* to_string(Role role) noexcept;

struct NetMessage {
    std::uint16_t sender{kServerId};
    std::string name;
    json::Value value;
};

struct ClientInfo {
    std::uint16_t id{0};
    std::string name;
    Entity player;
    float rtt_ms{0};
};

struct NetDiagnostics {
    Role role{Role::Offline};
    bool connected{false};
    std::uint32_t tick{0};             // server tick (client: latest received)
    std::uint32_t clients{0};
    std::uint32_t entities{0};         // replicated entities
    float rtt_ms{0};                   // client: measured round trip to the server
    float send_kbps{0}, receive_kbps{0}; // rolling one-second averages
    std::uint64_t bytes_sent{0}, bytes_received{0};
    std::uint64_t snapshots_sent{0}, snapshots_received{0};
    std::uint64_t delta_snapshots{0};  // snapshots encoded against an acknowledged baseline
    std::uint32_t snapshot_bytes{0};   // size of the last snapshot sent/received
    std::uint32_t entities_deferred{0}; // server: entities left out of the last snapshot by the budget
    float prediction_error{0};         // client: last reconciliation error of the local player (m)
    std::uint64_t corrections{0};      // client: reconciliations that moved the local player
    std::uint64_t velocity_corrections{0}; // client: reconciliations that changed its velocity (ADR-2615)
    float velocity_error{0};               // client: m/s, last acknowledged input
    double view_time{0};               // client: server time (s, tick / 60) remote entities are shown at; 0 = none yet
    std::uint64_t rewinds{0};          // server: lag-compensated hit queries (ADR-0271)
    std::uint64_t rewinds_clamped{0};  // server: of those, claimed view times clamped to the window
    std::uint64_t rejected_messages{0}; // server: invalid/over-limit client payloads dropped
    std::uint32_t reconnects{0};       // client: times it rejoined after losing the connection
    std::uint32_t held_players{0};     // server: dropped clients whose characters await a reconnect
    std::uint32_t pending_peers{0};    // server: connected peers that have not been welcomed yet
    std::uint64_t hello_timeouts{0};   // server: peers disconnected for not sending hello in time (ADR-1269)
    float interest_cell{0};            // server: interest grid cell size in use (m, ADR-0594)
    std::uint64_t interest_tests{0};   // server: distance tests made by interest queries so far
    bool encrypted{false};             // traffic is encrypted and authenticated (with_encryption)
    std::string server_key;            // client: the server's verified public key (hex)
    std::string status;                // human-readable state ("connected", "rejected: ...")
};

// Per-entity replication counters for debugging tools (editor Network panel, `gamut` CLI).
// Server: what it sent to every client; client: what it received from the server.
struct ReplicationInfo {
    std::uint32_t net_id{0};
    Entity entity;
    std::string name;
    std::uint16_t owner{kServerId};
    bool player{false};            // spawned from a player template (one per client / the host)
    bool local{false};             // client: predicted by this machine (its own player)
    std::uint64_t updates{0};      // snapshot entries sent (all clients) / received
    std::uint64_t bytes{0};        // snapshot bytes of those entries
    std::uint64_t var_updates{0};  // reliable network-variable updates sent (all clients) / received
    std::uint64_t var_bytes{0};    // bytes of those updates
    std::uint64_t component_updates{0}; // replicated component states sent / received (ADR-0258)
    std::uint64_t component_bytes{0};   // bytes of those messages
    double last_update{-1};        // session time of the newest snapshot entry (-1 = never)
    std::uint32_t relevant_clients{0}; // server: clients whose latest snapshot considered it relevant
    std::uint64_t deferred{0};     // server: times the snapshot budget left it out
    std::uint32_t vars{0};         // replicated variables currently set
};

// Server-side view of one connected (or held) client for debugging tools.
struct ClientDiagnostics {
    std::uint16_t id{0};
    std::string name;
    Entity player;
    bool held{false};               // connection dropped; character waits for a reconnect
    float rtt_ms{0};
    std::uint64_t bytes_sent{0}, bytes_received{0}; // transport totals for this peer
    std::uint64_t packets_dropped{0}, packets_rejected{0};
    std::uint32_t snapshot_seq{0};  // newest snapshot sent to this client
    std::uint32_t snapshot_ack{0};  // newest snapshot it acknowledged
    std::uint32_t input_queue{0};   // input frames waiting to be applied
    std::uint64_t input_holds{0};   // ticks without a fresh input frame (last one held)
    std::uint64_t input_merges{0};  // input frames merged into another to catch up
    float view_lag_ms{0};           // how far behind the newest tick this client's view was (last input)
    std::uint64_t rewinds{0};       // lag-compensated queries for this client's shots
    std::uint64_t rewinds_clamped{0}; // of those, view times outside [now - max_rewind, now]
    std::uint32_t violations{0};    // malformed or over-limit payloads so far
    bool encrypted{false};
    // Interest management and bandwidth (ADR-0506).
    float send_kbps{0};              // rolling one-second average of what the server sent it
    std::uint32_t relevant_entities{0}; // networked entities relevant to it in the last snapshot
    std::uint32_t entities_deferred{0}; // of those, left out of the last snapshot by the budget
    std::uint64_t snapshots_throttled{0}; // snapshots skipped because its bandwidth was used up
    std::uint64_t state_catchups{0};  // variable/component states sent when an entity became relevant
    // Relevancy-scoped existence (ServerOptions::scoped_existence, ADR-0703).
    std::uint32_t hidden_players{0};  // other players' characters it does not know exist right now
    std::uint64_t scoped_spawns{0};   // characters spawned on it on entering relevancy
    std::uint64_t scoped_despawns{0}; // and despawned on leaving it
};

// Lag compensation (ADR-0271): which past moment a shot is tested against.
struct LagView {
    double time{-1};     // session time (tick / 60) to rewind to; < 0 = present (no rewind)
    float rewind_ms{0};  // how far behind the newest recorded tick that is
    bool clamped{false}; // the client's claimed view time was outside the allowed window
};

// What scripts and gameplay code see of the session (published on the scene by both sessions).
class NetContext {
public:
    virtual ~NetContext() = default;
    [[nodiscard]] virtual Role role() const noexcept = 0;
    [[nodiscard]] virtual std::uint16_t local_id() const noexcept = 0; // server: 0
    [[nodiscard]] virtual bool connected() const noexcept = 0;
    // Client: to the server (`to` ignored). Server: to one client or kAllClients. Reliable,
    // ordered. Value size is limited to kMaxMessageBytes once encoded.
    virtual Status send(std::string_view name, const json::Value& value, std::uint16_t to = kAllClients) = 0;
    // Messages received since the last call (script host dispatches them to on_net_message).
    [[nodiscard]] virtual std::vector<NetMessage> take_messages() = 0;
    [[nodiscard]] virtual std::vector<ClientInfo> clients() const = 0;
    [[nodiscard]] virtual Entity local_player() const noexcept = 0; // client: the predicted player
    [[nodiscard]] virtual NetDiagnostics diagnostics() const = 0;
    // Replicated entities with their traffic counters, ordered by net id.
    [[nodiscard]] virtual std::vector<ReplicationInfo> replication() const = 0;
    // Lag compensation (ADR-0271). Server: the time `shooter`'s owner was looking at when it
    // sent its newest input, clamped to ServerOptions::max_rewind; counted in the diagnostics.
    // Other roles and server-owned shooters: no rewind (time < 0).
    [[nodiscard]] virtual LagView lag_view(Entity shooter) {
        (void)shooter;
        return {};
    }
    // Server: transform from networked root `root`'s current world pose to its recorded pose at
    // session time `time` (interpolated between ticks). nullopt when not recorded, time < 0 or
    // not in the past.
    [[nodiscard]] virtual std::optional<math::Mat4> rewind_delta(Entity root, double time) const {
        (void)root;
        (void)time;
        return std::nullopt;
    }
};

inline constexpr std::size_t kMaxMessageBytes = 1024;
inline constexpr std::size_t kMaxVarBytes = 512;
inline constexpr std::size_t kMaxNameBytes = 64;

[[nodiscard]] NetContext* context_of(scene::Scene& scene);
void bind(scene::Scene& scene, NetContext* context);
[[nodiscard]] Role role_of(scene::Scene& scene);
// True when this process may change shared state of `e`: offline, or on the server.
[[nodiscard]] bool has_authority(scene::Scene& scene, Entity e);
// Owner client of `e` or its nearest networked ancestor (kServerId if none).
[[nodiscard]] std::uint16_t owner_of(scene::Scene& scene, Entity e);
// True when this machine's player input drives `e`: always offline; on the server for entities it
// owns; on a client for its own (predicted) player hierarchy.
[[nodiscard]] bool is_local(scene::Scene& scene, Entity e);
// Network variables: stored on NetState (added on demand), replicated server -> clients.
// Fails without authority or when the value is too large / not JSON-representable.
Status set_var(scene::Scene& scene, Entity e, std::string_view key, const json::Value& value);
[[nodiscard]] json::Value get_var(scene::Scene& scene, Entity e, std::string_view key);

// ---- secure sessions ----------------------------------------------------------------------------
//
// with_encryption() wraps any transport so that every packet is encrypted and authenticated
// (XChaCha20-Poly1305 with per-direction keys from an X25519 handshake, Noise "NX"-style: the
// client sends an ephemeral key, the server answers with an ephemeral and its long-term static
// key and proves it holds the static secret). Clients may pin the server's public key; servers may
// require a password, sent only after the channel is encrypted. Forged, corrupted and replayed
// packets are discarded. The session layer only sees Connected once the handshake (and password
// check) has succeeded.

using Key = std::array<std::uint8_t, 32>;
struct KeyPair {
    Key secret{};
    Key public_key{};
};
// Fills `out` from the operating system's cryptographic random generator.
Status random_bytes(std::span<std::uint8_t> out);
[[nodiscard]] Result<KeyPair> generate_key_pair();
[[nodiscard]] Key public_key_of(const Key& secret);
[[nodiscard]] std::string key_to_hex(const Key& key);
[[nodiscard]] Result<Key> key_from_hex(std::string_view hex);
// Loads a server secret key (64 hex characters) or creates one (file readable only by the owner
// on POSIX) so the public key players pin stays the same across restarts.
[[nodiscard]] Result<KeyPair> load_or_create_key(const std::filesystem::path& path);

struct SecureOptions {
    std::optional<Key> server_secret;       // servers: long-term static key (required)
    std::optional<Key> expected_server_key; // clients: refuse servers with another public key
    std::string password;                   // servers: required from clients when non-empty; clients: sent
    double handshake_timeout{5.0};          // seconds from connection to an open session
};
inline constexpr std::size_t kSecureOverhead = 26; // per-packet bytes added by encryption
[[nodiscard]] std::unique_ptr<Transport> with_encryption(std::unique_ptr<Transport> inner, SecureOptions options);

// ---- sessions ---------------------------------------------------------------------------------

struct ServerOptions {
    std::string game_id;              // clients must present the same id (project + scene)
    std::uint16_t max_clients{8};
    float snapshot_rate{30.0f};       // snapshots per second per client
    std::uint32_t snapshot_budget{1200}; // bytes per snapshot packet (excess entities deferred)
    // Interest management and bandwidth (ADR-0506).
    // Outgoing cap per client in kilobits per second, counting everything sent to it (snapshots,
    // reliable variables, components, messages). Reliable traffic is never dropped; it uses up
    // the allowance first and snapshots shrink (or skip a beat) to fit what is left. Bursts of up
    // to a quarter second are allowed. 0 = unlimited (only snapshot_budget applies).
    float client_bandwidth_kbps{0.0f};
    // Distance (m) at which an entity's snapshot priority halves: the share it gets is scaled by
    // priority_distance / (priority_distance + distance to the client's player), so nearby
    // entities update more often when the budget is tight. 0 = distance does not matter.
    float priority_distance{0.0f};
    // Interest grid cell size (m, ADR-0594). Entities with a relevancy radius are bucketed in a
    // uniform grid on the ground plane so each client's snapshot only visits nearby cells.
    // 0 = the median relevancy radius of the replicated entities, at least 1 m.
    float interest_cell{0.0f};
    // Relevancy-scoped existence (ADR-0703). Off: every client is told about every networked
    // entity (its spawn, and on join its full state) and relevancy only throttles updates. On:
    // - player characters with a relevancy radius exist on a client only while its own player is
    //   within the radius (plus `existence_hysteresis` before they leave): they spawn on it with
    //   their full state on entering and despawn on leaving, so a far character is not even
    //   known to exist (bandwidth, and no wallhack-style leak of positions or names). The owner
    //   always has its own; rosters list hidden characters with no entity.
    // - level entities with a radius exist on every client (they come from the level file), but
    //   joining sends only the variables/components of relevant ones; the rest catch up when
    //   they become relevant, as with changes made while out of range.
    // - entities spawned at run time (ADR-0709: networked entities that were not in the level
    //   when the session began, e.g. a prefab a server script instantiated) are scoped like
    //   characters: built on a client from their subtree on entering, removed on leaving.
    // Spawned entities are replicated either way; this option only scopes them.
    bool scoped_existence{false};
    // Extra fraction of the radius a scoped character must move beyond before it despawns, so
    // walking along the edge does not spawn and despawn it every tick.
    float existence_hysteresis{0.1f};
    // Networked world streaming (ADR-0714): entities for which this returns true are replicated
    // as spawned (built on clients from their subtree, ADR-0709) even when they exist when the
    // session begins, because clients do not load them from the level. Hosts that stream world
    // cells pass "created by a cell" (world::CellMember) here.
    std::function<bool(const scene::Scene&, Entity)> streamed;
    std::uint32_t input_buffer{4};    // max queued input frames per client before catch-up
    float message_rate{60.0f};        // reliable client messages per second allowed (burst = rate)
    std::uint32_t max_violations{20}; // malformed payloads before a client is kicked
    // Seconds (simulation time) a connected peer has to send its hello before it is
    // disconnected, so silent connections cannot hold slots (ADR-1269). 0 = wait forever.
    float hello_timeout{10.0f};
    float spawn_spacing{2.5f};        // player copies are placed on a ring around the template
    // Encode each snapshot against the newest one the client acknowledged: entities it already
    // knows are omitted and positions travel as millimetre deltas. Off: every changed entity is
    // sent in full and unchanged ones are repeated once a second (loss recovery).
    bool delta_snapshots{true};
    // Listen server: spawn a character for the host from the player template, driven by the
    // server's local input (sim.input). It is listed in clients() and rosters with id 0.
    bool host_player{false};
    std::string host_name{"host"};
    // A client whose connection drops (timeout, network change) can rejoin within this many
    // seconds and get its character back; meanwhile the character stays in the world with no
    // input. Clients that leave on purpose or are kicked are removed at once. 0 = off.
    float reconnect_grace{30.0f};
    // Registered components (SerializerRegistry names) whose state is mirrored to clients
    // (ADR-0258): sent in full on join and again whenever it changes, checked `component_rate`
    // times per second, reliable. Effect timers alone do not count as a change.
    std::vector<std::string> replicated_components{"Attributes", "Inventory", "Tags"};
    float component_rate{20.0f};
    // Lag compensation (ADR-0271): networked entity poses are kept for this many seconds so a
    // client's shot can be tested against what that client saw. Older claims are clamped to it,
    // future ones to the present. 0 = off (shots test the present).
    float max_rewind{0.25f};
};

class NetServer final : public NetContext {
public:
    NetServer(std::unique_ptr<Transport> transport, ServerOptions options = {});
    ~NetServer() override;
    NetServer(const NetServer&) = delete;
    NetServer& operator=(const NetServer&) = delete;

    // Installs "net.receive" (PreUpdate: connections, client input) and "net.send" (PostUpdate:
    // replication). Clears sim.input routing to per-client input for owned entities.
    void install(gameplay::Simulation& sim);
    // Disconnects every client (they see "server shutting down") and flushes.
    void shutdown(double now);

    [[nodiscard]] Role role() const noexcept override { return Role::Server; }
    [[nodiscard]] std::uint16_t local_id() const noexcept override { return kServerId; }
    [[nodiscard]] bool connected() const noexcept override { return true; }
    Status send(std::string_view name, const json::Value& value, std::uint16_t to = kAllClients) override;
    [[nodiscard]] std::vector<NetMessage> take_messages() override;
    [[nodiscard]] std::vector<ClientInfo> clients() const override; // includes the host (id 0) when hosting
    [[nodiscard]] Entity local_player() const noexcept override; // listen server: the host's character
    [[nodiscard]] NetDiagnostics diagnostics() const override;
    [[nodiscard]] std::vector<ReplicationInfo> replication() const override;
    [[nodiscard]] LagView lag_view(Entity shooter) override;
    [[nodiscard]] std::optional<math::Mat4> rewind_delta(Entity root, double time) const override;
    // Network clients (not the host), welcomed and held, ordered by id.
    [[nodiscard]] std::vector<ClientDiagnostics> client_diagnostics() const;

    // Level travel (ADR-0259). Call after `scene` loaded the next level (e.g. from
    // ScriptHost on_scene_loaded): the session stays, its clients load `level` too, every
    // client (and the host) gets a new character from the level's player templates, and scene
    // entities are announced again. Clients held for a rejoin get theirs when they come back,
    // and later joiners are sent to the level first. Scripts receive `level_changed` {level}.
    Status travel(scene::Scene& scene, std::string_view level, json::Value params = {});
    // The level of the last travel (empty before any) and how many travels happened.
    [[nodiscard]] const std::string& level() const noexcept;
    [[nodiscard]] std::uint32_t level_changes() const noexcept;

    // Manual driving (tests, tools); install() calls these from its systems.
    void receive(scene::Scene& scene, double now);
    void replicate(scene::Scene& scene, double now, float dt);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

struct ClientOptions {
    std::string host{"127.0.0.1"};
    std::uint16_t port{kDefaultPort};
    std::string name{"player"};
    std::string game_id;
    float interpolation_delay{0.1f};  // seconds behind the newest snapshot for remote entities
    float correction_rate{12.0f};     // how fast prediction errors are blended away (1/s)
    float snap_distance{2.0f};        // errors beyond this teleport the local player
    // ADR-2615: also correct the local player's movement velocity from the server's value for
    // each acknowledged input, when it differs by more than `velocity_tolerance` (m/s).
    bool reconcile_velocity{true};
    float velocity_tolerance{0.05f};
    float input_redundancy{4};        // input frames repeated in each packet (loss tolerance)
    double timeout{10.0};             // seconds without server traffic before giving up
    // After losing an established connection, keep trying to rejoin (reclaiming this player's
    // character) for this many seconds before failing. 0 = fail immediately.
    double reconnect_window{20.0};
    double reconnect_interval{1.0};   // seconds between rejoin attempts
    // Level travel (ADR-0259): the server switched every machine to `level` (a project scene path)
    // with `params`. Load it into the client's scene here (players call
    // ScriptHost::load_scene); a failure ends the connection. Unset: the level is not loaded and
    // the new level's entities are missing.
    std::function<Status(std::string_view level, const json::Value& params)> on_travel;
    // Components the client accepts from the server (ADR-0258); others are ignored.
    std::vector<std::string> replicated_components{"Attributes", "Inventory", "Tags"};
};

class NetClient final : public NetContext {
public:
    NetClient(std::unique_ptr<Transport> transport, ClientOptions options = {});
    ~NetClient() override;
    NetClient(const NetClient&) = delete;
    NetClient& operator=(const NetClient&) = delete;

    // Installs "net.receive" (PreUpdate) and "net.send" (PostUpdate). The simulation's input is
    // sampled every tick and sent to the server.
    void install(gameplay::Simulation& sim);
    void disconnect(double now);

    [[nodiscard]] Role role() const noexcept override { return Role::Client; }
    [[nodiscard]] std::uint16_t local_id() const noexcept override;
    [[nodiscard]] bool connected() const noexcept override;
    Status send(std::string_view name, const json::Value& value, std::uint16_t to = kAllClients) override;
    [[nodiscard]] std::vector<NetMessage> take_messages() override;
    [[nodiscard]] std::vector<ClientInfo> clients() const override;
    [[nodiscard]] Entity local_player() const noexcept override;
    [[nodiscard]] NetDiagnostics diagnostics() const override;
    [[nodiscard]] std::vector<ReplicationInfo> replication() const override;

    // True once the server refused or dropped the connection (see diagnostics().status).
    [[nodiscard]] bool failed() const noexcept;
    // The level the server last sent this client to (empty: still the starting scene) and the
    // number of travels it followed (ADR-0259).
    [[nodiscard]] const std::string& level() const noexcept;
    [[nodiscard]] std::uint32_t level_changes() const noexcept;

    void receive(scene::Scene& scene, double now, const gameplay::InputSource* input);
    void replicate(scene::Scene& scene, double now, float dt);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// Identifies a game build/content for the handshake: project name + scene path.
[[nodiscard]] std::string make_game_id(std::string_view project_name, std::string_view scene_path);
// Splits "host:port" (port optional, default kDefaultPort).
[[nodiscard]] Result<std::pair<std::string, std::uint16_t>> parse_address(std::string_view text);

// ---- lag-compensated hits (ADR-0271) -------------------------------------------------------

struct RewindQuery {
    math::Vec3 origin;
    math::Vec3 direction;   // need not be normalised
    float max_distance{1000.0f};
    Entity shooter;         // its networked hierarchy is never hit; on the server, its owner's view is used
    const physics::PhysicsWorld* world{nullptr}; // when set, non-networked colliders block the ray
    std::uint32_t mask{0xFFFFu}; // collider layers that can be hit
};

struct HitboxHit {
    Entity entity;           // the collider's entity
    Entity root;             // its networked root (the entity replicated as a whole)
    math::Vec3 point, normal; // where the ray met the (rewound) volume
    float distance{0};
    float rewind_ms{0};
    bool clamped{false};
};

// Ray against the colliders of networked entities as they are now (sphere, box, capsule,
// cylinder as capsule, character controllers as capsules; triggers, convex and mesh shapes are
// not hitboxes). Non-networked colliders in `world` block the ray.
[[nodiscard]] std::optional<HitboxHit> raycast_hitboxes(scene::Scene& scene, const RewindQuery& query);
// Same, with every networked root moved back to where `query.shooter`'s owner saw it (server
// with lag compensation); elsewhere identical to raycast_hitboxes.
[[nodiscard]] std::optional<HitboxHit> rewind_raycast(scene::Scene& scene, const RewindQuery& query);

namespace detail {
// `pose_delta(root)`: optional transform applied to that root's hierarchy before testing.
[[nodiscard]] std::optional<HitboxHit> raycast_networked(scene::Scene& scene, const RewindQuery& query,
                                                         const std::function<std::optional<math::Mat4>(Entity)>& pose_delta);
} // namespace detail

} // namespace gamut::net
