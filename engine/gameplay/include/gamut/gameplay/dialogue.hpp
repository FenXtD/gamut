// SPDX-License-Identifier: Apache-2.0
// Dialogue: branching conversations written as a screenplay (ADR-0350).
//
// A `.vdlg` file reads like a script, so a writer can type a whole scene without tools:
//
//     // The gate at night
//     # start
//     Guard (angry): Halt! Who goes there?
//     Guard: State your business, {player_name}.
//     * I'm a traveller. -> friendly
//     * [if has_pass] Show the pass. -> pass  <<set showed_pass = true>>
//     * None of yours! -> angry
//
//     # friendly
//     Guard (smile): Welcome, then. #voice=vo/guard_welcome.ogg
//     <<set met_guard = true>>
//     <<event gate_open>>
//     -> END
//
// Lines: `Speaker: text`, `Speaker (emotion): text`, or plain text for a narrator. `#key=value`
// tags at the end of a line carry metadata (voice clip, duration, camera). `#id=key` names the
// line's string in the project's localization tables (ADR-0415); choices take tags too
// (`* Show the pass. #id=gate.pass -> pass`). `{expr}` in text is
// replaced by its value. Choices: consecutive `* text -> section` lines, optionally guarded by
// `[if cond]`, shown only until picked with `[once]` (ADR-1237), and followed by
// `<<set ...>>`/`<<event ...>>` commands that run when picked. Lines indented deeper than a `*`
// are its content (ADR-0481): lines, branches and further choices that play when it is picked,
// before its `-> section` (or the line after the group) takes over.
// Flow: `# section`, `-> section`, `-> END`, `<<if cond>>`/`<<elseif cond>>`/`<<else>>`/`<<endif>>`,
// `<<set x = expr>>` (also `+=` `-=` `*=` `/=`), `<<event name>>`, `<<wait seconds>>`. `//` starts
// a comment. Conditions are expressions over variables (numbers, booleans, strings): `! && ||
// == != < <= > >= + - * /`, parentheses, `true`/`false`, "strings", and `visited("section")`.
// Variables that were never set read as false/0/""; a resolver can supply outside values
// (inventory counts, quest state) for names the dialogue does not define.
//
// The format is compiled into a flat program (`Dialogue`) and run by a `DialogueRunner`, which
// is pure: it never touches a scene, so it is testable, works on servers, and the Dialogue
// Behaviour, scripts and the editor's preview all drive it the same way.
#pragma once
#include "gamut/core/json.hpp"
#include "gamut/core/result.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::gameplay {

// A dialogue variable: number, boolean or string (json Null reads as false / 0 / "").
using DialogueValue = json::Value;

struct DialogueTag {
    std::string key, value;
};

struct DialogueOption {
    std::string text;
    std::vector<DialogueTag> tags; // `#key=value` after the text, e.g. #id=gate.pass (ADR-0415)
    std::string condition; // "" = always offered
    std::string target;    // section, "END", or "" = continue after the choice group
    std::uint32_t commands_begin{0}, commands_end{0}; // range in Dialogue::option_commands, run when picked
    std::uint32_t target_pc{0}; // resolved target instruction (kDialogueEnd = end)
    std::uint32_t line{0};
    // Nested content (ADR-0481): lines indented under the choice run when it is picked, then the
    // conversation goes to `target`, or past the whole choice group when there is none.
    bool has_body{false};
    std::uint32_t body_pc{0};  // first instruction of the content
    std::uint32_t after_pc{0}; // first instruction after the choice group (and all its contents)
    // `* [once] text` (ADR-1237): offered until it has been picked once, like Ink's `*` choices and
    // Yarn's `<<once>>`. Picking it sets the runner variable `once_key` (kOnceVariablePrefix +
    // the choice's #id, or + "<section>.<n>" for the section's n-th [once] choice), so the state is
    // saved with the dialogue's variables.
    bool once{false};
    std::string once_key;
    // `* [fallback] -> target` (ADR-1239): never shown; taken at once when no other choice of the
    // group can be offered (all picked [once] or hidden by [if]), like Ink's text-less choices.
    // It has no text and may have a condition, `[once]`, commands, content and a target.
    bool fallback{false};
};

inline constexpr std::string_view kOnceVariablePrefix = "$once.";

inline constexpr std::uint32_t kDialogueEnd = 0xFFFFFFFFu;

struct DialogueInstruction {
    enum class Op : std::uint8_t { Line, Choice, Jump, JumpIfNot, Set, Event, Wait, End };
    Op op{Op::End};
    std::string a, b, c;       // Line: speaker, emotion, text; Set: variable, operator, expression;
                               // Event: name; Jump: section ("END" ends); JumpIfNot: condition
    std::vector<DialogueTag> tags;    // Line
    std::vector<DialogueOption> options; // Choice
    std::uint32_t target{0};   // resolved instruction index for Jump/JumpIfNot
    float seconds{0};          // Wait
    std::uint32_t line{0};     // source line (1-based) for errors and the editor
};

