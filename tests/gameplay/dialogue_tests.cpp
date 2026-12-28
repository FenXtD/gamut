// SPDX-License-Identifier: Apache-2.0
// Dialogue screenplay format and runner (ADR-0350).
#include "gamut/gameplay/dialogue.hpp"

#include <doctest.h>

#include <map>
#include <memory>
#include <optional>
#include <ostream> // doctest prints std::string_view through operator<< (MSVC needs the full stream)
#include <string>

using namespace gamut;
using namespace gamut::gameplay;

namespace {

std::shared_ptr<const Dialogue> compile(std::string_view text, std::vector<DialogueDiagnostic>* warnings = nullptr) {
    auto r = parse_dialogue(text, warnings);
    if (!r) FAIL(r.error().message);
    return std::make_shared<const Dialogue>(std::move(r.value()));
}

constexpr std::string_view kGate = R"(// The gate at night
# start
Guard (angry): Halt! Who goes there?
Guard: State your business, {player_name}.
* I'm a traveller. -> friendly
* [if has_pass] Show the pass. -> pass  <<set showed_pass = true>>
* None of yours! -> angry
    <<set rudeness += 1>>
    <<event guard_insulted>>

# friendly
Guard (smile): Welcome, then. #voice=vo/guard_welcome.ogg #camera=close
<<set met_guard = true>>
<<event gate_open>>
-> END

# pass
Guard (surprise): The king's seal!
-> friendly

# angry
<<if rudeness >= 2>>
Guard (angry): That's it. Guards!
<<event combat>>
<<elseif rudeness == 1>>
Guard (frown): Watch your tongue.
<<else>>
Guard: Hm.
<<endif>>
)";

} // namespace

TEST_CASE("dialogue parses a screenplay into sections, speakers and variables") {
    std::vector<DialogueDiagnostic> warnings;
    auto d = compile(kGate, &warnings);
    REQUIRE(d->sections.size() == 4);
    CHECK(d->sections[0].name == "start");
    CHECK(d->section("angry") != nullptr);
    REQUIRE(d->speakers.size() == 1);
    CHECK(d->speakers[0] == "Guard");
    CHECK(d->variables == std::vector<std::string>{"met_guard", "rudeness", "showed_pass"});
    CHECK(warnings.empty());
}

TEST_CASE("dialogue runner plays lines, substitutes text and follows choices") {
    DialogueRunner r(compile(kGate));
    r.set_variable("player_name", DialogueValue("Ada"));
    REQUIRE(r.start());
    REQUIRE(r.state() == DialogueState::Line);
    CHECK(r.line().speaker == "Guard");
    CHECK(r.line().emotion == "angry");
    CHECK(r.line().text == "Halt! Who goes there?");
    r.advance();
    CHECK(r.line().text == "State your business, Ada.");
    CHECK(r.line().emotion.empty());
    r.advance();
    REQUIRE(r.state() == DialogueState::Choice);
    REQUIRE(r.choices().size() == 2); // the pass option is hidden without has_pass
    CHECK(r.choices()[1].text == "None of yours!");
    REQUIRE(r.choose(0));
    REQUIRE(r.state() == DialogueState::Line);
    CHECK(r.line().emotion == "smile");
    CHECK(r.line().tag("voice") == "vo/guard_welcome.ogg");
    CHECK(r.line().tag("camera") == "close");
    CHECK(r.line().text == "Welcome, then.");
    r.advance();
    CHECK(r.state() == DialogueState::Ended);
    CHECK(dialogue_truthy(r.variable("met_guard")));
    CHECK(r.take_events() == std::vector<std::string>{"gate_open"});
    CHECK(r.visited("friendly"));
    CHECK_FALSE(r.visited("angry"));
}

