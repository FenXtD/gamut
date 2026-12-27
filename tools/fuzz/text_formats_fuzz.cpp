// SPDX-License-Identifier: Apache-2.0
// Mutation fuzzing of the designer-authored text formats under AddressSanitizer and UBSan
// (ADR-1336): dialogue (.vdlg), data tables (.vtable) and their CSV reader, curves (.vcurve),
// string-table exchange sheets (CSV, gettext PO, XLIFF) and input bindings. Built and run by
// tools/fuzz/run.sh; usage: text_formats_fuzz <iterations per seed> <seed>.
#include "gamut/gameplay/curve.hpp"
#include "gamut/gameplay/data_table.hpp"
#include "gamut/gameplay/dialogue.hpp"
#include "gamut/gameplay/input_map.hpp"
#include "gamut/gameui/localization_exchange.hpp"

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

bool run_dialogue(std::string_view s) {
    std::vector<gameplay::DialogueDiagnostic> warnings;
    return gameplay::parse_dialogue(s, &warnings).ok();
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

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fputs("usage: text_formats_fuzz <iterations> <seed>\n", stderr);
        return 64;
    }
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
         {"id,name,damage:int,speed:number,two_handed:bool,icon:asset\nsword,Short Sword,12,1.5,false,textures/icons/sword.png\n"
          "axe,\"Battle, \"\"Axe\"\"\",20,0.8,true,textures/icons/axe.png\r\nbow,,,,yes,\n",
          "\xEF\xBB\xBFkey,v:number\na,1e38\nb,-0\n\"c\nd\",2\n"},
         run_table},
        {"curve",
         {R"({"format": "gamut.curve", "version": 1, "channels": [{"name": "value", "pre": "clamp", "post": "loop",
  "keys": [{"t": 0, "v": 0}, {"t": 1, "v": 10, "interp": "linear"}, {"t": 2, "v": 4, "tangent": "broken", "in": -3, "out": 0}]},
  {"name": "g", "pre": "pingpong", "post": "offset", "keys": [{"t": -1, "v": 2, "interp": "constant"}, {"t": 3, "v": 1, "tangent": "flat"}]}]})"},
         run_curve},
        {"sheets",
         {"\xEF\xBB\xBFkey,note,en,fr\r\nmenu.play,Main menu,Play,Jouer\r\ncoins.one,,\"1 coin\",\"1 pi\xC3\xA8\x63\x65\"\r\n",
          "key;de;es\nhello;Hallo;Hola\n",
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
        {"binding", {"Space", "LeftShift", "Mouse2", "Pad.South", "Pad.LeftX+", "Pad.RightTrigger"}, run_binding},
    };
    const char* toks[] = {" ", "\n", "\r\n", "\"", ",", ";", "<", ">", "&", "#", "->", "<<", ">>", "{", "}", "[", "]",
                          "(", ")", "!", "-", "1e39", "nan", "-1", "999999999999", "\\", "\xC3", "\xFF", ":", "*", "msgstr[",
                          "<![CDATA[", "&#x110000;", "<<if", "<<endif>>", "\t", "0"};
    constexpr std::size_t kToks = sizeof(toks) / sizeof(toks[0]);
    std::mt19937 rng(static_cast<unsigned>(std::strtol(argv[2], nullptr, 10)));
    const long n = std::strtol(argv[1], nullptr, 10);
    for (const auto& t : targets) {
        for (const auto& seed : t.seeds) {
            if (!t.run(seed)) std::fprintf(stderr, "text_formats_fuzz: a %s seed does not parse\n", t.name);
            for (long k = 0; k < n; ++k) {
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
                t.run(s);
            }
        }
        std::printf("text_formats_fuzz: %s ok\n", t.name);
    }
}