struct DialogueSection {
    std::string name;
    std::uint32_t start{0};
};

struct Dialogue {
    std::vector<DialogueInstruction> program;
    std::vector<DialogueInstruction> option_commands; // Set/Event run when an option is picked
    std::vector<DialogueSection> sections; // in file order; the first is the default start
    std::vector<std::string> speakers;     // distinct speaker names, in order of appearance
    std::vector<std::string> variables;    // variables the dialogue sets, sorted
    [[nodiscard]] const DialogueSection* section(std::string_view name) const noexcept;
};

struct DialogueDiagnostic {
    std::uint32_t line{0};
    std::string message;
};

// Compiles a screenplay. Fails on syntax errors (with the line number); `warnings` (optional)
// receives problems that do not stop the dialogue, such as unreachable sections.
[[nodiscard]] Result<Dialogue> parse_dialogue(std::string_view text, std::vector<DialogueDiagnostic>* warnings = nullptr);

// Evaluates an expression. `vars` lookup first, then `resolve` (may be empty). Errors in the
// expression give an Error; unknown names give false.
using DialogueResolver = std::function<std::optional<DialogueValue>(std::string_view name)>;
[[nodiscard]] Result<DialogueValue> evaluate_dialogue_expression(std::string_view expr,
                                                                 const std::map<std::string, DialogueValue, std::less<>>& vars,
                                                                 const DialogueResolver& resolve = {},
                                                                 const std::function<bool(std::string_view)>& visited = {});
[[nodiscard]] bool dialogue_truthy(const DialogueValue& v) noexcept;
[[nodiscard]] std::string_view dialogue_tag(const std::vector<DialogueTag>& tags, std::string_view key) noexcept;

// Localization (ADR-0415). A line or choice with `#id=key` shows the translation of `key` when the
// runner has a translator that knows it, else its own text; `{expr}` works in translations too.
// Speakers are shown as the translation of `speaker.<Name>` when there is one.
using DialogueTranslator = std::function<std::optional<std::string>(std::string_view id)>;

// One translatable string of a dialogue: the text written in the screenplay for an `#id`.
struct DialogueString {
    std::string id;
    std::string text;
    std::string speaker; // "" for narration and choices
    std::uint32_t line{0};
    bool choice{false};
};
// Every `#id` of a dialogue in file order (lines, then each choice group's options where they
// appear), one entry per id. Use it to write a default-locale table or to check one.
[[nodiscard]] std::vector<DialogueString> dialogue_strings(const Dialogue& d);
// A speaker's name as a localization key: `speaker.<Name>`.
[[nodiscard]] std::string dialogue_speaker_key(std::string_view speaker);

// Adding screenplay ids to a string table (`gamut strings`, ADR-0416).
struct DialogueTableUpdate {
    std::string text;                   // the updated `.vstrings` JSON
    std::vector<std::string> added;     // keys that were missing, in order
    std::vector<std::string> conflicts; // keys that cannot be added: a prefix of them is already a string, or more than 16 dot-separated parts
};
// Adds every id in `strings` that `table_json` does not have yet, with the screenplay text as its
// value, plus `speaker.<Name>` for each speaker of those lines when `speakers` is set. Existing
// entries (nested or dotted) are never changed. An empty `table_json` starts a new table.
[[nodiscard]] Result<DialogueTableUpdate> add_dialogue_strings(std::string_view table_json, const std::vector<DialogueString>& strings,
                                                               bool speakers = true);
// Automatic ids (`gamut strings --assign-ids`, ADR-1175). Gives every line and choice without an
// `#id` one, written into the screenplay text: `<prefix>.<section>.<n>` (n counts up from 1 per
// section, skipping ids already used and ids that would nest under or over one; lines before
// the first `#` heading are in the implicit `start` section). The id
// goes at the end of a line (before a `//` comment) and before a choice's `->` or commands, and
// nothing else in the file changes. `prefix` is usually the file name (dialogue_id_prefix). Fails
// when the screenplay does not parse.
struct DialogueIdAssignment {
    std::string text;                 // the screenplay with the new tags
    std::vector<DialogueString> added; // the new ids with their text, in file order
};
[[nodiscard]] Result<DialogueIdAssignment> assign_dialogue_ids(std::string_view screenplay, std::string_view prefix);
// Renaming a string key (ADR-1487): the screenplay with every `#id=from` tag of a line or choice
// changed to `#id=to`, and nothing else in the file changed; `count` receives how many. A
// screenplay that does not parse is returned unchanged with count 0.
[[nodiscard]] std::string rename_dialogue_id(std::string_view screenplay, std::string_view from, std::string_view to,
                                             std::size_t* count = nullptr);
// A key prefix from a file stem: lower case, runs of other characters as '_' ("Gate Night" -> "gate_night").
[[nodiscard]] std::string dialogue_id_prefix(std::string_view stem);
[[nodiscard]] std::string dialogue_to_string(const DialogueValue& v);