TEST_CASE("dialogue choice commands, conditions and if/elseif/else branches") {
    DialogueRunner r(compile(kGate));
    // first insult: rudeness 1 -> "Watch your tongue."
    REQUIRE(r.start());
    r.advance();
    r.advance();
    REQUIRE(r.choose(1));
    CHECK(r.take_events() == std::vector<std::string>{"guard_insulted"});
    CHECK(r.line().text == "Watch your tongue.");
    CHECK(r.line().emotion == "frown");
    r.advance();
    CHECK(r.state() == DialogueState::Ended);
    // second insult: rudeness 2 -> combat; variables persist between conversations
    REQUIRE(r.start());
    r.advance();
    r.advance();
    REQUIRE(r.choose(1));
    CHECK(r.line().text == "That's it. Guards!");
    r.advance();
    CHECK(r.take_events() == std::vector<std::string>{"guard_insulted", "combat"});
    CHECK(r.variable("rudeness").as_number() == 2.0);
    // a resolver supplies outside state (an inventory item) to the guarded option
    r.set_resolver([](std::string_view name) -> std::optional<DialogueValue> {
        if (name == "has_pass") return DialogueValue(true);
        return std::nullopt;
    });
    REQUIRE(r.start());
    r.advance();
    r.advance();
    REQUIRE(r.choices().size() == 3);
    CHECK(r.choices()[1].text == "Show the pass.");
    CHECK(r.choices()[1].option == 1);
    REQUIRE(r.choose(1));
    CHECK(dialogue_truthy(r.variable("showed_pass")));
    CHECK(r.line().text == "The king's seal!");
    r.advance();
    CHECK(r.line().text == "Welcome, then.");
    CHECK_FALSE(r.choose(5));
}

TEST_CASE("dialogue implicit start, narration, waits and option fallthrough") {
    auto d = compile(R"(The wind howls.
: Note: the narrator can use colons.
Old Man: Take this.
<<wait 0.5>>
* Thanks.
* No.
  <<set refused = true>>
Old Man: Refused is {refused}.
)");
    DialogueRunner r(d);
    REQUIRE(r.start());
    CHECK(r.line().speaker.empty());
    CHECK(r.line().text == "The wind howls.");
    r.advance();
    CHECK(r.line().speaker.empty());
    CHECK(r.line().text == "Note: the narrator can use colons.");
    r.advance();
    CHECK(r.line().speaker == "Old Man");
    r.advance();
    REQUIRE(r.state() == DialogueState::Waiting);
    CHECK_FALSE(r.update(0.25f));
    CHECK(r.update(0.3f));
    REQUIRE(r.state() == DialogueState::Choice);
    REQUIRE(r.choose(1));
    CHECK(r.line().text == "Refused is true.");
}

TEST_CASE("dialogue expressions") {
    std::map<std::string, DialogueValue, std::less<>> vars;
    vars["gold"] = DialogueValue(12.0);
    vars["name"] = DialogueValue("Ada");
    const auto eval = [&](std::string_view e) {
        auto r = evaluate_dialogue_expression(e, vars);
        REQUIRE(r.ok());
        return r.value();
    };
    CHECK(eval("gold >= 10 && name == \"Ada\"").as_bool());
    CHECK_FALSE(eval("!(gold > 5) || unknown").as_bool());
    CHECK(eval("gold * 2 + 1").as_number() == 25.0);
    CHECK(eval("gold / 0").as_number() == 0.0);
    CHECK(dialogue_to_string(eval("name + \" has \" + gold")) == "Ada has 12");
    // Text shows no "-0" and keeps the digits of large or precise values (ADR-1403).
    CHECK(dialogue_to_string(eval("0 * -1")) == "0");
    CHECK(dialogue_to_string(eval("round(-0.4)")) == "0");
    CHECK(dialogue_to_string(eval("1234567.5")) == "1234567.5");
    CHECK(dialogue_to_string(eval("0.1 + 0.2")) == "0.3");
    CHECK(dialogue_to_string(eval("-2.5")) == "-2.5");
    CHECK(dialogue_to_string(eval("1 / 3")) == "0.333333333333333");
    CHECK(eval("unknown == false").as_bool());
    CHECK(eval("unknown == 0").as_bool());
    CHECK(eval("-gold < 0").as_bool());
    CHECK_FALSE(evaluate_dialogue_expression("gold >", vars).ok());
    CHECK_FALSE(evaluate_dialogue_expression("nope(1)", vars).ok());
    CHECK_FALSE(evaluate_dialogue_expression("\"open", vars).ok());

    // Nesting is bounded (ADR-1327): these used to overflow the stack.
    const auto too_deep = [&](const std::string& e) {
        auto r = evaluate_dialogue_expression(e, vars);
        REQUIRE_FALSE(r.ok());
        CHECK(r.error().message.find("nested too deeply") != std::string::npos);
    };
    too_deep(std::string(100000, '(') + "1" + std::string(100000, ')'));
    too_deep(std::string(100000, '!') + "true");
    too_deep(std::string(100000, '-') + "1");
    {
        std::string sum = "1";
        for (int i = 0; i < 100000; ++i) sum += "+1";
        too_deep(sum);
    }
    // Ordinary depth still works.
    CHECK(eval(std::string(40, '(') + "gold" + std::string(40, ')') + " == 12").as_bool());
    {
        std::string sum = "0";
        for (int i = 0; i < 100; ++i) sum += " + 1";
        CHECK(eval(sum).as_number() == doctest::Approx(100));
    }
}

