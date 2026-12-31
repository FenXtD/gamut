// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the designer-authored text formats under AddressSanitizer and UBSan
// (ADR-1336): dialogue (.vdlg), data tables (.vtable) and their CSV reader, curves (.vcurve),
// string-table exchange sheets (CSV, gettext PO, XLIFF), input bindings and UiText rich-text
// markup, and Find in Files regular expressions (ADR-1455). Dialogues that parse are also played through DialogueRunner from every section, with
// choices, waits and variables driven by a hash of the input (ADR-1351). Built and run by
// tools/fuzz/run.sh; usage: text_formats_fuzz <iterations per seed> <seed>, or
// text_formats_fuzz --replay <target> <file> (tools/fuzz/fuzz_harness.hpp).
#include "gamut/core/text_search.hpp"
#include "gamut/gameplay/curve.hpp"
#include "gamut/gameplay/data_table.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/gameplay/input_map.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization_exchange.hpp"
#include "fuzz_harness.hpp"

#include <cmath>
#include <memory>

#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

using namespace gamut;

namespace {

struct Target {
    const char* name;
    std::vector<std::string> seeds;
    bool (*run)(std::string_view); // true when the input parsed
};

// Plays a parsed dialogue from each section (at most a few) until it ends or a step budget runs
// out, so the runner sees whatever the mutated program contains: jumps past the end, empty
// choices, expressions on unset or mistyped variables, waits of any length.
std::size_t g_lines_played = 0, g_choices_made = 0;

void play_dialogue(const std::shared_ptr<const gameplay::Dialogue>& d, std::uint64_t h) {
    const auto next = [&h] {
        h ^= h >> 33;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 29;
        return h;
    };
    gameplay::DialogueRunner r(d);
    r.set_resolver([&](std::string_view name) -> std::optional<gameplay::DialogueValue> {
        if (name.size() % 3 == 0) return std::nullopt;
        if (name.size() % 3 == 1) return gameplay::DialogueValue(static_cast<double>(name.size()));
        return gameplay::DialogueValue(std::string(name));
    });
    r.set_translator([](std::string_view id) -> std::optional<std::string> {
        if (id.empty() || id.size() % 2) return std::nullopt;
        return std::string(id) + " {x}";
    });
    const std::size_t sections = std::min<std::size_t>(d->sections.size(), 4);
    for (std::size_t si = 0; si <= sections; ++si) {
        const bool started = si == sections ? r.start() : r.start(d->sections[si].name);
        if (!started) continue;
        for (int step = 0; step < 64 && r.active(); ++step) {
            switch (r.state()) {
            case gameplay::DialogueState::Line:
                (void)r.line().text.size();
                ++g_lines_played;
                if (next() % 16 == 0) r.set_variable("x", gameplay::DialogueValue(static_cast<double>(next() % 7) - 3));
                r.advance();
                break;
            case gameplay::DialogueState::Choice: {
                const std::size_t n = r.choices().size();
                // Mostly a valid pick, sometimes out of range (must be refused).
                if (r.choose(n && next() % 8 ? next() % n : n + next() % 3)) ++g_choices_made;
                if (next() % 32 == 0) r.stop();
                break;
            }
            case gameplay::DialogueState::Waiting: {
                const float dts[] = {0.0f, 0.016f, 1.0f, 1e9f, -1.0f, std::nanf("")};
                (void)r.update(dts[next() % 6]);
                break;
            }
            default: break;
            }
            (void)r.take_events();
        }
        (void)r.errors().size();
        for (const auto& [name, value] : r.variables()) (void)r.variable(name);
    }
    (void)r.visited("start");
}

std::uint64_t hash_of(std::string_view s) {
    std::uint64_t h = 1469598103934665603ULL;
    for (const unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
    return h;
}

bool run_dialogue(std::string_view s) {
    std::vector<gameplay::DialogueDiagnostic> warnings;
    auto d = gameplay::parse_dialogue(s, &warnings);
    if (!d.ok()) return false;
    play_dialogue(std::make_shared<const gameplay::Dialogue>(std::move(d).value()), hash_of(s));
    return true;
}
bool run_table(std::string_view s) {
    const bool ok = gameplay::parse_data_table(s, "fuzz.vtable").ok();
    std::vector<std::size_t> lines;
    (void)gameplay::parse_csv(s, &lines);
    return ok;
}
bool run_curve(std::string_view s) {
    auto c = gameplay::parse_curve(s, "fuzz.vcurve");
    if (!c) return false;
    for (const auto& ch : c->channels) {
        for (float t : {-1e30f, -1.0f, 0.0f, 0.37f, 1.0f, 7.5f, 1e30f, std::numeric_limits<float>::quiet_NaN()})
            (void)ch.evaluate(t);
        for (std::size_t i = 0; i < ch.keys.size(); ++i) (void)ch.slopes(i);
    }
    // A parsed curve writes back to text that parses to the same curve.
    const std::string written = gameplay::write_curve(*c);
    auto again = gameplay::parse_curve(written, "fuzz.vcurve");
    if (!again || !(*again == *c)) {
        std::fprintf(stderr, "text_formats_fuzz: curve did not round-trip (%s)\n--- input\n%.*s\n--- written\n%s\n",
                     again ? "different curve" : again.error().message.c_str(), static_cast<int>(s.size()), s.data(),
                     written.c_str());
        std::abort();
    }
    return true;
}
bool run_sheets(std::string_view s) {
    bool ok = gameui::parse_strings_csv(s).ok();
    ok = gameui::parse_strings_po(s, "fr").ok() || ok;
    (void)gameui::parse_strings_po(s);
    ok = gameui::parse_strings_xliff(s).ok() || ok;
    return ok;
}
bool run_binding(std::string_view s) { return gameplay::parse_binding(s).ok(); }

// Rich text never fails; the runs must cover only text from the input (markup removed) and
// carry finite, in-range colours.
bool run_rich_text(std::string_view s) {
    const math::Color base{0.9f, 0.8f, 0.7f, 1.0f};
    std::size_t total = 0;
    for (const float opacity : {1.0f, 0.5f, 0.0f}) {
        total = 0;
        for (const auto& run : gameui::parse_rich_text(s, base, opacity < 0.75f, opacity)) {
            total += run.text.size();
            const math::Color c = run.color;
            if (!(c.r >= 0 && c.r <= 1 && c.g >= 0 && c.g <= 1 && c.b >= 0 && c.b <= 1 && c.a >= 0 && c.a <= 1)) {
                std::fprintf(stderr, "text_formats_fuzz: rich text colour out of range\n");
                std::abort();
            }
        }
        if (total > s.size()) {
            std::fprintf(stderr, "text_formats_fuzz: rich text runs longer than the input\n");
            std::abort();
        }
    }
    return true;
}

// A Find in Files regular expression (ADR-1455), with and without Match Case, over a line of
// mixed scripts: every match must lie inside the line. Patterns are
// cut to 64 bytes so std::regex's backtracking stays short.
bool run_regex(std::string_view s) {
    static constexpr std::string_view kLine = "Grüße, ΣΟΦΊΑ café 日本語 \xE2\x84\xAA 9 [x] a.b ÉCOLE 😀 end";
    bool parsed = false;
    for (const bool match_case : {false, true}) {
        text_search::Options o;
        o.query = std::string(s.substr(0, 64));
        o.regex = true;
        o.match_case = match_case;
        auto r = text_search::find_in_text(kLine, o);
        if (!r) continue;
        parsed = true;
        for (const auto& m : r.value()) {
            const std::size_t at = m.column - 1;
            if (m.column == 0 || at + m.length > kLine.size()) {
                std::fprintf(stderr, "text_formats_fuzz: regex match outside the line\n");
                std::abort();
            }
        }
    }
    return parsed;
}

} // namespace

int main(int argc, char** argv) {
    fuzz::Harness h("text_formats_fuzz", argc, argv);
    const std::vector<Target> targets = {
        {"dialogue",
         {"// gate\n# start\nGuard (angry): Halt! Who goes there?\nGuard: State your business, {player_name}.\n"
          "* I'm a traveller. -> friendly\n* [if has_pass] Show the pass. -> pass  <<set showed_pass = true>>\n"
          "* None of yours! -> angry\n    <<set rudeness += 1>>\n    <<event guard_insulted>>\n\n# friendly\n"
          "Guard (smile): Welcome. #voice=vo/w.ogg #camera=close\n<<set met = true>>\n-> END\n\n# pass\n-> friendly\n\n"
          "# angry\n<<if rudeness >= 2 && !(met || x < -3)>>\nGuard: Guards!\n<<elseif rudeness == 1>>\nGuard: Hm.\n<<else>>\n"
          "Guard: Go.\n<<endif>>\n-> END\n"},
         run_dialogue},
        {"table",
         // NOLINTNEXTLINE(bugprone-suspicious-missing-comma): one CSV seed split over two lines
         {"id,name,damage:int,speed:number,two_handed:bool,icon:asset\nsword,Short Sword,12,1.5,false,textures/icons/sword.png\n"
          "axe,\"Battle, \"\"Axe\"\"\",20,0.8,true,textures/icons/axe.png\r\nbow,,,,yes,\n",
          "\xEF\xBB\xBFkey,v:number\na,1e38\nb,-0\n\"c\nd\",2\n",
          "id,xp:numbers,at:vec3,tags:list\nl1,\"0, 100, 250\",1;2;3,a; b\nl2,,,\n",
          "id,glow:rgba,tint:color\nlamp,#FFCC0080,#FFCC00\nhdr,2;1;0;0.5,1;1;1\n",
          "id,path:vec3_list,area:vec2_list\nr,\"0;0;0 | 1,2,3\",0;0|1;1\nnone,,\n",
          "id,parent:base,hp:int\na,,5\nb,a,\nc,b,7\n"},
         run_table},
        {"curve",
         {R"({"format": "gamut.curve", "version": 1, "channels": [{"name": "value", "pre": "clamp", "post": "loop",
  "keys": [{"t": 0, "v": 0}, {"t": 1, "v": 10, "interp": "linear"}, {"t": 2, "v": 4, "tangent": "broken", "in": -3, "out": 0}]},
  {"name": "g", "pre": "pingpong", "post": "offset", "keys": [{"t": -1, "v": 2, "interp": "constant"}, {"t": 3, "v": 1, "tangent": "flat"}]}]})",
          R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "ease_out_bounce"}, {"t": 1, "v": 5, "interp": "ease_in_out_back"}, {"t": 2, "v": 1}]}]})",
          R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "steps", "steps": 4, "jump": "both"}, {"t": 1, "v": 5, "interp": "cubic_bezier", "bezier": [0.3, -0.4, 0.7, 1.6]}, {"t": 2, "v": 1}]}]})",
          R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "points", "points": [[0, 0], [0.5, 0.8], [0.5, 0.2], [1, 1]]}, {"t": 1, "v": 5, "interp": "spring", "spring": [0.3, 3]}, {"t": 2, "v": 1}]}]})",
          R"({"channels": [{"keys": [{"t": 0, "v": 0, "interp": "ease_in_out_back", "overshoot": 3}, {"t": 1, "v": 5, "interp": "ease_out_elastic", "elastic": [2.5, 0.2]}, {"t": 2, "v": 1}]}]})"},
         run_curve},
        {"sheets",
         {"\xEF\xBB\xBFkey,note,en,fr\r\nmenu.play,Main menu,Play,Jouer\r\ncoins.one,,\"1 coin\",\"1 pi\xC3\xA8\x63\x65\"\r\n",
          "key;de;es\nhello;Hallo;Hola\n",
          // NOLINTNEXTLINE(bugprone-suspicious-missing-comma): one PO file, split over several lines on purpose
          "msgid \"\"\nmsgstr \"\"\n\"Language: fr\\n\"\n\"Content-Type: text/plain; charset=UTF-8\\n\"\n"
          "\"Plural-Forms: nplurals=2; plural=(n > 1);\\n\"\n\n#. note\nmsgctxt \"menu.play\"\nmsgid \"Play\"\nmsgstr \"Jouer\"\n\n"
          "#, fuzzy\nmsgctxt \"a\"\nmsgid \"A\"\nmsgstr \"B\"\n\nmsgctxt \"coins\"\nmsgid \"coin\"\nmsgid_plural \"coins\"\n"
          "msgstr[0] \"pi\\tece\"\nmsgstr[1] \"pi\\\"eces\"\n\n#~ msgid \"old\"\n",
          "<?xml version=\"1.0\"?>\n<xliff version=\"1.2\"><file source-language=\"en\" target-language=\"de\"><body>"
          "<trans-unit id=\"menu.play\"><source>Play</source><target>Spie<g id=\"1\">len</g> &amp; &#x41;</target>"
          "<note>n</note></trans-unit><trans-unit id=\"x\"><source>X</source><target state=\"new\"/></trans-unit></body></file></xliff>",
          "<xliff version=\"2.0\" srcLang=\"en\" trgLang=\"ja\"><file id=\"f\"><unit id=\"k\"><segment state=\"final\">"
          "<source>A</source><target>B<pc id=\"1\">C</pc><ph id=\"2\"/></target></segment></unit></file></xliff>"},
         run_sheets},
        {"rich_text",
         {"Press <b>E</b> to <color=#ff8800>open</color> the <i>door</i>, <u>now</u> <s>later</s>.",
          "<color=#4af>Blue <b>bold <color=#ff000080>red</color> still blue</b></color> plain &lt;b&gt; <size=20>x</size>",
          "<color=red>named</color> <color=#12>short</color> </b></i> <b><b><i>nested"},
         run_rich_text},
        {"regex", {"caf[é]", "[À-ÿ]+", "[^é]{2}", "^.{4}", "[α-ω]+\\s", "[一-龥]", "(ü)[a-z]+", "[é^\\]-]"}, run_regex},
        {"binding", {"Space", "LeftShift", "Mouse2", "Pad.South", "Pad.LeftX+", "Pad.RightTrigger"}, run_binding},
    };
    const char* toks[] = {" ", "\n", "\r\n", "\"", ",", ";", "<", ">", "&", "#", "->", "<<", ">>", "{", "}", "[", "]",
                          "(", ")", "!", "-", "1e39", "nan", "-1", "999999999999", "\\", "\xC3", "\xFF", ":", "*", "msgstr[",
                          "<![CDATA[", "&#x110000;", "<<if", "<<endif>>", "\t", "0"};
    constexpr std::size_t kToks = sizeof(toks) / sizeof(toks[0]);
    if (h.replaying()) {
        for (const auto& t : targets)
            if (h.replay_target() == t.name) {
                std::printf("text_formats_fuzz: replay %s, %s\n", t.name, t.run(h.replay_data()) ? "parsed" : "rejected");
                return 0;
            }
        std::fprintf(stderr, "text_formats_fuzz: no target %.*s\n", static_cast<int>(h.replay_target().size()), h.replay_target().data());
        return 2;
    }
    std::mt19937 rng(static_cast<unsigned>(h.seed()));
    const long n = h.iterations();
    for (const auto& t : targets) {
        for (const auto& seed : t.seeds) {
            h.input(t.name, seed);
            if (!t.run(seed)) std::fprintf(stderr, "text_formats_fuzz: a %s seed does not parse\n", t.name);
            for (long k = 0; k < n && !h.time_up(); ++k) {
                std::string s = seed;
                for (int f = 0, m = 1 + static_cast<int>(rng() % 8); f < m; ++f) {
                    const std::size_t at = rng() % s.size();
                    switch (rng() % 5) {
                    case 0: s[at] = static_cast<char>(rng()); break;
                    case 1: s.insert(at, toks[rng() % kToks]); break;
                    case 2: s.erase(at, 1 + rng() % 8); break;
                    case 3: s.insert(at, s.substr(rng() % s.size(), 1 + rng() % 32)); break; // duplicate a span
                    default: s.resize(at + 1); break;                                         // truncate
                    }
                    if (s.empty()) s = "#";
                }
                h.input(t.name, s);
                t.run(s);
            }
        }
        if (std::string_view(t.name) == "dialogue")
            std::printf("text_formats_fuzz: dialogue ok (%zu lines played, %zu choices made)\n", g_lines_played, g_choices_made);
        else
            std::printf("text_formats_fuzz: %s ok\n", t.name);
    }
}