// What the runner is waiting on.
enum class DialogueState : std::uint8_t { Idle, Line, Choice, Waiting, Ended };

struct DialogueLine {
    std::string speaker, emotion, text; // text with {expressions} substituted (translated when it has an #id)
    std::string speaker_label;          // what to show for the speaker: its translation, else `speaker`
    std::vector<DialogueTag> tags;
    std::uint32_t line{0};
    [[nodiscard]] std::string_view tag(std::string_view key) const noexcept;
};

struct DialogueChoiceView {
    std::string text; // translated when the option has an #id
    std::uint32_t option{0}; // index into the instruction's options (stable for choose())
};

// Plays a Dialogue. Call start(), then read state(): on Line show line() and call advance(); on
// Choice show choices() and call choose(i); on Waiting call update(dt) until it moves on.
// Events fired since the last call are returned by take_events().
struct DialogueExpr; // a compiled expression (dialogue.cpp, ADR-1197)
struct DialogueExprCache {
    struct Entry {
        std::shared_ptr<const DialogueExpr> expr; // null when it does not compile
        std::string error;
    };
    std::map<std::string, Entry, std::less<>> compiled;
};

class DialogueRunner {
public:
    DialogueRunner() = default;
    explicit DialogueRunner(std::shared_ptr<const Dialogue> dialogue) : dialogue_(std::move(dialogue)) {}

    void set_dialogue(std::shared_ptr<const Dialogue> dialogue);
    void set_resolver(DialogueResolver resolve) { resolve_ = std::move(resolve); }
    // Translates lines and choices with an `#id` and speaker names (ADR-0415); empty = as written.
    // Takes effect from the next line or choice shown.
    void set_translator(DialogueTranslator translate) { translate_ = std::move(translate); }
    // Starts at `section` (default: the first). False when there is no such section.
    bool start(std::string_view section = {});
    void stop(); // -> Ended
    // Moves past the current line. No effect in other states.
    void advance();
    // Picks a visible choice by its position in choices(). False when out of range.
    bool choose(std::size_t index);
    // Counts down <<wait>>; returns true when the state changed.
    bool update(float dt);

    [[nodiscard]] DialogueState state() const noexcept { return state_; }
    [[nodiscard]] bool active() const noexcept { return state_ == DialogueState::Line || state_ == DialogueState::Choice || state_ == DialogueState::Waiting; }
    [[nodiscard]] const DialogueLine& line() const noexcept { return line_; }
    [[nodiscard]] const std::vector<DialogueChoiceView>& choices() const noexcept { return choices_; }
    [[nodiscard]] std::vector<std::string> take_events();
    // Runtime errors (bad expressions); the dialogue continues, treating them as false.
    [[nodiscard]] const std::vector<DialogueDiagnostic>& errors() const noexcept { return errors_; }

    // Variables persist across start() calls (store them in a save game with variables()).
    [[nodiscard]] const std::map<std::string, DialogueValue, std::less<>>& variables() const noexcept { return vars_; }
    void set_variable(std::string_view name, DialogueValue v);
    [[nodiscard]] DialogueValue variable(std::string_view name) const;
    void set_variables(std::map<std::string, DialogueValue, std::less<>> vars) { vars_ = std::move(vars); }
    [[nodiscard]] bool visited(std::string_view section) const;
    [[nodiscard]] const std::shared_ptr<const Dialogue>& dialogue() const noexcept { return dialogue_; }

    // Safety: at most this many instructions run per advance (guards `-> loop` without lines).
    static constexpr std::uint32_t kMaxSteps = 10000;

private:
    void run(); // executes until something needs the player (line, choice, wait) or the end
    void apply_set(const DialogueInstruction& ins);
    void exec_commands(std::uint32_t begin, std::uint32_t end);
    // Runs a picked or fallback option and moves to where it leads; false when that ends the
    // conversation.
    bool take(const DialogueOption& o);
    [[nodiscard]] DialogueValue eval(std::string_view expr, std::uint32_t line);
    [[nodiscard]] std::string interpolate(std::string_view text, std::uint32_t line);
    [[nodiscard]] std::string localized(const std::vector<DialogueTag>& tags, const std::string& text, std::uint32_t line);
    void enter(std::uint32_t pc);

    std::shared_ptr<const Dialogue> dialogue_;
    DialogueResolver resolve_;
    DialogueTranslator translate_;
    std::map<std::string, DialogueValue, std::less<>> vars_;
    std::map<std::string, std::uint32_t, std::less<>> visits_;
    DialogueState state_{DialogueState::Idle};
    std::uint32_t pc_{0};
    float wait_{0};
    DialogueLine line_;
    std::vector<DialogueChoiceView> choices_;
    std::vector<std::string> events_;
    std::vector<DialogueDiagnostic> errors_;
    std::shared_ptr<DialogueExprCache> expr_cache_; // shared by copies; compiled trees never change
};

} // namespace gamut::gameplay
