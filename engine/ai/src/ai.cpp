// SPDX-License-Identifier: Apache-2.0
// AiSystem: perception, behaviour tree execution and registration.
#include "gamut/ai/ai.hpp"
#include "gamut/gameplay/framework.hpp"
#include "gamut/gameplay/sim_lod.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/log.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <mutex>
#include <numbers>
#include <unordered_set>

namespace gamut::ai {

using scene::Scene;

namespace {

struct NodeState {
    bool running{false};
    bool done{false}; // Parallel children: finished in the current activation
    NodeStatus last{NodeStatus::Idle};
    std::uint64_t visit{0};
    std::uint32_t child{0};
    std::uint32_t counter{0};
    double start{0};
    double until{0};
    double cooldown_until{-1e300}; // survives activations
    math::Vec3 dest;
    bool dest_set{false};
    float score{-1.0f}; // utility score as a child of a utility composite (ADR-0494)
    std::shared_ptr<QueryProgress> query; // a time-sliced environment query in flight (ADR-1167)
};

struct Instance {
    std::shared_ptr<const BehaviorTree> tree;
    bool override_tree{false};
    std::string path;  // asset the tree came from
    std::string error;
    std::vector<NodeState> st;
    std::uint64_t tick_id{0};
    double time{0};
    float acc{0};
    Random rng;
    std::uint64_t ticks{0};
    std::uint32_t completions{0};
    NodeStatus last_root{NodeStatus::Idle};
    bool seen{false}; // still has a component (per update)
    bool seeded{false};
};

struct Noise {
    math::Vec3 position;
    float loudness;
    Entity source;
};

struct CachedTree {
    std::shared_ptr<const BehaviorTree> tree;
    std::string error;
};

math::Vec3 world_position(const Scene& s, Entity e) { return s.world_matrix(e).transform_point({}); }

bool approx(double a, double b) { return std::fabs(a - b) <= 1e-6 * std::max(1.0, std::max(std::fabs(a), std::fabs(b))); }

bool equal(const Value& a, const Value& b) {
    if (const double* x = std::get_if<double>(&a))
        if (const double* y = std::get_if<double>(&b)) return approx(*x, *y);
    if (const math::Vec3* x = std::get_if<math::Vec3>(&a))
        if (const math::Vec3* y = std::get_if<math::Vec3>(&b)) return math::length(*x - *y) <= 1e-4f;
    return a == b;
}

bool compare(const Node& n, const Blackboard& bb) {
    const Value* v = bb.find(n.key);
    const bool set = v && !std::holds_alternative<std::monostate>(*v);
    switch (n.op) {
    case CompareOp::IsSet: return set;
    case CompareOp::NotSet: return !set;
    case CompareOp::True: return set && truthy(*v);
    case CompareOp::False: return !set || !truthy(*v);
    case CompareOp::Equal: return set ? equal(*v, n.value) : std::holds_alternative<std::monostate>(n.value);
    case CompareOp::NotEqual: return !(set ? equal(*v, n.value) : std::holds_alternative<std::monostate>(n.value));
    default: break;
    }
    const double* x = set ? std::get_if<double>(v) : nullptr;
    const double* y = std::get_if<double>(&n.value);
    if (!x || !y) return false;
    switch (n.op) {
    case CompareOp::Less: return *x < *y;
    case CompareOp::LessEqual: return *x <= *y;
    case CompareOp::Greater: return *x > *y;
    case CompareOp::GreaterEqual: return *x >= *y;
    default: return false;
    }
}

std::string label(const Node& n) {
    if (!n.name.empty()) return n.name;
    std::string out(node_type_name(n.type));
    if (!n.action.empty() && (n.type == NodeType::Action || n.type == NodeType::Log)) out += " " + n.action;
    else if (n.type == NodeType::ReserveObject) out += " " + n.activity;
    else if (!n.key.empty()) out += " " + n.key;
    if (n.type == NodeType::Wait || n.type == NodeType::Cooldown || n.type == NodeType::Timeout)
        out += std::format(" {:g}s", n.seconds);
    return out;
}

} // namespace

// The query world for `e` (ADR-0460): keys resolve through `extra` first, then the blackboard
// (positions, or entities by their world position); line of sight uses physics raycasts and
// reachability the navmesh, when the scene has them. `ensure_nav` false skips the navmesh's
// up-to-date check (a hash of the level's colliders), which tree nodes run once per update (ADR-2684).
static QueryWorld query_world(Scene& s, Entity e, const Blackboard* bb, std::function<std::optional<math::Vec3>(std::string_view)> extra,
                              bool ensure_nav = true) {
    auto* nav = navigation::navigation_of(s);
    if (nav && ensure_nav) (void)nav->ensure_built_async(s);
    if (nav) nav = &nav->for_agent(s, e); // the navmesh of the agent's type (ADR-2699)
    const bool use_nav = nav && nav->valid();
    const physics::PhysicsWorld* phys = physics::world_of(s);
    QueryWorld w;
    w.self = world_position(s, e);
    w.resolve = [&s, bb, extra = std::move(extra)](std::string_view key) -> std::optional<math::Vec3> {
        if (extra)
            if (auto p = extra(key)) return p;
        const Value* v = bb ? bb->find(key) : nullptr;
        if (!v) return std::nullopt;
        if (const math::Vec3* p = std::get_if<math::Vec3>(v)) return *p;
        if (const Entity* t = std::get_if<Entity>(v))
            if (!t->is_null() && s.world().alive(*t)) return world_position(s, *t);
        return std::nullopt;
    };
    // Facing (ADR-1233): +Z of self or a blackboard entity, flattened to the ground plane.
    w.facing = [&s, e, bb](std::string_view key) -> std::optional<math::Vec3> {
        Entity who = e;
        if (key != "self") {
            const Value* v = bb ? bb->find(key) : nullptr;
            const Entity* t = v ? std::get_if<Entity>(v) : nullptr;
            if (!t || t->is_null() || !s.world().alive(*t)) return std::nullopt;
            who = *t;
        }
        const math::Vec3 f = s.world_matrix(who).transform_vector({0, 0, 1});
        return math::Vec3{f.x, 0, f.z};
    };
    w.tagged = [&s](std::string_view tag) {
        std::vector<math::Vec3> out;
        for (const Entity t : gameplay::find_tagged(s, tag)) out.push_back(world_position(s, t));
        return out;
    };
    if (phys) {
        w.line_clear = [phys, e](math::Vec3 a, math::Vec3 b) {
            const math::Vec3 d = b - a;
            const float dist = math::length(d);
            if (dist < 1e-4f) return true;
            const auto hit = phys->raycast(a, d / dist, dist, physics::kDefaultQueryMask, e); // as the agent collides (ADR-2691)
            return !hit || hit->distance >= dist - 0.05f;
        };
    }
    if (use_nav) {
        w.project = [nav](math::Vec3 p) { return nav->nearest(p, {1.0f, 4.0f, 1.0f}); };
        w.path_length = [nav](math::Vec3 a, math::Vec3 b) -> std::optional<float> {
            std::vector<math::Vec3> path;
            bool partial = false;
            if (!nav->find_path(a, b, path, &partial) || partial || path.empty()) return std::nullopt;
            float len = 0;
            math::Vec3 prev = a;
            for (const math::Vec3& p : path) len += math::length(p - prev), prev = p;
            return len;
        };
    }
    return w;
}

// Seconds a query run through AiSystem::query stays in the AI debugger (ADR-1168).
constexpr float kScriptQueryShown = 1.0f;

struct AiSystem::Impl {
    TreeLoader loader;
    std::unordered_map<std::string, CachedTree> cache;
    std::unordered_map<std::string, ActionFn> actions;
    ActionFn fallback; // actions with no registered function (Luau script tasks)
    std::unordered_map<Entity, Instance, ecs::EntityHash> instances;
    std::unordered_map<Entity, Blackboard, ecs::EntityHash> blackboards;
    double clock{0}; // seconds of updates, the blackboards' change clock (ADR-1593)
    std::unordered_map<Entity, PerceptionState, ecs::EntityHash> perception;
    std::vector<Noise> noises;
    std::unordered_map<Entity, QueryResult, ecs::EntityHash> last_query; // per entity, for debug drawing
    // Queries run through AiSystem::query (scripts, visual scripts, C++), drawn for a while (ADR-1168).
    struct ScriptQuery {
        QueryResult result;
        float age{0};
    };
    std::unordered_map<Entity, ScriptQuery, ecs::EntityHash> script_query;
    std::unordered_set<std::string> warned_actions;
    const Scene* scene{nullptr};