TEST_CASE("dialogue reports errors with line numbers and warns about orphans") {
    const auto err = [](std::string_view text) {
        auto r = parse_dialogue(text);
        REQUIRE_FALSE(r.ok());
        return r.error().message;
    };
    CHECK(err("A: hi\n-> nowhere\n").find("line 2") != std::string::npos);
    CHECK(err("A: hi\n<<if x>>\nA: x\n").find("<<endif>>") != std::string::npos);
    CHECK(err("<<endif>>\n").find("without") != std::string::npos);
    CHECK(err("# a\nA: hi\n# a\n").find("twice") != std::string::npos);
    CHECK(err("A: {gold >}\n").find("line 1") != std::string::npos);
    CHECK(err("<<dance>>\n").find("unknown command") != std::string::npos);
    CHECK(err("* [if x Show -> a\n").find("']'") != std::string::npos);
    std::vector<DialogueDiagnostic> warnings;
    REQUIRE(parse_dialogue("# start\nA: hi\n# lonely\nB: nobody comes here\n", &warnings).ok());
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].line == 4);
}

TEST_CASE("dialogue loops are bounded and visited() works in conditions") {
    auto d = compile("# start\n<<set n += 1>>\n-> start\n");
    DialogueRunner r(d);
    REQUIRE(r.start());
    CHECK(r.state() == DialogueState::Ended);
    REQUIRE_FALSE(r.errors().empty());

    DialogueRunner v(compile(R"(# start
<<if visited("shop")>>
Clerk: Back again?
<<else>>
Clerk: Welcome!
<<endif>>
-> shop
# shop
Clerk: What'll it be?
)"));
    REQUIRE(v.start());
    CHECK(v.line().text == "Welcome!");
    v.advance();
    CHECK(v.line().text == "What'll it be?");
    v.advance();
    REQUIRE(v.start());
    CHECK(v.line().text == "Back again?");
    CHECK(v.start("shop"));
    CHECK_FALSE(v.start("missing"));
}

// ---- localization (ADR-0415) ---------------------------------------------------------------

namespace {
constexpr std::string_view kLocalized = R"(# start
Guard (angry): Halt! #id=gate.halt #camera=close
Guard: State your business, {name}. #id=gate.business
Narrator line without an id.
* I'm a traveller. #id=gate.traveller -> friendly
* [if has_pass] Show the pass. -> friendly #id=gate.pass
* Room #2
# friendly
Guard: Welcome. #id=gate.welcome
)";
} // namespace

TEST_CASE("dialogue: #id tags on lines and choices are parsed and listed (ADR-0415)") {
    auto d = compile(kLocalized);
    const auto& choice = d->program[3];
    REQUIRE(choice.op == DialogueInstruction::Op::Choice);
    REQUIRE(choice.options.size() == 3);
    CHECK(choice.options[0].text == "I'm a traveller.");
    CHECK(dialogue_tag(choice.options[0].tags, "id") == "gate.traveller");
    CHECK(choice.options[0].target == "friendly");
    CHECK(choice.options[1].text == "Show the pass.");
    CHECK(choice.options[1].target == "friendly");
    CHECK(dialogue_tag(choice.options[1].tags, "id") == "gate.pass");
    CHECK(choice.options[2].text == "Room #2"); // not a tag: choices only take #name tags
    CHECK(choice.options[2].tags.empty());
    CHECK(d->program[0].c == "Halt!");
    CHECK(dialogue_tag(d->program[0].tags, "camera") == "close");

    const auto strings = dialogue_strings(*d);
    REQUIRE(strings.size() == 5);
    CHECK(strings[0].id == "gate.halt");
    CHECK(strings[0].text == "Halt!");
    CHECK(strings[0].speaker == "Guard");
    CHECK(strings[0].line == 2);
    CHECK(strings[1].text == "State your business, {name}.");
    CHECK(strings[2].id == "gate.traveller");
    CHECK(strings[2].choice);
    CHECK(strings[3].id == "gate.pass");
    CHECK(strings[4].id == "gate.welcome");
    CHECK(dialogue_speaker_key("Guard") == "speaker.Guard");
}

