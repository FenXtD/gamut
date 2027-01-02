// SPDX-License-Identifier: Apache-2.0
// Internal to engine/script: the ScriptHost implementation state and the helpers the binding
// translation units share. Not installed; include only from engine/script/src.
#pragma once
#include "gamut/core/log.hpp"
#include "gamut/animation/animation.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/ai/ai.hpp"
#include "gamut/sequencer/sequencer.hpp"
#include "gamut/navigation/navigation.hpp"
#include "gamut/net/net.hpp"
#include "gamut/particles/particles.hpp"
#include "gamut/script/script.hpp"
#include "gamut/script/behaviours.hpp"
#include "gamut/graph/graph.hpp"

#include "gamut/core/fs.hpp"
#include "gamut/core/hash.hpp"
#include "gamut/core/log.hpp"
#include "gamut/core/profiler.hpp"
#include <unordered_set>
#include "gamut/gameplay/capture.hpp"
#include "gamut/gameplay/curve.hpp"
#include "gamut/gameplay/data_table.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/audio/audio.hpp"
#include "gamut/physics/physics.hpp"
#include "gamut/terrain/terrain.hpp"
#include "gamut/tilemap/tilemap.hpp"
#include "gamut/world/world.hpp"
#include "gamut/traffic/traffic.hpp"

#include <lua.h>
#include <luacode.h>
#include <lualib.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <optional>
#include <unordered_map>

namespace gamut::script {


using json::Value;
using scene::Entity;
namespace sfs = std::filesystem;
using graph::annotate_graph_error;
using graph::compile_graph;
using graph::CompiledGraph;
using graph::GraphCompileOptions;
using graph::parse_graph;
using graph::ScriptGraph;

namespace detail {

constexpr int kEntityTag = 1;
constexpr int kMaxConvertDepth = 32;
// Lua -> JSON conversion budget (ADR-1940). A converted value costs up to about 100 bytes (the
// Value, its shared array or object and the parent's slot), so 4M values stay near 400 MiB at
// worst; both limits are below json::parse's defaults, so whatever converts also reads back.
constexpr std::size_t kMaxConvertValues = 4u << 20;
constexpr std::size_t kMaxConvertStringBytes = 64u << 20;
static_assert(kMaxConvertValues <= json::ParseLimits{}.max_values);
constexpr std::size_t kMaxRecentErrors = 32;
constexpr std::uint64_t kMaxScriptBytes = 4ull << 20;

struct EntityRef {
    std::uint32_t index;
    std::uint32_t generation;
};

inline double now_seconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// CPU time of the calling thread in seconds (steady-clock time where the OS has no thread clock).
// About 10x the cost of now_seconds(); CallBudget reads it only for calls that run long.
double thread_cpu_seconds();

// The time budget of one top-level script call (HostOptions::call_budget_seconds). It charges
// the CPU time the script itself uses: time the thread is descheduled (a loaded CI runner, a
// throttled phone) and engine work inside pauses (asset loads on first use, bridge waits,
// debugger stops) are not charged, so a busy machine cannot kill a healthy script.
//
// Cost: the hot path compares the steady clock only. Wall time since the call began bounds the
// CPU time it used, so the thread clock is read once when a call passes 1/8 of its budget and
// again only while its wall time is over the limit. Preemption before that first read is charged
// up to 1/8 of the budget.
struct CallBudget {
    double limit{0};       // seconds; 0 = not armed
    double start{0};       // steady clock at arm()
    double wall_credit{0}; // pause time excluded so far (steady clock)
    double cpu_ref{-1};    // thread CPU clock at the first long-call check; < 0 = not read yet
    double pre_charge{0};  // seconds charged before cpu_ref
    double cpu_credit{0};  // thread CPU time inside pauses after cpu_ref
    // Set when the budget ran out. Sticky until the outermost call ends, so a script's own pcall
    // cannot catch the timeout and carry on: every later interrupt raises again.
    bool tripped{false};

    [[nodiscard]] bool armed() const noexcept { return limit > 0; }
    void arm(double seconds) noexcept { *this = CallBudget{seconds > 0 ? seconds : 0, now_seconds()}; }
    // Called from the interrupt callback; true when the call has used up its budget.
    [[nodiscard]] bool expired() noexcept {
        if (!armed()) return false;
        if (tripped) return true;
        const double elapsed = now_seconds() - start - wall_credit;
        const double first_read = limit * 0.125;
        if (cpu_ref < 0) {
            if (elapsed <= first_read) return false;
            cpu_ref = thread_cpu_seconds();
            pre_charge = std::min(elapsed, first_read);
            return false;
        }
        if (elapsed <= limit) return false; // CPU used <= wall time elapsed
        return pre_charge + (thread_cpu_seconds() - cpu_ref - cpu_credit) > limit;
    }
    // Excludes a pause that took `wall` seconds of steady clock and `cpu` seconds of this
    // thread's CPU time (pass the CPU only when cpu_ref was set when the pause began).
    void credit(double wall, double cpu) noexcept {
        if (!armed()) return;
        wall_credit += wall;
        if (cpu_ref >= 0) cpu_credit += cpu;
    }
};

// Scope whose time is not charged to the running call's budget (see CallBudget).
class BudgetPauseScope {
public:
    explicit BudgetPauseScope(CallBudget& b)
        : budget_(b), wall0_(now_seconds()), cpu_(b.cpu_ref >= 0), cpu0_(cpu_ ? thread_cpu_seconds() : 0) {}
    ~BudgetPauseScope() { budget_.credit(now_seconds() - wall0_, cpu_ ? thread_cpu_seconds() - cpu0_ : 0); }
    [[nodiscard]] double elapsed() const { return now_seconds() - wall0_; }
    BudgetPauseScope(const BudgetPauseScope&) = delete;
    BudgetPauseScope& operator=(const BudgetPauseScope&) = delete;

private:
    CallBudget& budget_;
    double wall0_;
    bool cpu_; // the budget had read the CPU clock when the pause began
    double cpu0_;
};

} // namespace detail

using namespace detail;  // internal header: the binding TUs use detail:: names unqualified

// ---------------------------------------------------------------------------------------------

struct ScriptHost::Impl {
    struct Module {
        std::string path;
        int ref{LUA_NOREF};
        sfs::file_time_type mtime{};
        std::uint64_t version{0};
        bool ok{false};
        int chunk{LUA_NOREF}; // the compiled main function (breakpoints are set through it)
        int lines{0};         // source lines
    };
    struct Instance {
        int ref{LUA_NOREF};
        std::string path;
        bool started{false};
        bool faulted{false};
    };