    // ---- smart objects (ADR-2683) ----
    struct SlotRecord {
        Entity user;              // null: not reserved
        double free_at{-1e300};   // cooling down until this clock time
    };
    struct Reservation {
        Entity object;
        std::uint32_t slot{0};
        double at{0};
    };
    std::unordered_map<Entity, std::vector<SlotRecord>, ecs::EntityHash> slot_records; // by object
    std::unordered_map<Entity, Reservation, ecs::EntityHash> reservations;            // by user

    // Forget everything tied to the previous scene.
    void rebind(const Scene& scene_) {
        if (scene == &scene_) return;
        instances.clear();
        blackboards.clear();
        perception.clear();
        last_query.clear();
        script_query.clear();
        slot_records.clear();
        reservations.clear();
        scene = &scene_;
    }

    static std::uint32_t slot_count(const SmartObjectComponent& so) {
        return so.slots.empty() ? 1u : static_cast<std::uint32_t>(std::min(so.slots.size(), kMaxSmartObjectSlots));
    }
    static float seconds(float v) { return std::isfinite(v) ? std::max(v, 0.0f) : 0.0f; }
    static std::optional<math::Vec3> slot_position(const Scene& sc, Entity obj, const SmartObjectComponent& so, std::uint32_t i) {
        const math::Vec3 local = so.slots.empty() ? math::Vec3{} : so.slots[i];
        const math::Vec3 p = sc.world_matrix(obj).transform_point(local);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return std::nullopt;
        return p;
    }

    const SlotRecord* record(Entity obj, std::uint32_t i) const {
        const auto it = slot_records.find(obj);
        return it == slot_records.end() || i >= it->second.size() ? nullptr : &it->second[i];
    }
    bool slot_free(Entity obj, std::uint32_t i) const {
        const SlotRecord* r = record(obj, i);
        return !r || (r->user.is_null() && clock + 1e-9 >= r->free_at);
    }

    // The user's reservation ends; its slot cools down for `cooldown` seconds.
    void drop(Entity user, float cooldown) {
        const auto it = reservations.find(user);
        if (it == reservations.end()) return;
        const Reservation r = it->second;
        reservations.erase(it);
        const auto rec = slot_records.find(r.object);
        if (rec == slot_records.end() || r.slot >= rec->second.size() || rec->second[r.slot].user != user) return;
        rec->second[r.slot].user = {};
        rec->second[r.slot].free_at = clock + cooldown;
    }

    void take(Scene& sc, Entity user, Entity obj, std::uint32_t i, std::uint32_t count) {
        if (const auto it = reservations.find(user); it != reservations.end()) {
            const auto* old = sc.world().get<SmartObjectComponent>(it->second.object);
            drop(user, old ? seconds(old->cooldown) : 0.0f);
        }
        auto& recs = slot_records[obj];
        if (recs.size() < count) recs.resize(count);
        recs[i].user = user;
        reservations[user] = {obj, i, clock};
    }

    // Ends reservations whose user or object is gone, whose object stopped offering the slot
    // and those held past `reservation_time`; forgets objects that no longer exist.
    void prune(Scene& sc) {
        auto& w = sc.world();
        std::vector<std::pair<Entity, float>> ended;
        for (const auto& [user, r] : reservations) {
            const SmartObjectComponent* so = w.alive(r.object) ? w.get<SmartObjectComponent>(r.object) : nullptr;
            bool end = !w.alive(user) || !so || !so->enabled || r.slot >= slot_count(*so);
            if (!end && seconds(so->reservation_time) > 0 && clock - r.at + 1e-6 >= seconds(so->reservation_time)) end = true;
            if (end) ended.emplace_back(user, so ? seconds(so->cooldown) : 0.0f);
        }
        for (const auto& [user, cd] : ended) drop(user, cd);
        std::erase_if(slot_records, [&](const auto& kv) { return !w.alive(kv.first) || !w.has<SmartObjectComponent>(kv.first); });
    }

    std::optional<SmartObjectClaim> claim_of(Scene& sc, Entity user) const {
        const auto it = reservations.find(user);
        if (it == reservations.end()) return std::nullopt;
        const Reservation& r = it->second;
        auto& w = sc.world();
        const SmartObjectComponent* so = w.alive(r.object) && w.alive(user) ? w.get<SmartObjectComponent>(r.object) : nullptr;
        if (!so || !so->enabled || r.slot >= slot_count(*so)) return std::nullopt;
        const auto p = slot_position(sc, r.object, *so, r.slot);
        if (!p) return std::nullopt;
        return SmartObjectClaim{r.object, r.slot, *p};
    }

    std::optional<SmartObjectClaim> reserve_nearest(Scene& sc, Entity user, std::string_view activity, float radius) {
        auto& w = sc.world();
        if (!w.alive(user) || activity.empty()) return std::nullopt;
        prune(sc);
        if (const auto it = reservations.find(user); it != reservations.end()) {
            const auto* so = w.get<SmartObjectComponent>(it->second.object);
            if (so && so->activity == activity)
                if (auto c = claim_of(sc, user)) return c;
        }
        radius = seconds(radius);
        const math::Vec3 from = world_position(sc, user);
        struct Best {
            Entity obj;
            std::uint32_t slot{0}, count{0};
            math::Vec3 pos;
            float d2{0};
        };
        std::optional<Best> best;
        w.each<SmartObjectComponent>([&](Entity o, SmartObjectComponent& so) {
            if (!so.enabled || so.activity != activity || o == user) return;
            const std::uint32_t count = slot_count(so);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (!slot_free(o, i)) continue;
                const auto p = slot_position(sc, o, so, i);
                if (!p) continue;
                const math::Vec3 d = *p - from;
                const float d2 = d.x * d.x + d.y * d.y + d.z * d.z;
                if (radius > 0 && d2 > radius * radius) continue;
                if (!best || d2 < best->d2) best = Best{o, i, count, *p, d2};
            }
        });
        if (!best) return std::nullopt;
        take(sc, user, best->obj, best->slot, best->count);
        return SmartObjectClaim{best->obj, best->slot, best->pos};
    }

    bool reserve_slot(Scene& sc, Entity user, Entity obj, std::uint32_t i) {
        auto& w = sc.world();
        if (!w.alive(user) || !w.alive(obj) || user == obj) return false;
        prune(sc);
        const auto* so = w.get<SmartObjectComponent>(obj);
        if (!so || !so->enabled || i >= slot_count(*so) || !slot_position(sc, obj, *so, i)) return false;
        if (const auto it = reservations.find(user); it != reservations.end() && it->second.object == obj && it->second.slot == i)
            return true;
        if (!slot_free(obj, i)) return false;
        take(sc, user, obj, i, slot_count(*so));
        return true;
    }

    bool release(Scene& sc, Entity user) {
        const auto it = reservations.find(user);
        if (it == reservations.end()) return false;
        const auto* so = sc.world().alive(it->second.object) ? sc.world().get<SmartObjectComponent>(it->second.object) : nullptr;
        drop(user, so ? seconds(so->cooldown) : 0.0f);
        return true;
    }

