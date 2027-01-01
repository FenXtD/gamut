// SPDX-License-Identifier: Apache-2.0
// Studio shortcut map (ADR-0582): chord text, defaults, conflicts and preferences JSON.
#include "doctest.h"
#include "gamut/editor/shortcuts.hpp"

#include <ostream> // doctest prints std::string_view through it (MSVC 14.52)

using namespace gamut;
using namespace gamut::editor;

TEST_CASE("shortcuts: chords parse and format (ADR-0582)") {
    auto c = parse_chord("ctrl+shift+p");
    REQUIRE(c);
    CHECK(c->ctrl);
    CHECK(c->shift);
    CHECK_FALSE(c->alt);
    CHECK(c->key == "P");
    CHECK(format_chord(*c) == "Ctrl+Shift+P");
    CHECK(parse_chord("Ctrl+=")->key == "Equal");
    CHECK(format_chord(*parse_chord("Ctrl+=")) == "Ctrl+=");
    CHECK(parse_chord("Ctrl++")->key == "Equal");
    CHECK(parse_chord("Ctrl+Keypad+")->key == "KeypadAdd");
    CHECK(format_chord(*parse_chord("Ctrl+Keypad-")) == "Ctrl+Keypad-");
    CHECK(parse_chord("Alt+Shift+F5")->alt);
    CHECK(parse_chord("F1")->key == "F1");
    CHECK(format_chord(*parse_chord("Shift+Alt+Ctrl+x")) == "Ctrl+Shift+Alt+X"); // canonical order
    CHECK_FALSE(parse_chord(""));
    CHECK_FALSE(parse_chord("Ctrl+"));
    CHECK_FALSE(parse_chord("Ctrl+Two Words"));
    CHECK(format_chord(KeyChord{}).empty());
}

TEST_CASE("shortcuts: every action has an id, a valid default and no default conflicts (ADR-0582)") {
    ShortcutMap m;
    for (int i = 0; i < static_cast<int>(ShortcutAction::Count); ++i) {
        const auto a = static_cast<ShortcutAction>(i);
        const ShortcutInfo& s = shortcut_info(a);
        CAPTURE(s.id);
        CHECK(s.action == a);
        CHECK(shortcut_by_id(s.id) == a);
        CHECK(parse_chord(s.primary));
        CHECK(m.is_default(a));
        CHECK_FALSE(m.label(a).empty());
    }
    CHECK(m.conflicts().empty());
    CHECK(m.label(ShortcutAction::Redo) == "Ctrl+Y");
    CHECK(format_chord(m.bindings(ShortcutAction::Redo)[1]) == "Ctrl+Shift+Z");
    CHECK_FALSE(shortcut_by_id("nope"));
}

TEST_CASE("shortcuts: rebinding, conflicts and preferences round trip (ADR-0582)") {
    ShortcutMap m;
    m.set(ShortcutAction::Duplicate, 0, *parse_chord("Ctrl+Z")); // clashes with Undo
    const auto clash = m.conflicts();
    REQUIRE(clash.size() == 2);
    CHECK(clash[0] == ShortcutAction::Undo);
    CHECK(clash[1] == ShortcutAction::Duplicate);
    CHECK(m.actions_for(*parse_chord("Ctrl+Z")).size() == 2);
    m.set(ShortcutAction::Duplicate, 0, *parse_chord("Ctrl+Shift+D"));
    m.set(ShortcutAction::Help, 0, {}); // unbound
    CHECK(m.conflicts().empty());
    CHECK(m.label(ShortcutAction::Help).empty());

    const json::Value saved = m.to_json();
    CHECK(saved.size() == 2); // only the changed actions
    ShortcutMap back;
    back.from_json(saved);
    CHECK(back.label(ShortcutAction::Duplicate) == "Ctrl+Shift+D");
    CHECK(back.bindings(ShortcutAction::Help)[0].empty());
    CHECK(back.is_default(ShortcutAction::Undo));

    // Bad entries are ignored; the rest still load.
    auto doc = json::parse(R"({"undo": ["Ctrl+", ""], "bogus": ["Ctrl+Q"], "save": ["Ctrl+Alt+S"]})");
    REQUIRE(doc);
    ShortcutMap loaded;
    loaded.from_json(*doc);
    CHECK(loaded.is_default(ShortcutAction::Undo));
    CHECK(loaded.label(ShortcutAction::Save) == "Ctrl+Alt+S");

    back.reset(ShortcutAction::Duplicate);
    CHECK(back.is_default(ShortcutAction::Duplicate));
    back.reset_all();
    CHECK(back.to_json().size() == 0);
}