    HostOptions options;
    lua_State* L{nullptr};
    // Globals present after luaL_openlibs and before open_gamut_libs: the standard Luau
    // libraries, which are not part of the versioned script API (api.hpp).
    std::vector<std::string> builtin_globals;
    std::size_t heap{0};
    CallBudget budget; // of the running top-level call
    std::uint32_t interrupt_counter{0};
    std::unordered_map<std::string, Module> modules;
    std::unordered_map<std::uint64_t, Instance> instances;
    // World cell events already handed to scripts (dispatch_world_events).
    const void* world_events_streamer{nullptr};
    std::uint64_t world_events_delivered{0};
    std::vector<std::string> recent_errors;
    std::unordered_map<std::string, PrefabSource> prefabs;

    // Source debugger state (ADR-0099; debugger.cpp).
    struct DebugBreakpoint {
        SourceBreakpoint request;
        int line{0};
        bool verified{false};
        std::string message;
        std::uint64_t hits{0};
    };
    struct Debugger {
        DebugHandler handler;
        DebugOutput output;
        std::unordered_map<std::string, std::vector<DebugBreakpoint>> breakpoints;
        bool break_on_error{false};
        std::atomic<bool> pause{false};
        // Stepping: the action, the thread, stack depth and line it started from (line -1: stop
        // at the next line anywhere).
        StepAction step{StepAction::Continue};
        lua_State* step_thread{nullptr};
        int step_depth{0};
        int step_line{0};
        bool singlestep{false}; // the running top-level call executes in single-step mode
        bool flooded{false};    // every line of every module has a breakpoint (step from a breakpoint)
        bool in_handler{false};
        int call_depth{0};
        lua_State* lines_thread{nullptr};
        std::vector<std::pair<int, int>> lines; // (proto id, line) per stack depth (single step)
        DebugStats stats;
    };
    Debugger dbg;
    // Asset paths resolved by the rendering API, both ways (material() reports the path).
    std::unordered_map<std::string, Uuid> asset_uuids;
    std::unordered_map<Uuid, std::string, UuidHash> asset_paths;
    HostStats counters;
    double next_watch{0};

    // Saves: created on first use when options.save_directory is set.
    std::unique_ptr<gameplay::SaveStore> save_store;
    std::unordered_map<std::uint32_t, int> migration_refs; // from-version -> Luau function ref
    std::optional<Value> pending_restore;                  // checkpoint applied after update
    std::unordered_map<std::string, Value> pending_states; // entity id -> load_state() argument
    // Scene transitions: the running scene's path, the params it was loaded with and a
    // validated transition applied at the end of the update.
    struct SceneRequest {
        std::string path;
        Value doc;
        Value params;
    };
    std::string current_scene;
    Value scene_params;
    std::optional<SceneRequest> pending_scene;
    // Behaviours (ADR-0120; behaviours.cpp): the scene as it was when play (or the last scene
    // load) started, used by RestartScene and game over, and a deterministic random stream.
    struct Behaviours {
        Value start_doc;
        bool has_start{false};
        std::uint64_t rng{0x9E3779B97F4A7C15ull};
        std::unordered_map<std::uint64_t, bool> warned; // entity bits -> reported a problem
        // Game Rules values handed from one level to the next (carry_over), and the values the
        // current level started with (what game over restarts with, lives refilled).
        struct Carry {
            float score{0};
            std::uint32_t lives_left{0}; // 0 = refill to the level's lives
            float elapsed{0};
        };
        std::optional<Carry> carry, entry;
        // The Trigger message on screen: its text, seconds left and, for "while touching"
        // messages, the trigger that keeps it up.
        std::string message;
        float message_left{0};
        Uuid message_owner;
        bool message_shown{false};
        // Conversations (ADR-0351): one runner per Conversation object, the one on screen, and
        // the variables every conversation in the scene shares.
        struct Talk {
            std::shared_ptr<gameplay::DialogueRunner> runner;
            std::string source;        // text the runner was compiled from (recompiled on change)
            std::string error;         // compile error, reported once
            Entity player;
            float shown{0};            // characters typed out so far
            float held{0};             // seconds the fully typed line has been shown (auto_advance)
            float voice_left{0};       // seconds of the line's #voice clip still to play (ADR-1615)
            int selected{0};           // highlighted choice
            int first_choice{0};       // first choice in the box's slots when they scroll (ADR-1609)
            float prev_move{0};        // move_y last frame, for one step per push
            Entity speaker;            // speaking object (lip sync, expression)
            std::uint32_t line_serial{0};
            // Eyes targets the participants had before the conversation turned them (ADR-0362).
            std::vector<std::pair<Entity, Uuid>> gaze_saved;
            std::vector<std::pair<Entity, std::string>> emotion_saved; // Expression emotions to restore
            bool forced{false};        // started by entity:talk(): walking away does not end it
        };
        std::unordered_map<Entity, Talk, ecs::EntityHash> talks;
        Entity talking;
        Entity locked_player; // its input is withheld while the conversation runs (lock_player)
        std::map<std::string, json::Value, std::less<>> dialogue_vars;
        // #voice= clips analysed for lip sync, by path (null: unreadable, warned once).
        std::unordered_map<std::string, std::shared_ptr<const animation::VoiceEnvelope>> voices;
        bool dialogue_shown{false};
        bool bodies_fitted{false}; // a BodyShape has sized a character capsule (ADR-1382)
        bool ragdolls_fitted{false}; // a BodyShape has sized ragdoll bones (ADR-1601)
        Entity dialogue_custom; // the authored box on screen, if any (ADR-1377)
        // Interactable (ADR-1339): the Interactable each player would use now.
        std::unordered_map<Entity, Entity, ecs::EntityHash> interact_focus;
    bool start_pending{false};
    // The behaviours paused the game themselves (title screen, GameRules pause action). Only
    // that pause is undone when the rules stop allowing it; a script's game.set_paused is left
    // alone (ADR-2412).
    bool owns_pause{false};
    std::optional<float> best_score; // read from the save folder once
    bool title_shown{false};
    } behaviours;
    lua_State* active{nullptr};                            // thread running save.read (migrations)

    // Helper processes opened with bridge.open (kept across scene transitions, closed with the host).
    struct Bridge {
        std::string name;
        std::unique_ptr<process::ChildProcess> child;
        std::vector<Value> inbox; // messages read while waiting for a request's reply
        std::uint64_t next_id{1};
        std::uint64_t requests{0};
        double wait_seconds{0};
    };
    std::unordered_map<int, Bridge> bridges;
    int next_bridge{1};
    // The AI system whose unregistered action leaves run script methods (see run_script_task).
    ai::AiSystem* bound_ai{nullptr};