    // Per-tick context.
    Scene* s{nullptr};
    Entity e;
    Instance* in{nullptr};
    Blackboard* bb{nullptr};
    float dt{0};

    const CachedTree& load(const std::string& path) {
        if (auto it = cache.find(path); it != cache.end()) return it->second;
        CachedTree c;
        if (path.empty()) c.error = "no behaviour tree set";
        else if (!loader) c.error = "no tree loader for " + path;
        else if (auto text = loader(path); !text) c.error = path + ": " + text.error().message;
        else if (auto tree = BehaviorTree::parse(*text, path); !tree) c.error = path + ": " + tree.error().message;
        else c.tree = *tree;
        if (!c.error.empty()) GAMUT_LOG_WARN("ai", "{}", c.error);
        return cache.emplace(path, std::move(c)).first->second;
    }

    void start(Instance& inst, std::shared_ptr<const BehaviorTree> tree, Entity entity) {
        if (!inst.seeded && s) {
            // Per-entity random stream (stable across runs for a saved scene).
            const Uuid id = s->uuid(entity);
            inst.rng.reseed(id.hi ^ (id.lo * 0x9e3779b97f4a7c15ull) ^ entity.index);
            inst.seeded = true;
        }
        inst.tree = std::move(tree);
        inst.st.assign(inst.tree ? inst.tree->nodes().size() : 0, {});
        inst.acc = 0;
        inst.last_root = NodeStatus::Idle;
        inst.ticks = 0;
        inst.completions = 0;
        if (inst.tree) {
            Blackboard& b = blackboards[entity];
            for (const auto& [k, v] : inst.tree->defaults().entries())
                if (!b.has(k)) b.set(k, v);
        }
    }

    // ---- node execution -------------------------------------------------------------------

    const std::vector<Node>& nodes() const { return in->tree->nodes(); }

    std::uint32_t subtree_end(std::uint32_t i) const {
        const auto& n = nodes();
        std::uint32_t j = i + 1;
        while (j < n.size() && n[j].depth > n[i].depth) ++j;
        return j;
    }

    void abort_node(std::uint32_t j) {
        NodeState& st = in->st[j];
        if (!st.running) return;
        st.running = false;
        st.last = NodeStatus::Idle;
        const Node& n = nodes()[j];
        st.query.reset();
        if (n.type == NodeType::MoveTo && st.dest_set) {
            if (auto* nav = navigation::navigation_of(*s)) {
                const auto a = nav->agent_state(e);
                if (a.has_destination && math::length(a.destination - st.dest) < 1e-3f) nav->stop(*s, e);
            }
        } else if (n.type == NodeType::Action) {
            ActionContext ctx{*s, e, *bb, n, dt, false, true};
            if (auto it = actions.find(n.action); it != actions.end() && it->second) (void)it->second(ctx);
            else if (fallback) (void)fallback(ctx);
        }
    }

    void abort_subtree(std::uint32_t i) {
        for (std::uint32_t j = i, end = subtree_end(i); j < end; ++j) abort_node(j);
    }

    NodeStatus tick(std::uint32_t i) {
        NodeState& st = in->st[i];
        const bool first = !st.running;
        if (first) {
            st.child = 0;
            st.counter = 0;
            st.start = in->time - dt; // the frame the node starts in counts towards its time
            st.dest_set = false;
            if (nodes()[i].type == NodeType::Parallel)
                for (std::uint32_t c : nodes()[i].children) in->st[c].done = false;
        }
        st.visit = in->tick_id;
        const NodeStatus out = exec(i, first);
        NodeState& after = in->st[i]; // same storage (vector is not resized during ticks)
        after.running = out == NodeStatus::Running;
        after.last = out;
        return out;
    }

    NodeStatus exec(std::uint32_t i, bool first) {
        const Node& n = nodes()[i];
        NodeState& st = in->st[i];
        switch (n.type) {
        case NodeType::Sequence:
        case NodeType::Selector: {
            const bool seq = n.type == NodeType::Sequence;
            const NodeStatus stop_on = seq ? NodeStatus::Failure : NodeStatus::Success;
            for (std::uint32_t c = n.reactive ? 0 : st.child; c < n.children.size(); ++c) {
                const NodeStatus r = tick(n.children[c]);
                if (r == NodeStatus::Running) {
                    st.child = c;
                    return NodeStatus::Running;
                }
                if (r == stop_on) return r;
            }
            return seq ? NodeStatus::Success : NodeStatus::Failure;
        }
        case NodeType::Parallel: {
            const auto total = static_cast<std::uint32_t>(n.children.size());
            const std::uint32_t need = n.threshold ? n.threshold : total;
            std::uint32_t ok = 0, bad = 0;
            for (std::uint32_t c : n.children) {
                NodeState& cs = in->st[c];
                if (!cs.done) {
                    const NodeStatus r = tick(c);
                    if (r != NodeStatus::Running) in->st[c].done = true;
                }
                if (in->st[c].done) (in->st[c].last == NodeStatus::Success ? ok : bad) += 1;
            }
            NodeStatus out = NodeStatus::Running;
            if (ok >= need) out = NodeStatus::Success;
            else if (bad > total - need) out = NodeStatus::Failure;
            if (out != NodeStatus::Running)
                for (std::uint32_t c : n.children) abort_subtree(c);
            return out;
        }
        case NodeType::Utility: return utility(n, st, first);
        case NodeType::Inverter: {
            const NodeStatus r = tick(n.children[0]);
            return r == NodeStatus::Success ? NodeStatus::Failure : r == NodeStatus::Failure ? NodeStatus::Success : r;
        }
        case NodeType::Succeeder: return tick(n.children[0]) == NodeStatus::Running ? NodeStatus::Running : NodeStatus::Success;
        case NodeType::Failer: return tick(n.children[0]) == NodeStatus::Running ? NodeStatus::Running : NodeStatus::Failure;
        case NodeType::Repeat: {
            const NodeStatus r = tick(n.children[0]);
            if (r != NodeStatus::Success) return r;
            ++st.counter;
            return n.count && st.counter >= n.count ? NodeStatus::Success : NodeStatus::Running;
        }
        case NodeType::Cooldown: {
            if (first && in->time + 1e-6 < st.cooldown_until) return NodeStatus::Failure;
            const NodeStatus r = tick(n.children[0]);
            if (r != NodeStatus::Running) in->st[i].cooldown_until = in->time + n.seconds;
            return r;
        }
        case NodeType::Timeout: {
            if (!first && in->time - st.start + 1e-6 >= static_cast<double>(n.seconds)) {
                abort_subtree(n.children[0]);
                return NodeStatus::Failure;
            }
            return tick(n.children[0]);
        }
        case NodeType::Guard: return compare(n, *bb) ? tick(n.children[0]) : NodeStatus::Failure;
        case NodeType::Wait: {
            if (first) {
                const float dev = n.deviation > 0 ? in->rng.range_float(-n.deviation, n.deviation) : 0.0f;
                st.until = st.start + std::max(0.0f, n.seconds + dev);
            }
            return in->time + 1e-6 >= st.until ? NodeStatus::Success : NodeStatus::Running;
        }
        case NodeType::Check: return compare(n, *bb) ? NodeStatus::Success : NodeStatus::Failure;
        case NodeType::Set: bb->set(n.key, n.value); return NodeStatus::Success;
        case NodeType::Clear: bb->erase(n.key); return NodeStatus::Success;
        case NodeType::MoveTo: return move_to(n, st, first);
        case NodeType::RandomPoint: return random_point(n);
        case NodeType::Query: return env_query(n, st, first);
        case NodeType::Action: {
            ActionContext ctx{*s, e, *bb, n, dt, first, false};
            const auto it = actions.find(n.action);
            NodeStatus r = NodeStatus::Idle;
            if (it != actions.end() && it->second) r = it->second(ctx);
            else if (fallback) r = fallback(ctx);
            if (r == NodeStatus::Idle && (it == actions.end() || !it->second)) {
                if (warned_actions.insert(n.action).second) GAMUT_LOG_WARN("ai", "unknown action \"{}\"", n.action);
            }
            return r == NodeStatus::Idle ? NodeStatus::Failure : r;
        }
        case NodeType::Succeed: return NodeStatus::Success;
        case NodeType::Fail: return NodeStatus::Failure;
        case NodeType::Log: GAMUT_LOG_INFO("ai", "{}", n.action); return NodeStatus::Success;
        case NodeType::ReserveObject: {
            const auto c = reserve_nearest(*s, e, n.activity, n.radius);
            if (!c) return NodeStatus::Failure;
            bb->set(n.key, c->position);
            bb->set(n.key + "_object", c->object);
            bb->set(n.key + "_slot", static_cast<double>(c->slot));
            return NodeStatus::Success;
        }
        case NodeType::ReleaseObject:
            (void)release(*s, e);
            if (!n.key.empty()) {
                bb->erase(n.key);
                bb->erase(n.key + "_object");
                bb->erase(n.key + "_slot");
            }
            return NodeStatus::Success;
        }
        return NodeStatus::Failure;
    }