TEST_CASE("dialogue: a translator replaces lines, choices and speaker names (ADR-0415)") {
    std::map<std::string, std::string, std::less<>> fr{
        {"gate.halt", "Halte !"},
        {"gate.business", "Que voulez-vous, {name} ?"},
        {"gate.traveller", "Je suis voyageur."},
        {"speaker.Guard", "Garde"},
        {"gate.welcome", ""}, // empty translations fall back to the screenplay
    };
    DialogueRunner r(compile(kLocalized));
    r.set_translator([&](std::string_view id) -> std::optional<std::string> {
        if (auto it = fr.find(id); it != fr.end()) return it->second;
        return std::nullopt;
    });
    r.set_variable("name", DialogueValue("Ada"));
    r.set_variable("has_pass", DialogueValue(true));
    REQUIRE(r.start());
    CHECK(r.line().text == "Halte !");
    CHECK(r.line().speaker == "Guard"); // the entity name stays, for lip sync and gaze
    CHECK(r.line().speaker_label == "Garde");
    r.advance();
    CHECK(r.line().text == "Que voulez-vous, Ada ?"); // {expr} works inside translations
    r.advance();
    CHECK(r.line().text == "Narrator line without an id.");
    CHECK(r.line().speaker_label.empty());
    r.advance();
    REQUIRE(r.state() == DialogueState::Choice);
    REQUIRE(r.choices().size() == 3);
    CHECK(r.choices()[0].text == "Je suis voyageur.");
    CHECK(r.choices()[1].text == "Show the pass."); // no translation: as written
    REQUIRE(r.choose(0));
    CHECK(r.line().text == "Welcome.");
    CHECK(r.line().speaker_label == "Garde");

    DialogueRunner plain(compile(kLocalized)); // without a translator everything is as written
    REQUIRE(plain.start());
    CHECK(plain.line().text == "Halt!");
    CHECK(plain.line().speaker_label == "Guard");
}

TEST_CASE("dialogue: #id mistakes are reported (ADR-0415)") {
    auto empty = parse_dialogue("Guard: Halt! #id=\n");
    REQUIRE_FALSE(empty.ok());
    CHECK(empty.error().message.find("line 1") != std::string::npos);
    CHECK(empty.error().message.find("#id") != std::string::npos);
    CHECK_FALSE(parse_dialogue("* Go #id -> END\n").ok());

    std::vector<DialogueDiagnostic> warnings;
    auto dup = parse_dialogue("A: One. #id=same\nA: Two. #id=same\nA: One. #id=same2\nA: One. #id=same2\n", &warnings);
    REQUIRE(dup.ok());
    REQUIRE(warnings.size() == 1); // the same id on the same text is fine
    CHECK(warnings[0].line == 2);
    CHECK(warnings[0].message.find("#id=same") != std::string::npos);
}

TEST_CASE("dialogue: add_dialogue_strings fills a default-locale table without touching it (ADR-0416)") {
    auto d = compile(kLocalized);
    const auto strings = dialogue_strings(*d);

    auto fresh = add_dialogue_strings("", strings);
    REQUIRE(fresh.ok());
    CHECK(fresh->added == std::vector<std::string>{"gate.halt", "gate.business", "gate.traveller", "gate.pass", "gate.welcome",
                                                   "speaker.Guard"});
    auto parsed = json::parse(fresh->text);
    REQUIRE(parsed.ok());
    CHECK((*parsed)["strings"]["gate"]["halt"].as_string() == "Halt!");
    CHECK((*parsed)["strings"]["gate"]["business"].as_string() == "State your business, {name}.");
    CHECK((*parsed)["strings"]["speaker"]["Guard"].as_string() == "Guard");

    // existing nested or dotted entries stay as they are; a string in the way is a conflict
    auto merged = add_dialogue_strings(R"({"name": "English", "strings": {
        "gate": {"halt": "Stop right there!"}, "gate.business": "Why are you here?", "speaker": "oops"}})",
                                       strings);
    REQUIRE(merged.ok());
    CHECK(merged->added == std::vector<std::string>{"gate.traveller", "gate.pass", "gate.welcome"});
    CHECK(merged->conflicts == std::vector<std::string>{"speaker.Guard"});
    auto m = json::parse(merged->text);
    REQUIRE(m.ok());
    CHECK((*m)["name"].as_string() == "English");
    CHECK((*m)["strings"]["gate"]["halt"].as_string() == "Stop right there!");
    CHECK((*m)["strings"]["gate.business"].as_string() == "Why are you here?");
    CHECK((*m)["strings"]["gate"]["pass"].as_string() == "Show the pass.");

    auto again = add_dialogue_strings(fresh->text, strings);
    REQUIRE(again.ok());
    CHECK(again->added.empty());
    CHECK(again->text == fresh->text);

    auto no_speakers = add_dialogue_strings("", strings, false);
    REQUIRE(no_speakers.ok());
    CHECK(no_speakers->added.size() == 5);
    CHECK_FALSE(add_dialogue_strings("[1, 2]", strings).ok());
    CHECK_FALSE(add_dialogue_strings("{\"strings\": 3}", strings).ok());
    CHECK_FALSE(add_dialogue_strings("{ not json", strings).ok());
}