    // String tables behind `loc` and keyed UiText: read on first use, kept across scene loads
    // so loc.set_locale lasts for the session.
    std::shared_ptr<gameui::Localization> localization;
    // Data tables behind `data.*` (ADR-1153), by assets-relative path; read again when the
    // file's modification time changes, so edits show up while the game runs.
    struct DataTableEntry {
        std::filesystem::file_time_type mtime{};
        std::shared_ptr<const gameplay::DataTable> table;
        std::uint64_t checked{0}; // asset_epoch when the file was last looked at (ADR-1203)
        // Each row built once as a Luau table in the registry (LUA_NOREF until first read);
        // data.* hands out copies (ADR-1460). Released when the table is read again.
        std::vector<int> row_refs;
    };
    std::unordered_map<std::string, DataTableEntry> data_tables;
    // Curve assets behind `curve.*` (ADR-1158), cached the same way.
    struct CurveEntry {
        std::filesystem::file_time_type mtime{};
        std::shared_ptr<const gameplay::Curve> curve;
        std::uint64_t checked{0};
    };
    std::unordered_map<std::string, CurveEntry> curves;
    // Data tables and curves look at their file at most once per epoch (ADR-1203): update() and
    // eval() start a new one, so a loop sampling a curve every call does not stat the file each time.
    std::uint64_t asset_epoch{1};
    gameui::Localization& loc() {
        if (!localization) {
            localization = options.assets_root.empty()
                               ? std::make_shared<gameui::Localization>(options.default_locale)
                               : gameui::Localization::load(options.assets_root, options.default_locale);
            for (const auto& e : localization->errors()) GAMUT_LOG_WARN("script", "{}", e);
            if (options.start_locale == gameui::kPseudoLocale && !localization->add_pseudo_locale())
                GAMUT_LOG_WARN("script", "pseudo-localization: the project has no string tables to translate");
            if (!options.start_locale.empty() && localization->locale() != options.start_locale &&
                !localization->set_locale(options.start_locale))
                GAMUT_LOG_WARN("script", "locale '{}' has no string table (assets/localization/{}.vstrings); using '{}'",
                                options.start_locale, options.start_locale, localization->locale());
        }
        return *localization;
    }

    gameplay::SaveStore* store() {
        if (!save_store && !options.save_directory.empty())
            save_store = std::make_unique<gameplay::SaveStore>(options.save_directory, options.save_version);
        return save_store.get();
    }

    // Context of the current call.
    scene::Scene* scene{nullptr};
    gameplay::FrameTime time{};
    float fixed_dt{1.0f / 60.0f};
    const gameplay::InputSource* input{nullptr};
    const gameplay::InputSource* default_input{nullptr};
    Entity current; // entity whose script is running (events.emit sender)
    std::uint64_t events_seen{0}; // last gameplay event delivered to on_event

    // Selects the input `e`'s script reads: multiplayer sessions route remote players' inputs to
    // the entities they own (and give proxies no input at all).
    void route(Entity e) {
        current = e;
        input = default_input;
        if (!scene) return;
        if (const auto* r = scene->world().resource<gameplay::InputRouting>(); r && r->route)
            input = r->route(e, default_input);
        if (e == behaviours.locked_player && !e.is_null() && !unlocked_read) input = nullptr; // in a conversation
    }
    bool unlocked_read{false}; // route() ignores locked_player (the dialogue box reading its keys)

    // Scene resources that point at this host (capture probes) check it is still alive.
    std::shared_ptr<char> alive = std::make_shared<char>();

    // Profiler counters and zone names this host's scripts created (ADR-0602); the counters are
    // removed when the host goes, so a stopped Play session leaves none behind.
    std::unordered_set<std::string> profiler_counters;
    std::unordered_set<std::string> profiler_zones;

    ~Impl() {
        if (L) lua_close(L);
        for (const std::string& c : profiler_counters) profiler::counter_remove(c);
    }

    // Compiled visual script graphs by module path (runtime errors name the failing node).
    struct GraphModule {
        ScriptGraph graph;
        CompiledGraph compiled;
    };
    std::unordered_map<std::string, GraphModule> graphs;
    // Visual script debugging (HostOptions::trace_graphs): node run counts and the last error.
    std::unordered_map<std::string, std::unordered_map<std::uint32_t, std::uint64_t>> graph_hits;
    std::unordered_map<std::string, GraphRuntimeError> graph_errors;

    void report(std::string message) {
        if (message.find(".vgraph:") != std::string::npos)
            for (const auto& [path, gm] : graphs)
                if (message.find(path + ":") != std::string::npos) {
                    message = annotate_graph_error(message, gm.compiled, gm.graph);
                    GraphRuntimeError& ge = graph_errors[path];
                    ge.node = 0;
                    if (const auto at = message.rfind("[node "); at != std::string::npos)
                        ge.node = static_cast<std::uint32_t>(std::strtoul(message.c_str() + at + 6, nullptr, 10));
                    ge.message = message;
                    ge.serial = counters.errors + 1;
                    break;
                }
        ++counters.errors;
        GAMUT_LOG_ERROR("script", "{}", message);
        if (recent_errors.size() >= kMaxRecentErrors) recent_errors.erase(recent_errors.begin());
        recent_errors.push_back(std::move(message));
    }

    // Protected call with the time budget armed. On error the message is reported and popped.
    // Nested calls (a script's save.checkpoint calling other scripts' save_state) share the
    // outer call's budget.
    // Names a protected call in error reports. "path:method" labels keep their two parts and are
    // only joined when the call fails: formatting them for every call was a sixth of the cost of
    // a per-entity update (ADR-1103).
    struct CallLabel {
        std::string_view head, method;
        bool joined{false};
        CallLabel(std::string_view s) : head(s) {}
        CallLabel(const std::string& s) : head(s) {}
        CallLabel(const char* s) : head(s) {}
        CallLabel(std::string_view path, std::string_view fn) : head(path), method(fn), joined(true) {}
        [[nodiscard]] std::string str() const { return joined ? std::format("{}:{}", head, method) : std::string(head); }
    };
    bool pcall(int nargs, int nresults, CallLabel what) { return pcall_on(L, nargs, nresults, what); }
    bool pcall_on(lua_State* T, int nargs, int nresults, CallLabel what) {
        const CallBudget outer = budget;
        if (!outer.armed()) {
            budget.arm(options.call_budget_seconds);
            interrupt_counter = 0;
        }
        const bool top = dbg.call_depth == 0;
        int errfunc = 0;
        if (options.debugger) {
            if (top) debug_begin_call(T);
            if (dbg.break_on_error && dbg.handler) { // stop with the failing frames still on the stack
                lua_pushcfunction(T, &debug_error_handler, "debug_error_handler");
                lua_insert(T, -(nargs + 2));
                errfunc = lua_gettop(T) - nargs - 1;
            }
        }
        ++dbg.call_depth;
        const int st = lua_pcall(T, nargs, nresults, errfunc);
        --dbg.call_depth;
        if (errfunc) lua_remove(T, errfunc);
        if (options.debugger && top) debug_end_call(T);
        if (!outer.armed()) budget = CallBudget{}; // nested calls keep sharing (and crediting) the outer budget
        ++counters.calls;
        if (st == LUA_OK) return true;
        const char* msg = lua_tostring(T, -1);
        report(std::format("{}: {}", what.str(), msg ? msg : "unknown error"));
        lua_pop(T, 1);
        return false;
    }