    // ---- utility (ADR-0494) ----

    // `entity_key:name` reads another entity's attribute or tag through the entity in blackboard
    // key `entity_key` (ADR-1594); a plain name reads the tree's own entity. Null when the key
    // holds no live entity.
    std::pair<Entity, std::string_view> subject(std::string_view key) const {
        const std::size_t colon = key.find(':');
        if (colon == std::string_view::npos) return {e, key};
        const Value* v = bb->find(key.substr(0, colon));
        const Entity* t = v ? std::get_if<Entity>(v) : nullptr;
        if (!t || t->is_null() || !s->world().alive(*t)) return {Entity{}, {}};
        return {*t, key.substr(colon + 1)};
    }

    float score_child(const Node& c) const {
        constexpr std::size_t kMax = 32;
        float responses[kMax];
        std::size_t count = 0;
        for (const Consideration& k : c.considerations) {
            if (count == kMax) break;
            double input = 0;
            if (k.input == ConsiderationInput::Distance) {
                const Value* v = bb->find(k.key);
                std::optional<math::Vec3> p;
                if (const math::Vec3* q = v ? std::get_if<math::Vec3>(v) : nullptr) p = *q;
                else if (const Entity* t = v ? std::get_if<Entity>(v) : nullptr) {
                    if (!t->is_null() && s->world().alive(*t)) p = world_position(*s, *t);
                }
                if (!p) return 0.0f; // nothing to measure to: the option is not available
                input = math::length(*p - world_position(*s, e));
            } else if (k.input == ConsiderationInput::Angle) { // ADR-1592
                const Value* v = bb->find(k.key);
                std::optional<math::Vec3> p;
                if (const math::Vec3* q = v ? std::get_if<math::Vec3>(v) : nullptr) p = *q;
                else if (const Entity* t = v ? std::get_if<Entity>(v) : nullptr) {
                    if (!t->is_null() && s->world().alive(*t)) p = world_position(*s, *t);
                }
                if (!p) return 0.0f;
                const math::Vec3 f = s->world_matrix(e).transform_vector({0, 0, 1});
                const math::Vec3 d = *p - world_position(*s, e);
                const double fl = std::hypot(f.x, f.z), dl = std::hypot(d.x, d.z);
                if (fl < 1e-6 || dl < 1e-6) input = 0; // on top of it or facing straight up: dead ahead
                else input = std::acos(std::clamp((f.x * d.x + f.z * d.z) / (fl * dl), -1.0, 1.0)) * (180.0 / std::numbers::pi);
            } else if (k.input == ConsiderationInput::Attribute) { // ADR-1592
                const auto [who, name] = subject(k.key);
                if (who.is_null()) return 0.0f;
                const std::optional<float> a = gameplay::attribute(*s, who, name);
                if (!a) return 0.0f;
                input = *a;
            } else if (k.input == ConsiderationInput::TimeSince) { // ADR-1593
                const std::optional<double> at = bb->changed_at(k.key);
                if (!at) return 0.0f;
                input = std::max(0.0, bb->clock() - *at);
            } else if (k.input == ConsiderationInput::Tag) { // ADR-1592
                const auto [who, name] = subject(k.key);
                if (who.is_null()) return 0.0f; // no such entity: the option is not available
                input = gameplay::has_tag(*s, who, name) ? 1.0 : 0.0;
            } else {
                const Value* v = bb->find(k.key);
                const double* d = v ? std::get_if<double>(v) : nullptr;
                const bool* b = v ? std::get_if<bool>(v) : nullptr;
                if (!d && !b) return 0.0f;
                input = d ? *d : (*b ? 1.0 : 0.0);
            }
            responses[count++] = consideration_response(k, input);
        }
        return combine_considerations(responses, count, c.utility_weight);
    }

    NodeStatus utility(const Node& n, NodeState& st, bool first) {
        constexpr std::uint32_t kNone = 0xFFFFFFFFu;
        const auto total = static_cast<std::uint32_t>(n.children.size());
        std::uint32_t current = !first && st.child < total && in->st[n.children[st.child]].running ? st.child : kNone;
        std::uint32_t failed = kNone; // tried and failed this tick
        const bool rescore = current == kNone || n.seconds <= 0.0f || in->time + 1e-6 >= st.until;
        if (!rescore) {
            const NodeStatus r = tick(n.children[current]);
            if (r != NodeStatus::Failure) return r;
            failed = current;
            current = kNone;
        }
        // Score every child, give the running one its momentum, rank best first (ties keep order).
        std::vector<std::pair<float, std::uint32_t>> ranked;
        ranked.reserve(total);
        for (std::uint32_t c = 0; c < total; ++c) {
            const float score = score_child(nodes()[n.children[c]]);
            in->st[n.children[c]].score = score;
            const float rank = c == current ? score * (1.0f + std::max(0.0f, n.momentum)) : score;
            if (score > 0.0f && c != failed) ranked.emplace_back(rank, c);
        }
        std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (const auto& entry : ranked) {
            const std::uint32_t c = entry.second;
            // Switch: stop the old option before starting the new one (`current` is cleared below
            // once this child does not keep running).
            if (current != kNone && c != current) abort_subtree(n.children[current]);
            const NodeStatus r = tick(n.children[c]);
            if (r == NodeStatus::Running) {
                st.child = c; // node states are not resized during a tick, so `st` is still valid
                st.until = in->time + n.seconds;
                return NodeStatus::Running;
            }
            if (r == NodeStatus::Success) return NodeStatus::Success;
            current = kNone; // it failed and is no longer running
        }
        if (current != kNone) abort_subtree(n.children[current]);
        return NodeStatus::Failure;
    }

    std::optional<math::Vec3> resolve(const Node& n) const {
        const Value* v = bb->find(n.key);
        if (!v) return std::nullopt;
        if (const math::Vec3* p = std::get_if<math::Vec3>(v)) return *p;
        if (const Entity* t = std::get_if<Entity>(v)) {
            if (!t->is_null() && s->world().alive(*t) && *t != e) return world_position(*s, *t);
        }
        return std::nullopt;
    }