TEST_CASE("shortcuts: keymap presets, export and import (ADR-1177)") {
    REQUIRE(keymap_presets().size() >= 5);
    for (const KeymapPreset& p : keymap_presets()) {
        auto m = keymap_preset(p.id);
        REQUIRE(m);
        CHECK_MESSAGE(m->conflicts().empty(), p.id); // presets never bind one chord twice
    }
    CHECK_FALSE(keymap_preset("emacs"));
    const ShortcutMap gamut_defaults = *keymap_preset("gamut");
    for (int i = 0; i < static_cast<int>(ShortcutAction::Count); ++i) CHECK(gamut_defaults.is_default(static_cast<ShortcutAction>(i)));
    const ShortcutMap blender = *keymap_preset("blender");
    CHECK(blender.label(ShortcutAction::GizmoMove) == "G");
    CHECK(format_chord(blender.bindings(ShortcutAction::Duplicate)[0]) == "Shift+D");
    CHECK(format_chord(blender.bindings(ShortcutAction::FrameSelected)[0]) == "Keypad.");
    CHECK(parse_chord("Keypad.")->key == "KeypadDecimal");
    CHECK(format_chord(keymap_preset("unreal")->bindings(ShortcutAction::GizmoSpace)[0]) == "Ctrl+`");

    // Export lists every action; importing it gives the same map back.
    const std::string text = keymap_to_text(blender, "My Blender");
    CHECK(text.find("\"format\": \"gamut.keymap\"") != std::string::npos);
    CHECK(text.find("\"find_in_files\"") != std::string::npos); // defaults are written too
    auto back = keymap_from_text(text);
    REQUIRE(back);
    CHECK(back->name == "My Blender");
    CHECK(back->skipped.empty());
    for (int i = 0; i < static_cast<int>(ShortcutAction::Count); ++i) {
        const auto a = static_cast<ShortcutAction>(i);
        CHECK(back->map.bindings(a) == blender.bindings(a));
    }

    // Partial files keep the defaults; bad entries are skipped by name.
    auto partial = keymap_from_text(R"({"format": "gamut.keymap", "version": 1, "bindings": {
        "save": ["Ctrl+Alt+S"], "nope": ["X"], "undo": ["Ctrl+"], "redo": "Ctrl+Y", "delete": [1]}})");
    REQUIRE(partial);
    CHECK(partial->map.label(ShortcutAction::Save) == "Ctrl+Alt+S");
    CHECK(partial->map.is_default(ShortcutAction::Undo));
    CHECK(partial->map.is_default(ShortcutAction::Redo));
    CHECK(partial->map.is_default(ShortcutAction::Delete));
    REQUIRE(partial->skipped.size() == 4);
    CHECK(partial->skipped[0] == "unknown command 'nope'");
    CHECK(partial->skipped[1] == "'undo': cannot read 'Ctrl+'");

    // studio_preferences.json itself can be imported.
    auto prefs = keymap_from_text(R"({"theme": "dark", "shortcuts": {"help": ["F12", ""]}})");
    REQUIRE(prefs);
    CHECK(prefs->map.label(ShortcutAction::Help) == "F12");
    CHECK_FALSE(keymap_from_text("[]"));
    CHECK_FALSE(keymap_from_text(R"({"format": "vscode.keybindings"})"));
    CHECK_FALSE(keymap_from_text(R"({"format": "gamut.keymap", "version": 2, "bindings": {}})"));
    CHECK_FALSE(keymap_from_text(R"({"format": "gamut.keymap", "version": 1})"));
}