// ---- ADR-0481: content nested under choices ----------------------------------------------------

namespace {
constexpr std::string_view kNested = R"(Guard: What do you want?
* Ask about the town
    Guard: It's quiet.
    * Quiet?
        Guard: Too quiet.
        <<set worried = true>>
    * Good.
        <<event relieved>>
    Guard: Anything else?
* Ask for a job -> work
    <<set asked = true>>
    Guard: Let me think.
* Leave
Guard: Farewell.
-> END

# work
Guard: Mind the gate.
)";

// Plays `d` choosing `picks` in order; returns the spoken texts.
std::vector<std::string> play(const std::shared_ptr<const Dialogue>& d, std::vector<std::size_t> picks, DialogueRunner* out = nullptr) {
    DialogueRunner local(d);
    DialogueRunner& run = out ? *out : local;
    if (out) run.set_dialogue(d);
    run.start();
    std::vector<std::string> said;
    std::size_t next = 0;
    for (int guard = 0; guard < 100 && run.active(); ++guard) {
        if (run.state() == DialogueState::Line) {
            said.push_back(run.line().text);
            run.advance();
        } else if (run.state() == DialogueState::Choice) {
            REQUIRE(next < picks.size());
            REQUIRE(run.choose(picks[next++]));
        } else {
            run.update(1.0f);
        }
    }
    CHECK(next == picks.size());
    return said;
}
} // namespace

TEST_CASE("dialogue: lines indented under a choice play when it is picked (ADR-0481)") {
    const auto d = compile(kNested);
    using V = std::vector<std::string>;
    DialogueRunner run;
    CHECK(play(d, {0, 0}, &run) == V{"What do you want?", "It's quiet.", "Too quiet.", "Anything else?", "Farewell."});
    CHECK(dialogue_truthy(run.variable("worried")));
    DialogueRunner second;
    CHECK(play(d, {0, 1}, &second) == V{"What do you want?", "It's quiet.", "Anything else?", "Farewell."});
    CHECK(second.take_events() == std::vector<std::string>{"relieved"});
    CHECK_FALSE(dialogue_truthy(second.variable("worried")));
    // Leading commands still run on the pick; the content plays, then the choice's target.
    DialogueRunner third;
    CHECK(play(d, {1}, &third) == V{"What do you want?", "Let me think.", "Mind the gate."});
    CHECK(dialogue_truthy(third.variable("asked")));
    CHECK(third.visited("work"));
    // A choice without content skips every other choice's content.
    CHECK(play(d, {2}) == V{"What do you want?", "Farewell."});
}

TEST_CASE("dialogue: nested choices honour conditions, branches and jumps (ADR-0481)") {
    const auto d = compile(R"(* Knock
    <<if key>>
        : The door opens.
        -> inside
    <<endif>>
    * [if strong] Break it
        : Crash.
        -> inside
    * [if never] Hidden
* Walk away
: The end.
-> END
# inside
: Inside.
)");
    using V = std::vector<std::string>;
    // No key, not strong: the nested group offers only... nothing visible: it is passed over.
    CHECK(play(d, {0}) == V{"The end."});
    DialogueRunner strong;
    strong.set_variable("strong", true);
    strong.set_dialogue(d);
    strong.start();
    REQUIRE(strong.choose(0));
    REQUIRE(strong.state() == DialogueState::Choice);
    REQUIRE(strong.choices().size() == 1);
    CHECK(strong.choices()[0].text == "Break it");
    REQUIRE(strong.choose(0));
    CHECK(strong.line().text == "Crash.");
    strong.advance();
    CHECK(strong.line().text == "Inside.");
    DialogueRunner keyed;
    keyed.set_variable("key", true);
    CHECK(play(d, {0}, &keyed) == V{"The door opens.", "Inside."});
}