    NodeStatus move_to(const Node& n, NodeState& st, bool first) {
        const auto target = resolve(n);
        if (!target || !s->world().alive(e)) return NodeStatus::Failure;
        const math::Vec3 pos = world_position(*s, e);
        const float dist = std::hypot(target->x - pos.x, target->z - pos.z);
        auto* nav = navigation::navigation_of(*s);
        const bool agent = nav && s->world().has<navigation::NavAgentComponent>(e);
        if (dist <= n.acceptance && (agent || std::fabs(target->y - pos.y) <= std::max(n.acceptance, 0.5f))) {
            if (agent && st.dest_set) nav->stop(*s, e);
            st.dest_set = false;
            return NodeStatus::Success;
        }
        if (agent) {
            const float repath = std::max(0.25f, n.acceptance * 0.5f);
            if (first || !st.dest_set || math::length(*target - st.dest) > repath) {
                if (!nav->set_destination(*s, e, *target)) return NodeStatus::Failure;
                st.dest = *target;
                st.dest_set = true;
                return NodeStatus::Running;
            }
            const auto a = nav->agent_state(e);
            if (!a.active) return NodeStatus::Failure;
            if (a.reached || !a.has_destination) {
                st.dest_set = false;
                // Arrived as close as the navmesh allows: success unless the goal was unreachable.
                return a.partial ? NodeStatus::Failure : NodeStatus::Success;
            }
            return NodeStatus::Running;
        }
        // No agent: move the transform straight towards the target.
        auto* tr = s->world().get<scene::Transform>(e);
        if (!tr) return NodeStatus::Failure;
        st.dest = *target;
        st.dest_set = true;
        const math::Vec3 to = *target - pos;
        const float len = math::length(to);
        const float step = n.speed * dt;
        const math::Vec3 delta = len <= step || len <= 1e-6f ? to : to * (step / len);
        // Positions are parent-relative: convert the world delta.
        const scene::Entity parent = s->parent(e);
        const math::Vec3 local = parent.is_null() ? delta : math::inverse(s->world_matrix(parent)).transform_vector(delta);
        tr->position = tr->position + local;
        if (len > 1e-4f && (std::fabs(to.x) + std::fabs(to.z)) > 1e-4f)
            tr->rotation = math::Quat::axis_angle({0, 1, 0}, std::atan2(to.x, to.z));
        return len <= step ? NodeStatus::Success : NodeStatus::Running;
    }

    NodeStatus random_point(const Node& n) {
        if (!s->world().alive(e)) return NodeStatus::Failure;
        const math::Vec3 origin = world_position(*s, e);
        auto* nav = navigation::navigation_of(*s);
        ensure_nav();
        if (nav) nav = &nav->for_agent(*s, e); // the navmesh of the agent's type (ADR-2699)
        for (int attempt = 0; attempt < 8; ++attempt) {
            const float a = in->rng.range_float(0.0f, 2.0f * std::numbers::pi_v<float>);
            const float r = n.radius * std::sqrt(in->rng.next_float());
            const math::Vec3 p{origin.x + std::sin(a) * r, origin.y, origin.z + std::cos(a) * r};
            if (!nav || !nav->valid()) {
                bb->set(n.key, p);
                return NodeStatus::Success;
            }
            if (auto q = nav->nearest(p, {1.0f, 4.0f, 1.0f})) {
                bb->set(n.key, *q);
                return NodeStatus::Success;
            }
        }
        return NodeStatus::Failure;
    }

    // Environment query (ADR-0460): candidates around a point, filtered and scored by distance,
    // line of sight (physics raycasts) and navmesh reachability. Best point -> `key`.
    // With `per_tick` set the candidates are tested over several ticks (ADR-1167) and the node
    // stays Running until the last one; the debugger keeps showing the previous finished result.
    NodeStatus env_query(const Node& n, NodeState& st, bool first) {
        if (!s->world().alive(e)) return NodeStatus::Failure;
        if (first || !st.query) st.query = std::make_shared<QueryProgress>();
        if (!query_step(n.query, (ensure_nav(), query_world(*s, e, bb, {}, false)), *st.query, n.query.per_tick)) return NodeStatus::Running;
        QueryResult& r = last_query[e] = std::move(st.query->result);
        st.query.reset();
        if (r.items.empty()) return NodeStatus::Failure;
        bb->set(n.key, r.items.front().position);
        bb->set(n.key + "_score", static_cast<double>(r.items.front().score));
        return NodeStatus::Success;
    }

    void run(Instance& inst, float step) {
        in = &inst;
        bb = &blackboards[e];
        bb->set_clock(clock);
        dt = step;
        inst.time += step;
        ++inst.tick_id;
        ++inst.ticks;
        const NodeStatus r = tick(0);
        // Running nodes that were not reached this tick were pre-empted.
        for (std::uint32_t j = 0; j < inst.st.size(); ++j)
            if (inst.st[j].running && inst.st[j].visit != inst.tick_id) abort_node(j);
        inst.last_root = r;
        if (r != NodeStatus::Running) ++inst.completions;
        in = nullptr;
    }

    void abort_all(Instance& inst) {
        if (!inst.tree) return;
        in = &inst;
        bb = &blackboards[e];
        for (std::uint32_t j = 0; j < inst.st.size(); ++j) abort_node(j);
        in = nullptr;
    }

    // ---- perception -----------------------------------------------------------------------

    // The navmesh's up-to-date check hashes every collider of the level, so tree nodes that need
    // the navmesh run it at most once per update_trees instead of once per agent (ADR-2684).
    Scene* nav_ensured{nullptr};
    void ensure_nav() {
        if (nav_ensured == s) return;
        nav_ensured = s;
        if (auto* nav = navigation::navigation_of(*s)) (void)nav->ensure_built_async(*s);
    }

    Scene* perceived{nullptr}; // update_perception ran for this scene since the last update_trees (ADR-2618)

    void perceive(Scene& sc, float step, AiStats& stats) {
        auto& w = sc.world();
        struct Target {
            Entity e;
            std::uint32_t team;
            math::Vec3 aim;
        };
        std::vector<Target> targets;
        w.each<PerceptibleComponent>([&](Entity t, PerceptibleComponent& p) {
            if (p.enabled && p.team) targets.push_back({t, p.team, world_position(sc, t) + math::Vec3{0, p.height, 0}});
        });
        std::vector<std::pair<Entity, PerceptionComponent>> perceivers;
        w.each<PerceptionComponent>([&](Entity e2, PerceptionComponent& p) { perceivers.emplace_back(e2, p); });
        stats.perceivers = static_cast<std::uint32_t>(perceivers.size());
        const physics::PhysicsWorld* phys = physics::world_of(sc);
        std::unordered_set<Entity, ecs::EntityHash> live;
        for (const auto& [pe, pc] : perceivers) {
            live.insert(pe);
            PerceptionState& ps = perception[pe];
            const math::Mat4 m = sc.world_matrix(pe);
            const math::Vec3 pos = m.transform_point({});
            const math::Vec3 eye = pos + math::Vec3{0, pc.eye_height, 0};
            math::Vec3 fwd = m.transform_vector({0, 0, 1});
            fwd = math::length(fwd) > 1e-6f ? math::normalize(fwd) : math::Vec3{0, 0, 1};
            const float half = std::clamp(std::isfinite(pc.fov) ? pc.fov : 120.0f, 0.0f, 360.0f) * 0.5f;
            const float cos_half = std::cos(math::radians(std::min(half, 180.0f)));
            const float range = std::isfinite(pc.sight_range) ? std::max(pc.sight_range, 0.0f) : 0.0f;
            std::vector<std::pair<float, Entity>> seen;
            for (const Target& t : targets) {
                if (t.e == pe || !(t.team & pc.target_mask) || sc.is_descendant(t.e, pe)) continue;
                const math::Vec3 d = t.aim - eye;
                const float dist = math::length(d);
                if (dist > range) continue;
                if (dist > 1e-4f && half < 180.0f && math::dot(d / dist, fwd) < cos_half) continue;
                if (pc.line_of_sight && phys && dist > 1e-4f) {
                    const auto hit = phys->raycast(eye, d / dist, dist, pc.occlusion_mask, pe);
                    if (hit && hit->entity != t.e && !sc.is_descendant(hit->entity, t.e) && hit->distance < dist - 0.05f) continue;
                }
                seen.emplace_back(dist, t.e);
            }
            std::sort(seen.begin(), seen.end(), [](const auto& a, const auto& b) {
                return a.first != b.first ? a.first < b.first : a.second.bits() < b.second.bits();
            });
            ps.seen.clear();
            for (const auto& [d, t] : seen) ps.seen.push_back(t);
            const bool keep = !ps.target.is_null() && std::find(ps.seen.begin(), ps.seen.end(), ps.target) != ps.seen.end();
            if (!keep && !ps.seen.empty()) ps.target = ps.seen.front();
            ps.visible = !ps.target.is_null() && std::find(ps.seen.begin(), ps.seen.end(), ps.target) != ps.seen.end();
            if (ps.visible) {
                ps.last_position = world_position(sc, ps.target);
                ps.since_seen = 0;
            } else if (!ps.target.is_null()) {
                ps.since_seen += step;
                if (ps.since_seen > pc.memory || !w.alive(ps.target)) ps.target = {};
            }
            bool heard_now = false;
            for (const Noise& nz : noises) {
                if (nz.source == pe) continue;
                if (math::length(nz.position - pos) <= std::max(pc.hearing_range, 0.0f) + std::max(nz.loudness, 0.0f) &&
                    pc.hearing_range > 0) {
                    ps.noise_position = nz.position;
                    heard_now = true;
                }
            }
            if (heard_now) {
                ps.heard = true;
                ps.since_heard = 0;
            } else if (ps.heard) {
                ps.since_heard += step;
                if (ps.since_heard > pc.memory) ps.heard = false;
            }
            Blackboard& b = blackboards[pe];
            const std::string& key = pc.target_key.empty() ? std::string("target") : pc.target_key;
            if (!ps.target.is_null()) {
                b.set(key, ps.target);
                b.set(key + "_position", ps.last_position);
            } else {
                b.erase(key);
            }
            b.set(key + "_visible", ps.visible);
            b.set("heard", ps.heard);
            if (ps.heard) b.set("noise_position", ps.noise_position);
        }
        noises.clear();
        std::erase_if(perception, [&](const auto& kv) { return !live.contains(kv.first); });
    }
};