TEST_CASE("shortcuts: help text shows the current keys (ADR-1178)") {
    ShortcutMap m;
    const ShortcutAction palette[] = {ShortcutAction::CommandPalette};
    CHECK(shortcut_keys_text(m, palette) == "Ctrl+Shift+P or F1");
    const ShortcutAction tools[] = {ShortcutAction::GizmoMove, ShortcutAction::GizmoRotate, ShortcutAction::GizmoScale};
    CHECK(shortcut_keys_text(m, tools) == "W / E / R");
    m.set(ShortcutAction::GizmoMove, 0, *parse_chord("G"));
    CHECK(shortcut_keys_text(m, tools) == "G / E / R");
    m.set(ShortcutAction::CommandPalette, 0, {});
    CHECK(shortcut_keys_text(m, palette) == "F1");
    m.set(ShortcutAction::CommandPalette, 1, {});
    CHECK(shortcut_keys_text(m, palette) == "(none)");
}

TEST_CASE("shortcuts: guide prose uses the current keys (ADR-1179)") {
    ShortcutMap m;
    const std::string text = "Press Ctrl+S to save. Ctrl+Shift+P or F1 searches; F frames; File > Delete; Ctrl+Z undoes.";
    CHECK(with_current_keys(text, m) == text);
    m.set(ShortcutAction::Save, 0, *parse_chord("Ctrl+Alt+S"));
    m.set(ShortcutAction::CommandPalette, 0, *parse_chord("F3"));
    m.set(ShortcutAction::FrameSelected, 0, *parse_chord("KeypadDecimal"));
    m.set(ShortcutAction::Undo, 0, {});
    m.set(ShortcutAction::Undo, 1, {});
    CHECK(with_current_keys(text, m) == "Press Ctrl+Alt+S to save. F3 or F1 searches; F frames; File > Delete; (no key) undoes.");
    // Swapped chords are rewritten once, not chained.
    ShortcutMap swap;
    swap.set(ShortcutAction::Save, 0, *parse_chord("Ctrl+P"));
    swap.set(ShortcutAction::PlayStop, 0, *parse_chord("Ctrl+S"));
    CHECK(with_current_keys("Ctrl+S saves, Ctrl+P plays", swap) == "Ctrl+P saves, Ctrl+S plays");
    CHECK(with_current_keys("Ctrl+Shift+P", swap) == "Ctrl+Shift+P"); // no partial match of Ctrl+P
}

TEST_CASE("shortcuts: moving a chord off other commands (ADR-1180)") {
    ShortcutMap m;
    const KeyChord ctrl_d = *parse_chord("Ctrl+D");
    auto taken = m.assign_exclusive(ShortcutAction::Save, 1, ctrl_d);
    REQUIRE(taken.size() == 1);
    CHECK(taken[0] == ShortcutAction::Duplicate);
    CHECK(m.bindings(ShortcutAction::Save)[1] == ctrl_d);
    CHECK(m.bindings(ShortcutAction::Save)[0] == *parse_chord("Ctrl+S"));
    CHECK(m.bindings(ShortcutAction::Duplicate)[0].empty());
    CHECK(m.conflicts().empty());
    // The same chord in the action's other slot is dropped too, so it is not listed twice.
    taken = m.assign_exclusive(ShortcutAction::Save, 0, ctrl_d);
    CHECK(taken.empty());
    CHECK(m.bindings(ShortcutAction::Save)[0] == ctrl_d);
    CHECK(m.bindings(ShortcutAction::Save)[1].empty());
    CHECK(m.assign_exclusive(ShortcutAction::Count, 0, ctrl_d).empty());
}