TEST_CASE("dialogue: old screenplays keep their meaning and bad nesting is an error (ADR-0481)") {
    // The gate scene (commands indented under a choice) still parses and runs as before.
    const auto gate = compile(kGate);
    DialogueRunner run(gate);
    run.set_variable("player_name", std::string("Ada"));
    run.start();
    run.advance();
    run.advance();
    REQUIRE(run.state() == DialogueState::Choice);
    REQUIRE(run.choose(1)); // "None of yours!" (the pass is hidden)
    CHECK(run.take_events() == std::vector<std::string>{"guard_insulted"});
    CHECK(run.line().text == "Watch your tongue.");
    // An <<if>> opened in a choice's content must close there.
    const auto bad = parse_dialogue("* A\n    <<if x>>\n    : x\n* B\n<<endif>>\n");
    REQUIRE_FALSE(bad);
    CHECK(bad.error().message.find("line 2") != std::string::npos);
    // Tabs count as four columns: a tab-indented line is content.
    const auto tabs = compile("* A\n\t: tabbed\n* B\n: after\n");
    CHECK(play(tabs, {0}) == std::vector<std::string>{"tabbed", "after"});
    CHECK(play(tabs, {1}) == std::vector<std::string>{"after"});
    // Ids inside nested content are listed in file order.
    const auto ids = compile("* A #id=a\n    : nested #id=n\n");
    const auto strings = dialogue_strings(*ids);
    REQUIRE(strings.size() == 2);
    CHECK(strings[0].id == "a");
    CHECK(strings[1].id == "n");
}

TEST_CASE("dialogue: assign_dialogue_ids tags lines and choices without an id (ADR-1175)") {
    const std::string src = "// The gate\r\n"
                            "Narrator: It is night.\r\n"
                            "# halt\n"
                            "Guard (angry): Halt! // shouted\n"
                            "Guard: Who goes there? #id=gate.halt.1\n"
                            "* I'm a traveller. -> friendly\n"
                            "* [if has_pass] Show room #2. -> pass  <<set showed = true>>\n"
                            "* Leave. #voice=vo/leave.ogg\n"
                            "  Guard: Off you go.\n"
                            "-> END\n"
                            "# friendly\n"
                            "Guard: Welcome, {player}. See https://example.com\n"
                            "-> END\n"
                            "# pass\n"
                            "<<wait 1>>\n"
                            "-> END";
    auto r = assign_dialogue_ids(src, "gate");
    if (!r) MESSAGE(r.error().message);
    REQUIRE(r);
    std::vector<std::string> ids;
    for (const auto& a : r->added) ids.push_back(a.id);
    CHECK(ids == std::vector<std::string>{"gate.start.1", "gate.halt.2", "gate.halt.3", "gate.halt.4", "gate.halt.5",
                                          "gate.halt.6", "gate.friendly.1"});
    CHECK(r->text.find("Narrator: It is night. #id=gate.start.1\r\n") != std::string::npos);
    CHECK(r->text.find("Guard (angry): Halt! #id=gate.halt.2 // shouted\n") != std::string::npos);
    CHECK(r->text.find("Guard: Who goes there? #id=gate.halt.1\n") != std::string::npos); // kept, and skipped
    CHECK(r->text.find("* I'm a traveller. #id=gate.halt.3 -> friendly\n") != std::string::npos);
    CHECK(r->text.find("* [if has_pass] Show room #2. #id=gate.halt.4 -> pass  <<set showed = true>>\n") != std::string::npos);
    CHECK(r->text.find("* Leave. #voice=vo/leave.ogg #id=gate.halt.5\n") != std::string::npos);
    CHECK(r->text.find("  Guard: Off you go. #id=gate.halt.6\n") != std::string::npos);
    CHECK(r->text.find("See https://example.com #id=gate.friendly.1\n-> END") != std::string::npos);
    CHECK(r->text.ends_with("<<wait 1>>\n-> END"));
    CHECK(r->added[0].speaker == "Narrator");
    CHECK(r->added[3].text == "Show room #2.");
    CHECK(r->added[3].choice);
    auto d = parse_dialogue(r->text);
    REQUIRE(d);
    CHECK(dialogue_strings(*d).size() == 8);

    // Running it again changes nothing.
    auto again = assign_dialogue_ids(r->text, "gate");
    REQUIRE(again);
    CHECK(again->added.empty());
    CHECK(again->text == r->text);

    // A used id that a new one would nest under or over is skipped.
    auto nested = assign_dialogue_ids("# a\nX: one #id=p.a.1.x\nX: two\n", "p");
    REQUIRE(nested);
    REQUIRE(nested->added.size() == 1);
    CHECK(nested->added[0].id == "p.a.2");

    CHECK_FALSE(assign_dialogue_ids("<<if x>>\n", "p"));    // does not parse
    CHECK_FALSE(assign_dialogue_ids("X: hi\n", "2bad"));   // not a prefix
    CHECK(dialogue_id_prefix("Gate Night-2") == "gate_night_2");
    CHECK(dialogue_id_prefix("01 intro") == "dlg_01_intro");
    CHECK(dialogue_id_prefix("***") == "dlg");
}