AiSystem::AiSystem(TreeLoader loader) : impl_(std::make_unique<Impl>()) {
    register_components();
    impl_->loader = std::move(loader);
}

AiSystem::~AiSystem() = default;

void AiSystem::register_action(std::string name, ActionFn fn) { impl_->actions[std::move(name)] = std::move(fn); }

void AiSystem::set_fallback_action(ActionFn fn) { impl_->fallback = std::move(fn); }

bool AiSystem::has_fallback_action() const noexcept { return static_cast<bool>(impl_->fallback); }

bool AiSystem::has_action(std::string_view name) const noexcept {
    return impl_->actions.contains(std::string(name));
}

void AiSystem::set_tree(Scene& scene, Entity e, std::shared_ptr<const BehaviorTree> tree) {
    Impl& im = *impl_;
    if (!scene.world().alive(e)) return;
    im.rebind(scene);
    Instance& inst = im.instances[e];
    im.s = &scene;
    im.e = e;
    im.abort_all(inst);
    inst.override_tree = tree != nullptr;
    inst.path.clear();
    inst.error.clear();
    im.start(inst, std::move(tree), e);
}

void AiSystem::reload(std::string_view path) {
    Impl& im = *impl_;
    if (path.empty()) im.cache.clear();
    else im.cache.erase(std::string(path));
    for (auto& [e, inst] : im.instances)
        if (!inst.override_tree && (path.empty() || inst.path == path)) {
            inst.path.clear(); // re-resolved (and restarted) on the next update
            inst.error.clear();
        }
}

Blackboard* AiSystem::blackboard(Scene& scene, Entity e) {
    if (!scene.world().alive(e)) return nullptr;
    Impl& im = *impl_;
    im.rebind(scene);
    Blackboard& b = im.blackboards[e];
    b.set_clock(im.clock); // changes from scripts are stamped with the latest update's time
    return &b;
}

const PerceptionState* AiSystem::perception(Scene& scene, Entity e) const {
    if (impl_->scene != &scene) return nullptr;
    const auto it = impl_->perception.find(e);
    return it == impl_->perception.end() ? nullptr : &it->second;
}

QueryResult AiSystem::query(Scene& scene, Entity e, const EnvQuery& q,
                            std::function<std::optional<math::Vec3>(std::string_view)> extra) {
    QueryResult r;
    if (!scene.world().alive(e)) {
        r.error = "entity was destroyed";
        return r;
    }
    r = run_query(q, query_world(scene, e, blackboard(scene, e), std::move(extra)));
    // Keep it for the AI debugger (ADR-1168), unless this system is driving a different scene.
    Impl& im = *impl_;
    if (im.scene == nullptr || im.scene == &scene) {
        im.scene = &scene;
        im.script_query[e] = {r, 0.0f};
    }
    return r;
}

void AiSystem::report_noise(math::Vec3 position, float loudness, Entity source) {
    impl_->noises.push_back({position, std::isfinite(loudness) ? loudness : 0.0f, source});
}

// ---- smart objects (ADR-2683) ----------------------------------------------------------------------

std::string_view slot_state_name(SlotState s) noexcept {
    switch (s) {
    case SlotState::Free: return "free";
    case SlotState::Reserved: return "reserved";
    case SlotState::Cooling: return "cooling";
    case SlotState::Disabled: return "disabled";
    }
    return "free";
}

std::optional<SmartObjectClaim> AiSystem::reserve_smart_object(Scene& scene, Entity user, std::string_view activity,
                                                               float radius) {
    Impl& im = *impl_;
    im.rebind(scene);
    return im.reserve_nearest(scene, user, activity, radius);
}

bool AiSystem::reserve_smart_object_slot(Scene& scene, Entity user, Entity object, std::uint32_t slot) {
    Impl& im = *impl_;
    im.rebind(scene);
    return im.reserve_slot(scene, user, object, slot);
}

bool AiSystem::release_smart_object(Scene& scene, Entity user) {
    Impl& im = *impl_;
    if (im.scene != &scene) return false;
    return im.release(scene, user);
}

std::optional<SmartObjectClaim> AiSystem::smart_object_reservation(Scene& scene, Entity user) const {
    const Impl& im = *impl_;
    if (im.scene != &scene) return std::nullopt;
    return im.claim_of(scene, user);
}

std::vector<SmartObjectSlot> AiSystem::smart_object_slots(Scene& scene, Entity object) const {
    const Impl& im = *impl_;
    std::vector<SmartObjectSlot> out;
    auto& w = scene.world();
    const auto* so = w.alive(object) ? w.get<SmartObjectComponent>(object) : nullptr;
    if (!so) return out;
    const bool mine = im.scene == &scene;
    const std::uint32_t count = Impl::slot_count(*so);
    out.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        SmartObjectSlot slot;
        slot.position = Impl::slot_position(scene, object, *so, i).value_or(math::Vec3{});
        const Impl::SlotRecord* r = mine ? im.record(object, i) : nullptr;
        if (!so->enabled) slot.state = SlotState::Disabled;
        else if (r && !r->user.is_null() && w.alive(r->user)) {
            slot.state = SlotState::Reserved;
            slot.user = r->user;
        } else if (r && im.clock + 1e-9 < r->free_at) {
            slot.state = SlotState::Cooling;
            slot.cooldown_left = static_cast<float>(r->free_at - im.clock);
        }
        out.push_back(slot);
    }
    return out;
}

void AiSystem::update(Scene& scene, float dt) {
    update_perception(scene, dt);
    update_trees(scene, dt);
}

void AiSystem::update_perception(Scene& scene, float dt) {
    Impl& im = *impl_;
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    im.rebind(scene);
    im.s = &scene;
    im.clock += dt;
    for (auto& [be, b] : im.blackboards) b.set_clock(im.clock); // perception writes are stamped now too
    im.perceive(scene, dt, stats_);
    im.perceived = &scene;
}