    // Source debugger (debugger.cpp).
    void debug_begin_call(lua_State* T);
    void debug_end_call(lua_State* T);
    // Resolves and installs the breakpoints of a freshly compiled module (`chunk` is a ref).
    void debug_module_loaded(const std::string& path, int chunk, int lines);
    static int debug_error_handler(lua_State* L);

    std::string chunk_name(std::string_view path) const { return "@" + std::string(path); }

    // Compiles `source` and leaves the loaded function on L's stack inside a fresh sandboxed
    // thread (also left on the stack below the function). Returns false with an error message.
    bool load_chunk(std::string_view source, const std::string& name, std::string& error) {
        lua_CompileOptions opts{};
        opts.optimizationLevel = 1;
        opts.debugLevel = options.debugger ? 2 : 1; // 2: local names for the debugger
        std::size_t size = 0;
        char* bytecode = luau_compile(source.data(), source.size(), &opts, &size);
        if (!bytecode) {
            error = "compiler out of memory";
            return false;
        }
        lua_State* T = lua_newthread(L);
        luaL_sandboxthread(T);
        const int st = luau_load(T, name.c_str(), bytecode, size, 0);
        std::free(bytecode);
        if (st != 0) {
            const char* msg = lua_tostring(T, -1);
            error = msg ? msg : "load failed";
            lua_pop(L, 1); // thread
            return false;
        }
        lua_xmove(T, L, 1); // function now on top of L, thread below it
        return true;
    }

    std::vector<std::string> loading; // modules being loaded (require cycles)

    Module* module(std::string_view path) {
        auto it = modules.find(std::string(path));
        if (it != modules.end()) return it->second.ok ? &it->second : nullptr;
        if (std::find(loading.begin(), loading.end(), path) != loading.end()) return nullptr;
        loading.emplace_back(path);
        struct Pop {
            std::vector<std::string>& v;
            ~Pop() { v.pop_back(); }
        } pop{loading};
        Module m;
        m.path = std::string(path);
        load_module(m);
        auto [pos, _] = modules.emplace(m.path, std::move(m));
        counters.modules = modules.size();
        return pos->second.ok ? &pos->second : nullptr;
    }

    // (Re)loads a module file. On success replaces m.ref; on failure keeps the previous ref.
    // Source of a module: a virtual module (ADR-0850) or `<assets_root>/<path>`.
    Result<std::string> module_text(Module& m) {
        if (const auto v = options.virtual_modules.find(m.path); v != options.virtual_modules.end()) return v->second;
        auto file = fs::resolve_under(options.assets_root, m.path);
        if (!file) return std::move(file).error();
        std::error_code ec;
        m.mtime = sfs::last_write_time(*file, ec);
        return fs::read_text(*file, kMaxScriptBytes);
    }

    bool load_module(Module& m) {
        auto text = module_text(m);
        if (!text) {
            report(std::format("{}: {}", m.path, text.error().message));
            return false;
        }
        if (m.path.ends_with(".vgraph")) { // visual script: compile the graph to Luau (ADR-0058)
            auto graph = parse_graph(*text);
            if (!graph) {
                report(std::format("{}: {}", m.path, graph.error().message));
                return false;
            }
            GraphCompileOptions gopt;
            gopt.source_name = m.path;
            gopt.trace = options.trace_graphs;
            CompiledGraph compiled = compile_graph(*graph, gopt);
            if (!compiled.ok()) {
                report(std::format("{}: {}", m.path, compiled.error_text()));
                return false;
            }
            *text = compiled.source;
            graphs[m.path] = {std::move(*graph), std::move(compiled)};
            graph_errors.erase(m.path);
        }
        std::string error;
        const int top = lua_gettop(L);
        if (!load_chunk(*text, chunk_name(m.path), error)) {
            report(error);
            lua_settop(L, top);
            return false;
        }
        const int chunk = (lua_pushvalue(L, -1), lua_ref(L, -1));
        lua_pop(L, 1);
        if (options.debugger) debug_module_loaded(m.path, chunk, 1 + static_cast<int>(std::count(text->begin(), text->end(), '\n')));
        if (!pcall(0, 1, m.path)) {
            lua_unref(L, chunk);
            lua_settop(L, top);
            return false;
        }
        if (m.chunk != LUA_NOREF) lua_unref(L, m.chunk);
        m.chunk = chunk;
        m.lines = 1 + static_cast<int>(std::count(text->begin(), text->end(), '\n'));
        if (!lua_istable(L, -1)) {
            report(std::format("{}: a script must return a table (got {})", m.path, luaL_typename(L, -1)));
            lua_settop(L, top);
            return false;
        }
        lua_pushvalue(L, -1);
        lua_setfield(L, -2, "__index"); // instances use the module as metatable
        if (m.ref != LUA_NOREF) lua_unref(L, m.ref);
        m.ref = lua_ref(L, -1);
        m.ok = true;
        ++m.version;
        lua_settop(L, top);
        return true;
    }

    void drop(Instance& in) {
        if (in.ref != LUA_NOREF) lua_unref(L, in.ref);
        in.ref = LUA_NOREF;
    }

    // Calls instance method `fn(self, ...)` if defined; `push` pushes extra arguments and returns
    // how many it pushed.
    template <typename Push>
    bool call_with(Instance& in, const char* fn, Push&& push) {
        lua_getref(L, in.ref);
        lua_getfield(L, -1, fn);
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 2);
            return true;
        }
        lua_pushvalue(L, -2);
        const int nargs = 1 + push();
        const bool ok = pcall(nargs, 0, CallLabel(in.path, fn));
        lua_pop(L, 1); // instance
        if (!ok) {
            in.faulted = true;
            GAMUT_LOG_WARN("script", "{} disabled until it is reloaded", in.path);
        }
        return ok;
    }

    // Calls instance method `fn` if the module defines it.
    bool call(Instance& in, const char* fn, const float* dt) {
        lua_getref(L, in.ref);
        lua_getfield(L, -1, fn);
        if (!lua_isfunction(L, -1)) {
            lua_pop(L, 2);
            return true;
        }
        lua_pushvalue(L, -2);
        int nargs = 1;
        if (dt) {
            lua_pushnumber(L, *dt);
            ++nargs;
        }
        const bool ok = pcall(nargs, 0, CallLabel(in.path, fn));
        lua_pop(L, 1); // instance
        if (!ok) {
            in.faulted = true;
            GAMUT_LOG_WARN("script", "{} disabled until it is reloaded", in.path);
        }
        return ok;
    }
};