TEST_CASE("dialogue runner compiles each expression once and re-evaluates it with current values (ADR-1197)") {
    DialogueRunner r(compile(R"(# start
<<set n = 0>>
-> loop

# loop
<<set n += 1>>
Count {n * 2}
<<if n < 3>>
-> loop
<<endif>>
)"));
    int lookups = 0;
    r.set_resolver([&](std::string_view name) -> std::optional<DialogueValue> {
        if (name == "n") ++lookups; // never asked: n is a dialogue variable
        return std::nullopt;
    });
    REQUIRE(r.start());
    for (const char* want : {"Count 2", "Count 4", "Count 6"}) {
        REQUIRE(r.state() == DialogueState::Line);
        CHECK(r.line().text == want);
        r.advance();
    }
    CHECK(r.state() == DialogueState::Ended);
    CHECK(lookups == 0);
    CHECK(r.errors().empty());

    // A copy shares the compiled expressions and keeps its own variables.
    DialogueRunner copy = r;
    copy.set_variable("n", DialogueValue(10.0));
    CHECK(dialogue_to_string(r.variable("n")) == "3");
    CHECK(dialogue_to_string(copy.variable("n")) == "10");
}

TEST_CASE("dialogue: [once] choices disappear after they are picked (ADR-1237)") {
    const auto d = compile(R"(# hub
Guard: What now?
* [once] Ask about the town
    Guard: It's quiet.
    -> hub
* [once if has_pass] Show the pass #id=gate.pass -> pass
* [if true] [once] Ask about the king -> hub
* Leave
Guard: Farewell.

# pass
Guard: Very well.
-> hub
)");
    const auto texts = [](const DialogueRunner& r) {
        std::vector<std::string> t;
        for (const auto& c : r.choices()) t.push_back(c.text);
        return t;
    };
    using V = std::vector<std::string>;
    DialogueRunner run(d);
    run.set_variable("has_pass", true);
    REQUIRE(run.start());
    run.advance();
    REQUIRE(run.state() == DialogueState::Choice);
    CHECK(texts(run) == V{"Ask about the town", "Show the pass", "Ask about the king", "Leave"});
    REQUIRE(run.choose(0));
    CHECK(run.line().text == "It's quiet.");
    run.advance();
    run.advance(); // back at the hub
    CHECK(texts(run) == V{"Show the pass", "Ask about the king", "Leave"});
    REQUIRE(run.choose(0));
    run.advance(); // "Very well."
    run.advance();
    CHECK(texts(run) == V{"Ask about the king", "Leave"});
    // The state is in the variables: a new runner given them (a loaded save) remembers.
    CHECK(dialogue_truthy(run.variable("$once.hub.1")));
    CHECK(dialogue_truthy(run.variable("$once.gate.pass")));
    DialogueRunner later(d);
    later.set_variables(run.variables());
    REQUIRE(later.start());
    later.advance();
    CHECK(texts(later) == V{"Ask about the king", "Leave"});
    REQUIRE(later.choose(0));
    later.advance();
    CHECK(texts(later) == V{"Leave"});
    REQUIRE(later.choose(0));
    CHECK(later.line().text == "Farewell.");

    // A group whose choices are all used up continues after it, like an Ink fallback.
    const auto spent = compile("* [once] Hello\n: Hi.\n");
    DialogueRunner r2(spent);
    r2.set_variable("$once.start.1", true);
    REQUIRE(r2.start());
    CHECK(r2.state() == DialogueState::Line);
    CHECK(r2.line().text == "Hi.");

    // Mistakes.
    CHECK_FALSE(parse_dialogue("* [once] [once] Twice\n"));
    CHECK_FALSE(parse_dialogue("* [if a] [if b] Two\n"));
    CHECK_FALSE(parse_dialogue("* [once if a Missing\n"));
    CHECK_FALSE(parse_dialogue("<<set $once.hub.1 = false>>\n")); // writers cannot reach the hidden state
}

TEST_CASE("dialogue: [fallback] choices are taken when nothing else can be offered (ADR-1239)") {
    const auto d = compile(R"(# hub
Guard: What now?
* [once] Ask about the town -> hub
* [once if has_pass] Show the pass -> hub
* [fallback]
    <<set bored = true>>
    Guard: That's all I know.
Guard: Move along.
)");
    DialogueRunner run(d);
    REQUIRE(run.start());
    run.advance();
    REQUIRE(run.state() == DialogueState::Choice);
    REQUIRE(run.choices().size() == 1); // the fallback is never shown
    CHECK(run.choices()[0].text == "Ask about the town");
    REQUIRE(run.choose(0));
    run.advance(); // "What now?" again, and nothing is left to offer
    CHECK(run.state() == DialogueState::Line);
    CHECK(run.line().text == "That's all I know.");
    CHECK(dialogue_truthy(run.variable("bored")));
    run.advance();
    CHECK(run.line().text == "Move along.");

    // A fallback with a condition and a target; the first available one wins; one that is not
    // available leaves the conversation to continue past the group.
    const auto two = compile(R"(* [if false] Hidden
* [fallback] [if rich] -> shop
* [fallback] -> END
: Never.
# shop
: Welcome.
)");
    DialogueRunner a(two);
    a.set_variable("rich", true);
    REQUIRE(a.start());
    CHECK(a.line().text == "Welcome.");
    DialogueRunner b(two);
    b.start();
    CHECK(b.state() == DialogueState::Ended);
    const auto once = compile("* [fallback] [once]\n    : First time.\n: After.\n");
    DialogueRunner c(once);
    c.start();
    CHECK(c.line().text == "First time.");
    DialogueRunner c2(once);
    c2.set_variables(c.variables());
    c2.start();
    CHECK(c2.line().text == "After.");

    // Fallbacks have no text, so --assign-ids skips them.
    auto ids = assign_dialogue_ids("* [if false] Hidden\n* [fallback] -> END\n", "f");
    REQUIRE(ids);
    REQUIRE(ids->added.size() == 1);
    CHECK(ids->added[0].text == "Hidden");
    CHECK_FALSE(parse_dialogue("* [fallback] Shown? -> END\n"));
    CHECK_FALSE(parse_dialogue("* [fallback] #id=x -> END\n"));
    CHECK_FALSE(parse_dialogue("* [fallback] [fallback] -> END\n"));
    CHECK_FALSE(parse_dialogue("* -> END\n")); // a shown choice still needs text
}

TEST_CASE("dialogue: string ids deeper than a string table can load are rejected (ADR-1330)") {
    std::string deep = "a";
    for (int i = 0; i < 100000; ++i) deep += ".a";
    auto parsed = parse_dialogue("Guard: Halt! #id=" + deep + "\n");
    CHECK_FALSE(parsed.ok());
    if (!parsed.ok()) CHECK(parsed.error().message.find("dot-separated parts") != std::string::npos);
    CHECK(parse_dialogue("Guard: Halt! #id=a.b.c.d.e.f.g.h.i.j.k.l.m.n.o.p\n").ok()); // 16 parts

    // Ids that bypass the parser (or a speaker named with dots) become conflicts, not a table
    // nested 100 000 levels deep.
    std::vector<DialogueString> strings(1);
    strings[0].id = deep;
    strings[0].text = "Halt!";
    auto update = add_dialogue_strings("", strings, false);
    REQUIRE(update.ok());
    CHECK(update->added.empty());
    CHECK(update->conflicts.size() == 1);
}

TEST_CASE("dialogue: rename_dialogue_id renames #id tags of lines and choices only (ADR-1487)") {
    const std::string src = "# halt\r\n"
                            "Guard: Halt! #id=gate.halt // a #id=gate.halt in a comment\r\n"
                            "Guard: Who? #id=gate.halt.more\n"
                            "* Show it. #id=gate.halt -> pass\n"
                            "Narrator: The sign reads #id=gate.halt.\n"
                            "-> END\n"
                            "# pass\n"
                            "-> END";
    std::size_t n = 0;
    const std::string out = rename_dialogue_id(src, "gate.halt", "gate.stop", &n);
    CHECK(n == 2);
    CHECK(out.find("Guard: Halt! #id=gate.stop // a #id=gate.halt in a comment\r\n") != std::string::npos);
    CHECK(out.find("#id=gate.halt.more\n") != std::string::npos); // another key
    CHECK(out.find("* Show it. #id=gate.stop -> pass\n") != std::string::npos);
    CHECK(out.find("The sign reads #id=gate.halt.\n") != std::string::npos); // text, not a tag
    CHECK(out.size() == src.size()); // nothing else changed
    // Unknown keys and screenplays that do not parse are left alone.
    CHECK(rename_dialogue_id(src, "gate.none", "x", &n) == src);
    CHECK(n == 0);
    const std::string broken = "* [if Show #id=gate.halt\n";
    CHECK(rename_dialogue_id(broken, "gate.halt", "x", &n) == broken);
    CHECK(n == 0);
}