void AiSystem::update_trees(Scene& scene, float dt) {
    Impl& im = *impl_;
    if (!std::isfinite(dt) || dt < 0) dt = 0;
    if (im.perceived != &scene) update_perception(scene, dt);
    im.perceived = nullptr;
    im.s = &scene;
    im.nav_ensured = nullptr;

    auto& w = scene.world();
    im.prune(scene); // reservations of dead users, removed objects and expired holds end first (ADR-2683)
    std::vector<std::pair<Entity, BehaviorTreeComponent>> trees;
    w.each<BehaviorTreeComponent>([&](Entity e, BehaviorTreeComponent& c) { trees.emplace_back(e, c); });
    for (auto& [e, inst] : im.instances) inst.seen = false;
    stats_.trees = 0;
    stats_.lod_skipped = 0;
    for (const auto& [e, c] : trees) {
        Instance& inst = im.instances[e];
        inst.seen = true;
        im.e = e;
        if (!c.enabled) {
            im.abort_all(inst);
            continue;
        }
        if (!inst.override_tree && (inst.path != c.tree || (!inst.tree && inst.error.empty()))) {
            im.abort_all(inst);
            inst.path = c.tree;
            const CachedTree& ct = im.load(c.tree);
            inst.error = ct.error;
            if (!ct.error.empty()) ++stats_.load_errors;
            im.start(inst, ct.tree, e);
        }
        if (!inst.tree) continue;
        ++stats_.trees;
        // Simulation LOD (ADR-0165): far agents tick on their due frames with the summed delta.
        const gameplay::LodTick lod = gameplay::simulation_lod_tick(w.get<gameplay::SimulationLodComponent>(e), dt);
        if (!lod.due) {
            ++stats_.lod_skipped;
            continue;
        }
        inst.acc += lod.dt;
        const float interval = std::isfinite(c.tick_interval) ? std::max(c.tick_interval, 0.0f) : 0.0f;
        if (interval > 0 && inst.acc + 1e-6f < interval) continue;
        const float step = inst.acc;
        inst.acc = 0;
        im.run(inst, step);
        ++stats_.ticks;
    }
    // Instances whose component went away (or whose entity died) stop their running nodes.
    for (auto it = im.instances.begin(); it != im.instances.end();) {
        if (it->second.seen || it->second.override_tree) {
            if (!it->second.seen && it->second.override_tree && w.alive(it->first) && it->second.tree) {
                im.e = it->first;
                Instance& inst = it->second;
                ++stats_.trees;
                const gameplay::LodTick lod =
                    gameplay::simulation_lod_tick(w.get<gameplay::SimulationLodComponent>(it->first), dt);
                if (lod.due) {
                    inst.acc = 0;
                    im.run(inst, lod.dt);
                    ++stats_.ticks;
                } else {
                    ++stats_.lod_skipped;
                }
            }
            if (!w.alive(it->first)) {
                it = im.instances.erase(it);
                continue;
            }
            ++it;
            continue;
        }
        if (w.alive(it->first)) {
            im.e = it->first;
            im.abort_all(it->second);
        }
        it = im.instances.erase(it);
    }
    std::erase_if(im.blackboards, [&](const auto& kv) { return !w.alive(kv.first); });
    std::erase_if(im.last_query, [&](const auto& kv) { return !w.alive(kv.first) || !im.instances.contains(kv.first); });
    for (auto& [qe, sq] : im.script_query) sq.age += dt;
    std::erase_if(im.script_query, [&](const auto& kv) { return !w.alive(kv.first) || kv.second.age > kScriptQueryShown; });
    im.prune(scene);
    stats_.reservations = static_cast<std::uint32_t>(im.reservations.size());
    im.s = nullptr;
    im.nav_ensured = nullptr;
}

std::optional<TreeDebug> AiSystem::debug(Scene& scene, Entity e) const {
    const Impl& im = *impl_;
    if (im.scene != &scene) return std::nullopt;
    const auto it = im.instances.find(e);
    if (it == im.instances.end()) return std::nullopt;
    const Instance& inst = it->second;
    TreeDebug d;
    d.tree = inst.override_tree ? (inst.tree ? inst.tree->name() : std::string()) : inst.path;
    d.error = inst.error;
    d.ticks = inst.ticks;
    d.completions = inst.completions;
    d.last_root = inst.last_root;
    if (inst.tree) {
        const auto& nodes = inst.tree->nodes();
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const NodeState& st = inst.st[i];
            const bool active = st.visit == inst.tick_id && inst.tick_id != 0;
            d.nodes.push_back({nodes[i].type, label(nodes[i]), nodes[i].depth, active ? st.last : NodeStatus::Idle, active, st.score});
        }
    }
    return d;
}

void AiSystem::debug_lines(Scene& scene, std::vector<DebugLine>& out) const {
    const Impl& im = *impl_;
    constexpr math::Color kCone{1.0f, 0.85f, 0.2f, 1}, kSeen{1.0f, 0.2f, 0.15f, 1}, kLost{1.0f, 0.55f, 0.1f, 1},
        kHeard{0.3f, 0.7f, 1.0f, 1};
    scene.world().each<PerceptionComponent>([&](Entity e, PerceptionComponent& pc) {
        const math::Mat4 m = scene.world_matrix(e);
        const math::Vec3 eye = m.transform_point({}) + math::Vec3{0, pc.eye_height, 0};
        math::Vec3 f = m.transform_vector({0, 0, 1});
        const float yaw = std::atan2(f.x, f.z);
        const float half = math::radians(std::clamp(pc.fov, 0.0f, 360.0f) * 0.5f);
        const float r = std::max(pc.sight_range, 0.0f);
        constexpr int kSegments = 16;
        math::Vec3 prev{};
        for (int i = 0; i <= kSegments; ++i) {
            const float a = yaw - half + 2.0f * half * static_cast<float>(i) / kSegments;
            const math::Vec3 p = eye + math::Vec3{std::sin(a) * r, 0, std::cos(a) * r};
            if (i == 0 || (i == kSegments && half < std::numbers::pi_v<float>)) out.push_back({eye, p, kCone});
            if (i > 0) out.push_back({prev, p, kCone});
            prev = p;
        }
        if (im.scene != &scene) return;
        const auto it = im.perception.find(e);
        if (it == im.perception.end()) return;
        const PerceptionState& ps = it->second;
        if (!ps.target.is_null() && scene.world().alive(ps.target))
            out.push_back({eye, ps.visible ? scene.world_matrix(ps.target).transform_point({}) : ps.last_position,
                           ps.visible ? kSeen : kLost});
        if (ps.heard) out.push_back({eye, ps.noise_position, kHeard});
    });
    // Smart-object slots (ADR-2683): a ring per slot, green free, red reserved (joined to its
    // user), grey cooling down or disabled.
    constexpr math::Color kFree{0.3f, 0.9f, 0.4f, 1}, kTaken{1.0f, 0.3f, 0.25f, 1}, kIdle{0.5f, 0.5f, 0.5f, 1};
    scene.world().each<SmartObjectComponent>([&](Entity o, SmartObjectComponent&) {
        for (const SmartObjectSlot& slot : smart_object_slots(scene, o)) {
            const math::Color c = slot.state == SlotState::Free ? kFree : slot.state == SlotState::Reserved ? kTaken : kIdle;
            constexpr int kSegments = 8;
            constexpr float kRing = 0.25f;
            for (int i = 0; i < kSegments; ++i) {
                const float a0 = 2.0f * std::numbers::pi_v<float> * static_cast<float>(i) / kSegments;
                const float a1 = 2.0f * std::numbers::pi_v<float> * static_cast<float>(i + 1) / kSegments;
                out.push_back({slot.position + math::Vec3{std::sin(a0) * kRing, 0, std::cos(a0) * kRing},
                               slot.position + math::Vec3{std::sin(a1) * kRing, 0, std::cos(a1) * kRing}, c});
            }
            if (slot.state == SlotState::Reserved && scene.world().alive(slot.user))
                out.push_back({slot.position, scene.world_matrix(slot.user).transform_point({}), c});
        }
    });
    // The last environment query of each tree: small crosses for candidates (green passed, grey
    // rejected) and a tall marker joined to the entity for the best point.
    if (im.scene != &scene) return;
    constexpr math::Color kPass{0.3f, 0.9f, 0.4f, 1}, kReject{0.5f, 0.5f, 0.5f, 1}, kBest{0.2f, 1.0f, 0.3f, 1};
    const auto cross = [&](math::Vec3 p, float r, math::Color c) {
        out.push_back({p - math::Vec3{r, 0, 0}, p + math::Vec3{r, 0, 0}, c});
        out.push_back({p - math::Vec3{0, 0, r}, p + math::Vec3{0, 0, r}, c});
    };
    const auto draw = [&](Entity e, const QueryResult& r, math::Color pass, math::Color best_color) {
        if (!scene.world().alive(e)) return;
        for (const math::Vec3& p : r.rejected) cross(p, 0.12f, kReject);
        for (std::size_t i = 1; i < r.items.size(); ++i) cross(r.items[i].position, 0.18f, pass);
        if (r.items.empty()) return;
        const math::Vec3 best = r.items.front().position;
        cross(best, 0.35f, best_color);
        out.push_back({best, best + math::Vec3{0, 1.5f, 0}, best_color});
        out.push_back({scene.world_matrix(e).transform_point({}), best, best_color});
    };
    for (const auto& [e, r] : im.last_query) draw(e, r, kPass, kBest);
    // Queries from scripts (ADR-1168) in violet, for kScriptQueryShown seconds after they ran.
    constexpr math::Color kScriptPass{0.75f, 0.45f, 1.0f, 1}, kScriptBest{0.85f, 0.35f, 1.0f, 1};
    for (const auto& [e, sq] : im.script_query) draw(e, sq.result, kScriptPass, kScriptBest);
}