namespace detail {


// ---- bridges: helper processes speaking JSON lines ------------------------------------------------

constexpr int kBridgeTag = 2;

// script_lua.cpp
ScriptHost::Impl& host_of(lua_State* L);

// Time spent inside a native call that loads assets on first use (a character model's morph and
// clip data) is not charged to the script's time budget: the load is a one-off engine cost, not
// script work, and charging it kills the calling script on slow machines.
struct AssetLoadPause {
    const char* what;
    BudgetPauseScope pause;
    AssetLoadPause(lua_State* L, const char* name) : what(name), pause(host_of(L).budget) {}
    ~AssetLoadPause() {
        const double spent = pause.elapsed();
        if (spent > 0.05) GAMUT_LOG_INFO("script", "entity:{}() spent {:.0f} ms resolving assets (not charged to the script budget)", what, spent * 1000.0);
    }
    AssetLoadPause(const AssetLoadPause&) = delete;
    AssetLoadPause& operator=(const AssetLoadPause&) = delete;
};
scene::Scene& scene_of(lua_State* L);
void* lua_alloc(void* ud, void* ptr, std::size_t osize, std::size_t nsize);
void interrupt(lua_State* L, int gc);
// Pushes a native function for scripts (wrapped with a timer when GAMUT_SCRIPT_SLOW_CALLS is set).
void push_native(lua_State* L, lua_CFunction fn, const char* name);
void push_json(lua_State* L, const Value& v, int depth = 0, bool refs = false);
// Raises a Lua error (only from inside a protected call) when the value is nested too deeply or
// exceeds the conversion budget; try_to_json returns that error instead (C++ callers outside
// pcall, such as ScriptHost::eval).
Value to_json(lua_State* L, int idx, int depth = 0, bool refs = false);
Result<Value> try_to_json(lua_State* L, int idx, bool refs = false);
void push_entity(lua_State* L, Entity e);
Entity opt_entity(lua_State* L, int idx);
Entity check_entity(lua_State* L, int idx);
Entity check_live(lua_State* L, int idx, scene::Scene& s);
math::Vec3 check_vec3(lua_State* L, int idx);
// Luau numbers as 32-bit values (ADR-1432). luaL_checkinteger converts through int, so a
// number past 2^31 (any bit32 result with the top bit, such as bit32.bnot(mask)) was an
// undefined cast that gave 0x80000000 on x86. These reject NaN and infinity.
// A bit pattern taken modulo 2^32, the way bit32 reads it: -1 is every bit.
std::uint32_t check_bits32(lua_State* L, int idx);
std::uint32_t opt_bits32(lua_State* L, int idx, std::uint32_t def);
// A whole number in [lo, hi]; anything else is an argument error.
double check_whole(lua_State* L, int idx, double lo, double hi);
void push_vec3(lua_State* L, math::Vec3 v);
math::Quat from_euler_degrees(math::Vec3 d);
math::Vec3 euler_degrees(math::Quat q);
const scene::ComponentSerializer* check_serializer(lua_State* L, int idx);
int entity_get(lua_State* L);
int entity_set(lua_State* L);
int entity_has(lua_State* L);
int entity_remove(lua_State* L);
int entity_destroy(lua_State* L);
int entity_find_child(lua_State* L);
int entity_find_descendant(lua_State* L);
int entity_attach(lua_State* L);
int entity_make_ik_rig(lua_State* L);   // ADR-1344
int entity_remove_ik_rig(lua_State* L); // ADR-1344
int entity_children(lua_State* L);
int entity_set_parent(lua_State* L);
int entity_translate(lua_State* L);
int entity_rotate(lua_State* L);
int entity_look_at(lua_State* L);
// Methods the engine calls on script instances when a script defines them. Part of the
// versioned script API (api.hpp); keep in sync with the call sites in script.cpp/bind_save.cpp.
inline constexpr const char* kScriptCallbacks[] = {
    "start",          "update",          "fixed_update",       "reload",
    "on_collision_enter", "on_collision_exit", "on_trigger_enter", "on_trigger_exit",
    "on_click",       "on_event",        "on_sequence_event",  "on_net_message",
    "save_state",     "load_state",      "on_task_abort",      "on_value_changed",
    "on_submit",      "on_cell_loaded",  "on_cell_unloaded",   "on_interact",
    "on_link_clicked", "on_paused_update",
};

// Entity members that are not methods ("valid" first); writable ones accept assignment.
struct EntityProperty {
    const char* name;
    bool writable;
};
[[nodiscard]] std::vector<EntityProperty> entity_properties();
int entity_index(lua_State* L);
int entity_newindex(lua_State* L);
int entity_eq(lua_State* L);
int entity_tostring(lua_State* L);
void register_lib(lua_State* L, const char* name, const luaL_Reg* fns);
// Replaces the function on top of the stack with one that logs the ADR-1187 deprecation warning
// once per VM, when `symbol` ("scene.find", "Entity:attach") is deprecated.
void wrap_if_deprecated(lua_State* L, const std::string& symbol);
int json_encode(lua_State* L);
int json_decode(lua_State* L);
bool editable(lua_State* L, int idx);

// bind_scene.cpp
int scene_find(lua_State* L);
int scene_spawn(lua_State* L);
int scene_instantiate(lua_State* L);
int scene_effect(lua_State* L);
int scene_destroy(lua_State* L);
int scene_query(lua_State* L);
int scene_count(lua_State* L);
int input_down(lua_State* L);
int input_pressed(lua_State* L);
int input_released(lua_State* L);
int input_mouse_down(lua_State* L);
int input_mouse_pressed(lua_State* L);
int input_mouse_position(lua_State* L);
int input_mouse_delta(lua_State* L);
int input_capture_mouse(lua_State* L);
int game_quit(lua_State* L);
int game_set_paused(lua_State* L);
int game_paused(lua_State* L);
int graphics_quality(lua_State* L);
int graphics_set_quality(lua_State* L);
int graphics_render_scale(lua_State* L);
int graphics_set_render_scale(lua_State* L);
int graphics_fps(lua_State* L);
int graphics_set_draw_world(lua_State* L);
int graphics_draw_world(lua_State* L);
int input_mouse_captured(lua_State* L);
int input_mouse_wheel(lua_State* L);
int input_text(lua_State* L);
int input_composition(lua_State* L);
int input_touch_count(lua_State* L);
int input_touch(lua_State* L);
int input_axis(lua_State* L);
int input_action(lua_State* L);
int input_action_pressed(lua_State* L);
int input_action_released(lua_State* L);
int input_value(lua_State* L);
int input_vector(lua_State* L);
int input_actions(lua_State* L);
int input_bindings(lua_State* L);
int input_rebind(lua_State* L);
int input_gamepad_connected(lua_State* L);
int input_gamepad_button(lua_State* L);
int input_gamepad_axis(lua_State* L);
int xr_active(lua_State* L);
int xr_head(lua_State* L);
int xr_hand(lua_State* L);
int xr_vibrate(lua_State* L);
int time_delta(lua_State* L);
int time_now(lua_State* L);
int time_frame(lua_State* L);
int time_fixed_delta(lua_State* L);
int time_scale(lua_State* L);
int time_set_scale(lua_State* L);
int time_real_delta(lua_State* L);
int time_real_now(lua_State* L);
int log_info(lua_State* L);
int profiler_set(lua_State* L);
int profiler_add(lua_State* L);
int profiler_get(lua_State* L);
int profiler_scope(lua_State* L);
int log_warn(lua_State* L);
int log_error(lua_State* L);
int graph_trace_for(lua_State* L);

// bind_physics.cpp
int physics_raycast(lua_State* L);
int physics_layer(lua_State* L);
int physics_mask(lua_State* L);
int physics_layer_name(lua_State* L);
int physics_query_mask(lua_State* L);
int physics_raycast2d(lua_State* L);
int physics_overlap_sphere(lua_State* L);
int physics_overlap_box(lua_State* L);
int physics_overlap_circle(lua_State* L);
int physics_overlap_box2d(lua_State* L);
int physics_gravity(lua_State* L);
int physics_set_gravity(lua_State* L);
int physics_gravity2d(lua_State* L);
int physics_set_gravity2d(lua_State* L);
int physics_available(lua_State* L);
int entity_move_character(lua_State* L);
int entity_jump(lua_State* L);
int entity_drop_through(lua_State* L);
int entity_character_state(lua_State* L);
int entity_joint_state(lua_State* L);
int entity_set_vehicle_input(lua_State* L);
int entity_vehicle_state(lua_State* L);
int entity_set_ragdoll(lua_State* L);
int entity_damage(lua_State* L);
// bind_gameplay.cpp
int entity_has_tag(lua_State* L);
int entity_add_tag(lua_State* L);
int entity_remove_tag(lua_State* L);
int entity_tags(lua_State* L);
int entity_start_timer(lua_State* L);
int entity_stop_timer(lua_State* L);
int entity_pause_timer(lua_State* L);
int entity_timer_left(lua_State* L);
int entity_attribute(lua_State* L);
int entity_attribute_base(lua_State* L);
int entity_set_attribute(lua_State* L);
int entity_modify_attribute(lua_State* L);
int entity_apply_effect(lua_State* L);
int entity_remove_effect(lua_State* L);
int entity_effect(lua_State* L);
int entity_activate_ability(lua_State* L);
int entity_ability_cooldown(lua_State* L);
int entity_add_item(lua_State* L);
int entity_remove_item(lua_State* L);
int entity_item_count(lua_State* L);
int entity_items(lua_State* L);
int entity_give_item(lua_State* L);
int scene_tagged(lua_State* L);
int events_emit(lua_State* L);
int water_query(lua_State* L);
int water_height(lua_State* L);
int entity_water_state(lua_State* L);
int spline_length(lua_State* L);
int spline_sample(lua_State* L);
int spline_closest(lua_State* L);
int entity_destructible_state(lua_State* L);
int entity_cloth_state(lua_State* L);
int entity_cloth_impulse(lua_State* L);
int entity_set_wind(lua_State* L);
int entity_ragdoll_state(lua_State* L);
int entity_mass_properties(lua_State* L);
int entity_ragdoll_root(lua_State* L);
int entity_ragdoll_get_up(lua_State* L);
int entity_set_motor(lua_State* L);

// bind_embody.cpp
int entity_embody_state(lua_State* L);
int entity_embody_hit(lua_State* L);
int entity_embody_injure(lua_State* L);
int entity_embody_injury(lua_State* L);
int entity_embody_heal(lua_State* L);
int entity_embody_step(lua_State* L);
int entity_embody_reset(lua_State* L);

// bind_render.cpp
int entity_set_text(lua_State* L);
int entity_set_text_key(lua_State* L);
int entity_add_class(lua_State* L);
int entity_remove_class(lua_State* L);
int entity_has_class(lua_State* L);
int entity_set_text_count(lua_State* L);
int entity_set_text_range(lua_State* L);
int entity_set_text_choice(lua_State* L);
int entity_set_text_params(lua_State* L);
int entity_shown_text(lua_State* L);
int entity_scroll_to(lua_State* L);
int entity_scroll(lua_State* L);
int entity_text(lua_State* L);
int entity_ui_value(lua_State* L);
int entity_set_ui_value(lua_State* L);
int entity_set_visible(lua_State* L);
int entity_set_look(lua_State* L);
int entity_look(lua_State* L);
int entity_visible(lua_State* L);
bool is_primitive(std::string_view name);
Uuid resolve_asset(lua_State* L, std::string_view path, const char* fn);
void push_asset(lua_State* L, const Uuid& id);
scene::MeshRendererComponent& check_mesh_renderer(lua_State* L, scene::Scene& s, Entity e);
// An optional `{ recursive = true }` options table at idx (issue #34); errors on other values.
bool opt_recursive(lua_State* L, int idx, const char* fn);
int entity_set_material(lua_State* L);
int entity_material(lua_State* L);
int entity_set_tile(lua_State* L);
int entity_tile(lua_State* L);
int entity_fill_tiles(lua_State* L);
int entity_clear_tiles(lua_State* L);
int entity_paint_terrain(lua_State* L);
int entity_world_to_tile(lua_State* L);
int entity_tile_to_world(lua_State* L);
int entity_tile_bounds(lua_State* L);
int entity_set_uv_scroll(lua_State* L);
int entity_set_emissive(lua_State* L);
int entity_ui_state(lua_State* L);
int ui_screen_size(lua_State* L);
int ui_safe_area(lua_State* L);
int ui_pointer_over(lua_State* L);
int ui_focus(lua_State* L);
int ui_focused(lua_State* L);
int ui_focused_link(lua_State* L);
int ui_hovered_link(lua_State* L);
int ui_focus_link(lua_State* L);
int ui_click(lua_State* L);
int access_settings(lua_State* L);
int access_set(lua_State* L);
int access_subtitle(lua_State* L);
int access_clear_subtitles(lua_State* L);
int access_announce(lua_State* L);
int access_name(lua_State* L);
int loc_text(lua_State* L);
int loc_has(lua_State* L);
int cvar_get(lua_State* L);
int cvar_set(lua_State* L);
int cvar_add(lua_State* L);
int cvar_exec(lua_State* L);
int cvar_list(lua_State* L);
int loc_locale(lua_State* L);
int loc_set_locale(lua_State* L);
int loc_locales(lua_State* L);
int loc_name(lua_State* L);
int loc_plural_range(lua_State* L);
int loc_select(lua_State* L);
int loc_plural_range_category(lua_State* L);
int loc_plural(lua_State* L);
int loc_plural_category(lua_State* L);
int loc_ordinal(lua_State* L);
int loc_ordinal_category(lua_State* L);
int entity_play_animation(lua_State* L);
int entity_animation(lua_State* L);
int entity_set_hand_pose(lua_State* L);
int entity_set_body(lua_State* L);
int entity_body(lua_State* L);
int entity_set_hand_curl(lua_State* L);
int entity_hand_pose(lua_State* L);
int entity_animation_clips(lua_State* L);
int entity_motion_matching(lua_State* L);
int entity_set_anim_param(lua_State* L);
int entity_anim_param(lua_State* L);
int entity_anim_trigger(lua_State* L);
int entity_reset_anim_trigger(lua_State* L);
int entity_anim_state(lua_State* L);
int entity_anim_events(lua_State* L);
int entity_anim_controller(lua_State* L);
int entity_set_anim_layer_weight(lua_State* L);
int entity_anim_layer_weight(lua_State* L);
int entity_morph_targets(lua_State* L);
int entity_set_morph_weight(lua_State* L);
int entity_morph_weight(lua_State* L);
int entity_speak(lua_State* L);
// Loudness envelope of a voice clip for lip sync, decoded once per path (null: unreadable, warned
// once on `e`). Shared by conversations and entity:speak (ADR-0395).
const animation::VoiceEnvelope* lip_sync_voice(ScriptHost::Impl& h, Entity e, const std::string& clip);
int entity_stop_speaking(lua_State* L);
int entity_is_speaking(lua_State* L);
int entity_speech(lua_State* L);
int entity_set_gaze(lua_State* L);
int entity_blink(lua_State* L);
int entity_gaze(lua_State* L);
int entity_set_emotion(lua_State* L);
int entity_emotion(lua_State* L);
int entity_set_face_weights(lua_State* L);
int entity_face_performance(lua_State* L);
int entity_react(lua_State* L);
int entity_root_motion(lua_State* L);
int entity_set_ik_target(lua_State* L);
int entity_ik_state(lua_State* L);
int entity_play_sprite(lua_State* L);
int entity_sprite_animation(lua_State* L);
int entity_sprite_clips(lua_State* L);
int entity_emit_particles(lua_State* L);
int entity_set_emitting(lua_State* L);
int entity_reset_particles(lua_State* L);
int entity_particles(lua_State* L);

// bind_mesh.cpp
int entity_set_mesh_data(lua_State* L);
int entity_clear_mesh_data(lua_State* L);
int entity_mesh_data(lua_State* L);
int entity_set_mesh(lua_State* L);
int entity_mesh(lua_State* L);
int entity_set_color(lua_State* L);
int entity_color(lua_State* L);
int entity_set_sprite(lua_State* L);
int entity_sprite(lua_State* L);
int entity_set_cast_shadows(lua_State* L);
int entity_set_render_layer(lua_State* L);
int entity_render_layer(lua_State* L);
int entity_set_peripheral(lua_State* L);
int entity_peripheral(lua_State* L);
gameplay::MaterialOverridesComponent& overrides_of(scene::Scene& s, Entity e);
int entity_set_uv_offset(lua_State* L);

// bind_net.cpp
int net_role(lua_State* L);
int net_is_server(lua_State* L);
int net_is_client(lua_State* L);
int net_authority(lua_State* L);
int net_id(lua_State* L);
int net_connected(lua_State* L);
int net_local_player(lua_State* L);
int net_send(lua_State* L);
int net_clients(lua_State* L);
int net_stats(lua_State* L);
int net_rewind_raycast(lua_State* L);
int entity_set_net(lua_State* L);
int entity_get_net(lua_State* L);
int entity_has_authority(lua_State* L);
int entity_is_local(lua_State* L);
int entity_owner(lua_State* L);

// bind_world.cpp
int terrain_height(lua_State* L);
int terrain_sample(lua_State* L);
int terrain_raycast(lua_State* L);
int terrain_brush(lua_State* L);
int terrain_reset(lua_State* L);
int terrain_paint_detail(lua_State* L);
int terrain_set_paint_detail(lua_State* L);
int procgen_evaluate(lua_State* L);
int procgen_point(lua_State* L);
int nav_available(lua_State* L);
int nav_agent_types(lua_State* L);
int nav_find_path(lua_State* L);
int nav_find_path_2d(lua_State* L);
int nav_nearest(lua_State* L);
int nav_raycast(lua_State* L);
int nav_random_point(lua_State* L);
int nav_rebuild(lua_State* L);
int entity_set_destination(lua_State* L);
int entity_stop(lua_State* L);
int entity_bb_get(lua_State* L);
int entity_bb_set(lua_State* L);
int entity_blackboard(lua_State* L);
int entity_perception(lua_State* L);
int ai_available(lua_State* L);
int ai_report_noise(lua_State* L);
int ai_query(lua_State* L);
int ai_reserve_object(lua_State* L);
int ai_reserve_slot(lua_State* L);
int ai_release_object(lua_State* L);
int ai_reservation(lua_State* L);
int ai_object_slots(lua_State* L);
int entity_play_sequence(lua_State* L);
int entity_stop_sequence(lua_State* L);
int entity_pause_sequence(lua_State* L);
int entity_seek_sequence(lua_State* L);
int entity_sequence_state(lua_State* L);
int sequencer_available(lua_State* L);
int traffic_available(lua_State* L);
int traffic_stats(lua_State* L);
int traffic_nearest_road(lua_State* L);
int traffic_route_time(lua_State* L);
int traffic_signals(lua_State* L);           // ADR-1436
int traffic_set_signal_timing(lua_State* L); // ADR-1436
int traffic_spawn(lua_State* L);             // ADR-1436
int world_available(lua_State* L);
int world_name(lua_State* L);
int world_cells(lua_State* L);
int world_state(lua_State* L);
int world_is_loaded(lua_State* L);
int world_cell_at(lua_State* L);
int world_cell_of(lua_State* L);
int world_stats(lua_State* L);
int world_pin(lua_State* L);
int world_unpin(lua_State* L);
int world_is_pinned(lua_State* L);
int world_set_layer(lua_State* L);
int world_layer(lua_State* L);
int world_layers(lua_State* L);
int entity_nav_state(lua_State* L);

// bind_audio.cpp
int audio_play(lua_State* L);
int audio_microphone_start(lua_State* L);
int audio_microphone_stop(lua_State* L);
int audio_microphone(lua_State* L);
int audio_set_volume(lua_State* L);
int audio_volume(lua_State* L);
int audio_set_muted(lua_State* L);
int audio_muted(lua_State* L);
int audio_set_lowpass(lua_State* L);
int audio_lowpass(lua_State* L);
int audio_set_reverb_send(lua_State* L);
int audio_reverb_send(lua_State* L);
int audio_set_reverb_decay(lua_State* L);
int audio_reverb_decay(lua_State* L);
int audio_set_reverb_damping(lua_State* L);
int audio_set_reverb_impulse(lua_State* L);
int audio_reverb_impulse(lua_State* L);
int audio_reverb_damping(lua_State* L);
int audio_set_ducking(lua_State* L);
int audio_ducking(lua_State* L);
int audio_define_snapshot(lua_State* L);
int audio_start_snapshot(lua_State* L);
int audio_stop_snapshot(lua_State* L);
int audio_snapshot_weight(lua_State* L);
int audio_available(lua_State* L);
int entity_play_audio(lua_State* L);
int entity_stop_audio(lua_State* L);
int entity_pause_audio(lua_State* L);
int entity_audio_playing(lua_State* L);
int entity_set_sound_parameter(lua_State* L);
int entity_sound_parameter(lua_State* L);
int entity_trigger_sound(lua_State* L);
int entity_audio_occlusion(lua_State* L);
int audio_acoustics(lua_State* L);

// bind_save.cpp
int data_get(lua_State* L);
int data_peek(lua_State* L);
int data_value(lua_State* L);
int data_rows(lua_State* L);
int data_keys(lua_State* L);
int data_columns(lua_State* L);
// bind_curve.cpp
int curve_eval(lua_State* L);
int curve_sample(lua_State* L);
int curve_range(lua_State* L);
int curve_channels(lua_State* L);
int save_available(lua_State* L);
int save_version(lua_State* L);
int save_write(lua_State* L);
int save_read(lua_State* L);
int save_exists(lua_State* L);
int save_delete(lua_State* L);
int save_list(lua_State* L);
int save_migrate(lua_State* L);
int save_checkpoint(lua_State* L);
Result<Value> read_checkpoint(ScriptHost::Impl& h, scene::Scene& s, std::string_view slot);
int save_restore(lua_State* L);
int scene_find_id(lua_State* L);
Result<Value> read_scene(ScriptHost::Impl& h, std::string_view path);
Status apply_scene(ScriptHost::Impl& h, scene::Scene& s, ScriptHost::Impl::SceneRequest req);
// Behaviours (behaviours.cpp): movement before the physics step, everything else each frame.
void behaviours_fixed_update(ScriptHost::Impl& h, scene::Scene& s, float dt);
void behaviours_update(ScriptHost::Impl& h, scene::Scene& s, float dt);
void behaviours_pause(ScriptHost::Impl& h, scene::Scene& s);
// The Behaviours' game for scripts and visual scripts (ADR-0344): GameRules score and outcome,
// Health damage (with invulnerability, death and lives) and healing.
void behaviours_add_score(scene::Scene& s, float amount);
std::optional<float> behaviours_score(scene::Scene& s);
bool behaviours_end_game(scene::Scene& s, bool won);
bool behaviours_hurt(ScriptHost::Impl& h, scene::Scene& s, Entity target, float amount, Entity source);
bool behaviours_heal(scene::Scene& s, Entity target, float amount, Entity source);
// Trigger Show / Hide on a whole tree (ADR-0394, ADR-1608), for entity:set_visible(v, {recursive
// = true}) (issue #34). Visits at most kTreeVisitLimit entities, like the trigger.
inline constexpr std::size_t kTreeVisitLimit = 4096;
void behaviours_set_visible_tree(scene::Scene& s, Entity root, bool visible);
// Calls fn on root and its descendants (breadth first, at most kTreeVisitLimit); returns the count.
std::size_t behaviours_visit_tree(scene::Scene& s, Entity root, const std::function<void(Entity)>& fn);
// entity:set_look / entity:look (issue #28): FirstPersonMovement yaw and pitch in degrees. false /
// nullopt when the entity has no FirstPersonMovement.
bool behaviours_set_look(scene::Scene& s, Entity e, float yaw_deg, std::optional<float> pitch_deg);
std::optional<std::pair<float, float>> behaviours_look(scene::Scene& s, Entity e);
// Conversations (ADR-0351): entity:talk asks the Conversation to start on the next update;
// dialogue.stop ends the one on screen.
bool behaviours_talk(scene::Scene& s, Entity e, std::string_view section);
// entity:interact([by]) (ADR-1339): uses the Interactable now, in reach or not; false when it is
// missing, disabled, used up (once) or cooling down.
bool behaviours_interact(ScriptHost::Impl& h, scene::Scene& s, Entity e, Entity by);
// The Interactable `player` would use now (null when none).
Entity behaviours_interact_focus(ScriptHost::Impl& h, scene::Scene& s, Entity player);
void behaviours_stop_talk(ScriptHost::Impl& h, scene::Scene& s);
int entity_talk(lua_State* L);
int entity_interact(lua_State* L);
int entity_interact_focus(lua_State* L);
int entity_interactable_state(lua_State* L);
int entity_is_talking(lua_State* L);
int dialogue_get(lua_State* L);
int dialogue_set(lua_State* L);
int dialogue_active(lua_State* L);
int dialogue_stop(lua_State* L);
int dialogue_check(lua_State* L);
int game_add_score(lua_State* L);
int game_score(lua_State* L);
int game_win(lua_State* L);
int game_lose(lua_State* L);
int entity_hurt(lua_State* L);
int entity_heal(lua_State* L);
// Before a scene load (Goal, script scene.load / scene.reload): what GameRules with carry_over hand
// to the next scene (ADR-0277). Next: the current score, lives and time; Restart: the score the
// level began with and fresh lives; Fresh: nothing.
enum class CarryMode : std::uint8_t { Next, Restart, Fresh };
void behaviours_carry_for_load(ScriptHost::Impl& h, scene::Scene& s, CarryMode mode = CarryMode::Next);
int scene_load(lua_State* L);
int scene_reload(lua_State* L);
int scene_current(lua_State* L);
int scene_params(lua_State* L);
Status apply_checkpoint(ScriptHost::Impl& h, scene::Scene& s, const Value& data);

// bind_bridge.cpp
int bridge_open(lua_State* L);
int bridge_request(lua_State* L);
int bridge_send(lua_State* L);
int bridge_receive(lua_State* L);
int bridge_running(lua_State* L);
int bridge_close(lua_State* L);
int bridge_stats(lua_State* L);
int script_require(lua_State* L);
int plugins_call(lua_State* L);
int plugins_has(lua_State* L);

// script.cpp
void open_gamut_libs(lua_State* L);


template <void (physics::PhysicsWorld::*Fn)(Entity, math::Vec3)>
int entity_physics_apply(lua_State* L) {
    auto& s = scene_of(L);
    const Entity e = check_live(L, 1, s);
    if (auto* w = physics::world_of(s)) (w->*Fn)(e, check_vec3(L, 2));
    return 0;
}

} // namespace detail

} // namespace gamut::script