// ---- registration and binding ---------------------------------------------------------------------

TreeLoader directory_loader(std::filesystem::path assets_root) {
    return [root = std::move(assets_root)](std::string_view path) -> Result<std::string> {
        auto clean = fs::sanitize_relative(path);
        if (!clean) return std::move(clean).error();
        return fs::read_text(root / *clean, 16u * 1024u * 1024u);
    };
}

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<BehaviorTreeComponent>("BehaviorTree", "AI")
            .field(&BehaviorTreeComponent::tree, "tree", {.tooltip = "Behaviour tree asset (.vbt) relative to the assets folder", .hint = "behavior_tree"})
            .field(&BehaviorTreeComponent::tick_interval, "tick_interval", {.min = 0, .max = 10, .speed = 0.01f, .tooltip = "Seconds between ticks (0 = every frame)"})
            .field(&BehaviorTreeComponent::enabled, "enabled")
            .commit();
        scene::Schema<PerceptionComponent>("Perception", "AI")
            .field(&PerceptionComponent::sight_range, "sight_range", {.min = 0, .max = 1000, .speed = 0.1f, .tooltip = "m"})
            .field(&PerceptionComponent::fov, "fov", {.min = 0, .max = 360, .speed = 0.5f, .tooltip = "Full sight cone angle around +Z", .hint = "degrees"})
            .field(&PerceptionComponent::eye_height, "eye_height", {.min = -100, .max = 100, .speed = 0.01f})
            .field(&PerceptionComponent::hearing_range, "hearing_range", {.min = 0, .max = 1000, .speed = 0.1f, .tooltip = "m (0 = deaf)"})
            .field(&PerceptionComponent::memory, "memory", {.min = 0, .max = 600, .speed = 0.05f, .tooltip = "Seconds a lost target or a noise is remembered"})
            .field(&PerceptionComponent::target_mask, "target_mask", {.tooltip = "Perceptible teams that are noticed", .hint = "bitmask16"})
            .field(&PerceptionComponent::occlusion_mask, "occlusion_mask", {.tooltip = "Collider layers that block sight", .hint = "physics_layers"})
            .field(&PerceptionComponent::line_of_sight, "line_of_sight", {.tooltip = "Physics ray must reach the target"})
            .field(&PerceptionComponent::target_key, "target_key", {.tooltip = "Blackboard key for the current target"})
            .commit();
        scene::Schema<PerceptibleComponent>("Perceptible", "AI")
            .field(&PerceptibleComponent::team, "team", {.tooltip = "Team bits matched against Perception target_mask", .hint = "bitmask16"})
            .field(&PerceptibleComponent::height, "height", {.min = -100, .max = 100, .speed = 0.01f, .tooltip = "Aim point above the origin"})
            .field(&PerceptibleComponent::enabled, "enabled")
            .commit();
        scene::Schema<SmartObjectComponent>("SmartObject", "AI")
            .field(&SmartObjectComponent::activity, "activity", {.tooltip = "What agents use it for (reserve_object activity, e.g. sit, cover)"})
            .field(&SmartObjectComponent::slots, "slots", {.speed = 0.05f, .tooltip = "One user's spot each, in entity space (none: one slot at the origin)"})
            .field(&SmartObjectComponent::cooldown, "cooldown", {.min = 0, .max = 600, .speed = 0.05f, .tooltip = "Seconds a released slot stays unavailable"})
            .field(&SmartObjectComponent::reservation_time, "reservation_time", {.min = 0, .max = 3600, .speed = 0.1f, .tooltip = "Seconds a reservation lasts (0 = until released)"})
            .field(&SmartObjectComponent::enabled, "enabled", {.tooltip = "Disabling frees every slot"})
            .commit();
    });
}

namespace {
struct Binding {
    AiSystem* ai{nullptr};
};
} // namespace

void bind(Scene& scene, AiSystem* ai) {
    if (auto* b = scene.world().resource<Binding>()) b->ai = ai;
    else scene.world().set_resource<Binding>().ai = ai;
}

AiSystem* ai_of(Scene& scene) {
    const auto* b = scene.world().resource<Binding>();
    return b ? b->ai : nullptr;
}

void add_ai_systems(gameplay::Simulation& sim, AiSystem& ai) {
    register_components();
    AiSystem* a = &ai;
    sim.add_system("ai.bind", gameplay::Phase::PreUpdate, [a](Scene& scene, const gameplay::FrameTime&) {
        if (ai_of(scene) != a) bind(scene, a);
    });
    // Perception is a parallel system (ADR-2618): it reads Transforms, the Perception and
    // Perceptible components and physics rays, and writes only the system's own perception state
    // and blackboards. With animation installed it sits between "animation.begin" and
    // "animation.update", so it shares a batch with "animation.evaluate".
    gameplay::SystemOptions perceive;
    perceive.parallel = true;
    perceive.reads = {"Transform", "Hierarchy", "PerceptionComponent", "PerceptibleComponent", "physics"};
    perceive.writes = {"ai"};
    if (sim.find("animation.update") && sim.find("animation.begin")) {
        perceive.after = {"animation.begin"};
        perceive.before = {"animation.update"};
    }
    sim.add_system(
        "ai.perceive", gameplay::Phase::Update,
        [a](Scene& scene, const gameplay::FrameTime& t) {
            if (ai_of(scene) != a) return; // bound by ai.bind in PreUpdate; trees bind late otherwise
            a->update_perception(scene, t.dt);
        },
        perceive);
    // Behaviour trees run alone: their leaves move agents, set navigation goals and call Luau tasks.
    gameplay::SystemOptions trees;
    trees.after = {"ai.perceive"};
    sim.add_system(
        "ai.update", gameplay::Phase::Update,
        [a](Scene& scene, const gameplay::FrameTime& t) {
            if (ai_of(scene) != a) bind(scene, a);
            a->update_trees(scene, t.dt);
        },
        trees);
}

} // namespace gamut::ai
