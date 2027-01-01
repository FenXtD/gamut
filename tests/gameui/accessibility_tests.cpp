// SPDX-License-Identifier: Apache-2.0
// Game accessibility kit (ADR-0609): text scale, subtitles, colour-vision filters, high contrast,
// spoken names and focus announcements.
#include "gamut/gameui/accessibility.hpp"
#include "gamut/gameui/gameui.hpp"

#include <doctest.h>

#include <algorithm>
#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::gameui;
using scene::Entity;
using scene::Scene;

namespace {

Entity make_canvas(Scene& s) {
    const Entity c = s.create("Canvas");
    s.world().add<UiCanvasComponent>(c);
    return c;
}

Entity make_element(Scene& s, Entity parent, const char* name, math::Vec2 pos, math::Vec2 size) {
    const Entity e = s.create(name, parent);
    UiRectComponent r;
    r.anchor_min = r.anchor_max = {0, 0};
    r.pivot = {0, 0};
    r.position = pos;
    r.size = size;
    s.world().add<UiRectComponent>(e, r);
    return e;
}

const DrawItem* find_text(const std::vector<DrawItem>& items, std::string_view contains) {
    for (const DrawItem& d : items)
        if (d.kind == DrawItem::Kind::Text && d.text.find(contains) != std::string::npos) return &d;
    return nullptr;
}

float dist(math::Color a, math::Color b) { return std::abs(a.r - b.r) + std::abs(a.g - b.g) + std::abs(a.b - b.b); }

} // namespace

TEST_CASE("accessibility: text scale enlarges every UI text and settings round-trip through JSON") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = make_canvas(s);
    const Entity label = make_element(s, c, "Label", {10, 10}, {300, 60});
    s.world().add<UiTextComponent>(label).text = "Score";
    layout(s);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    const float base = find_text(items, "Score")->font_size;

    AccessibilitySettings a;
    a.text_scale = 1.5f;
    set_accessibility(s, a);
    build_draw_list(s, items);
    CHECK(find_text(items, "Score")->font_size == doctest::Approx(base * 1.5f));

    a.text_scale = 99.0f; // clamped
    a.color_strength = -3.0f;
    set_accessibility(s, a);
    CHECK(accessibility(s).text_scale == doctest::Approx(3.0f));
    CHECK(accessibility(s).color_strength == doctest::Approx(0.0f));

    AccessibilitySettings b;
    b.text_scale = 1.25f;
    b.color_vision = ColorVision::Tritanopia;
    b.color_filter = ColorFilterMode::Simulate;
    b.subtitles = false;
    b.high_contrast = true;
    const AccessibilitySettings back = settings_from_json(settings_to_json(b));
    CHECK(back.text_scale == doctest::Approx(1.25f));
    CHECK(back.color_vision == ColorVision::Tritanopia);
    CHECK(back.color_filter == ColorFilterMode::Simulate);
    CHECK_FALSE(back.subtitles);
    CHECK(back.high_contrast);
    CHECK(settings_from_json(json::Value()).text_scale == doctest::Approx(1.0f));
}

TEST_CASE("accessibility: subtitles draw at the bottom, stack, expire and work without a canvas") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    CHECK(items.empty());

    const std::uint32_t first = show_subtitle(s, "Over here!", 2.0f, "Mira");
    show_subtitle(s, "Hold the line.", 4.0f);
    layout(s);
    build_draw_list(s, items);
    const DrawItem* named = find_text(items, "Over here!");
    const DrawItem* plain = find_text(items, "Hold the line.");
    REQUIRE(named);
    REQUIRE(plain);
    CHECK(named->rich);
    CHECK(named->text.find("Mira:") != std::string::npos);
    CHECK_FALSE(plain->rich);
    CHECK(plain->rect.y > named->rect.y);          // newest at the bottom
    CHECK(plain->rect.y + plain->rect.h <= 720.0f);
    CHECK(plain->rect.y > 720.0f * 0.6f);
    const auto bg = std::count_if(items.begin(), items.end(), [](const DrawItem& d) { return d.kind == DrawItem::Kind::Rect; });
    CHECK(bg == 2);

    update_accessibility(s, 2.5f); // the first line's 2 s are over
    REQUIRE(subtitles(s).size() == 1);
    CHECK(subtitles(s)[0].text == "Hold the line.");
    CHECK_FALSE(remove_subtitle(s, first));

    for (int i = 0; i < 5; ++i) show_subtitle(s, "line " + std::to_string(i));
    CHECK(subtitles(s).size() == 3); // oldest dropped
    CHECK(subtitles(s).front().text == "line 2");
    CHECK(subtitles(s).front().remaining == doctest::Approx(1.5f + 0.06f * 6));

    AccessibilitySettings off;
    off.subtitles = false;
    set_accessibility(s, off);
    build_draw_list(s, items);
    CHECK(items.empty());
    clear_subtitles(s);
    CHECK(subtitles(s).empty());
}

TEST_CASE("accessibility: colour-vision filters simulate and correct, applied to UI colours") {
    const math::Color red{0.85f, 0.15f, 0.15f, 0.5f}, green{0.15f, 0.7f, 0.15f, 1.0f};
    // Unfiltered and zero strength are identity.
    CHECK(dist(filter_color(red, ColorVision::None, ColorFilterMode::Simulate), red) == doctest::Approx(0.0f));
    CHECK(dist(filter_color(red, ColorVision::Deuteranopia, ColorFilterMode::Simulate, 0.0f), red) == doctest::Approx(0.0f));
    // A deuteranope sees red and green much closer together than a typical viewer.
    const float typical = dist(red, green);
    const math::Color sr = filter_color(red, ColorVision::Deuteranopia, ColorFilterMode::Simulate);
    const math::Color sg = filter_color(green, ColorVision::Deuteranopia, ColorFilterMode::Simulate);
    CHECK(dist(sr, sg) < typical * 0.75f);
    CHECK(sr.a == doctest::Approx(0.5f)); // alpha kept
    // Correction moves the lost difference into blue, so the simulated corrected colours separate more.
    const math::Color cr = filter_color(red, ColorVision::Deuteranopia, ColorFilterMode::Correct);
    const math::Color cg = filter_color(green, ColorVision::Deuteranopia, ColorFilterMode::Correct);
    const float seen_corrected = dist(filter_color(cr, ColorVision::Deuteranopia, ColorFilterMode::Simulate),
                                      filter_color(cg, ColorVision::Deuteranopia, ColorFilterMode::Simulate));
    CHECK(seen_corrected > dist(sr, sg));
    // Achromatopsia simulation is grey.
    const math::Color grey = filter_color(red, ColorVision::Achromatopsia, ColorFilterMode::Simulate);
    CHECK(grey.r == doctest::Approx(grey.g).epsilon(0.001));
    CHECK(grey.g == doctest::Approx(grey.b).epsilon(0.001));
    // White stays white under every simulation.
    for (ColorVision v : {ColorVision::Protanopia, ColorVision::Deuteranopia, ColorVision::Tritanopia, ColorVision::Achromatopsia}) {
        const math::Color w = filter_color({1, 1, 1, 1}, v, ColorFilterMode::Simulate);
        CHECK(w.r == doctest::Approx(1.0f).epsilon(0.02));
        CHECK(w.g == doctest::Approx(1.0f).epsilon(0.02));
        CHECK(w.b == doctest::Approx(1.0f).epsilon(0.02));
    }
    ColorVision parsed{};
    CHECK(parse_color_vision("tritanopia", parsed));
    CHECK(parsed == ColorVision::Tritanopia);
    CHECK_FALSE(parse_color_vision("purple", parsed));

    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = make_canvas(s);
    const Entity panel = make_element(s, c, "Panel", {0, 0}, {100, 100});
    s.world().add<UiPanelComponent>(panel).color = {0.85f, 0.15f, 0.15f, 0.4f};
    layout(s);
    AccessibilitySettings a;
    a.color_vision = ColorVision::Protanopia;
    a.color_filter = ColorFilterMode::Simulate;
    a.high_contrast = true;
    set_accessibility(s, a);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    REQUIRE(items.size() == 1);
    CHECK(items[0].color.a >= 0.92f); // high contrast: nearly opaque panels
    const math::Color expect = filter_color({0.85f, 0.15f, 0.15f, 0.4f}, ColorVision::Protanopia, ColorFilterMode::Simulate);
    CHECK(dist(items[0].color, expect) < 1e-4f);
}

TEST_CASE("accessibility: spoken names with widget state and focus announcements") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = make_canvas(s);
    s.world().get<UiCanvasComponent>(c)->keyboard_navigation = true;
    const Entity play = make_element(s, c, "Play", {10, 10}, {200, 50});
    s.world().add<UiButtonComponent>(play).action = "play";
    const Entity label = make_element(s, play, "Label", {0, 0}, {200, 50});
    s.world().add<UiTextComponent>(label).text = "Start game";
    const Entity music = make_element(s, c, "Music", {10, 80}, {200, 40});
    auto& sl = s.world().add<UiSliderComponent>(music);
    sl.value = 0.4f;
    auto& acc = s.world().add<UiAccessibleComponent>(music);
    acc.name = "Music volume";
    acc.description = "Left and right change it";
    const Entity sub = make_element(s, c, "Subs", {10, 140}, {80, 40});
    s.world().add<UiToggleComponent>(sub).on = true;
    const Entity deco = make_element(s, c, "Deco", {10, 200}, {80, 40});
    s.world().add<UiAccessibleComponent>(deco).hidden = true;

    CHECK(accessible_name(s, play) == "Start game, button");
    CHECK(accessible_name(s, music) == "Music volume, 40 percent. Left and right change it");
    CHECK(accessible_name(s, sub) == "Subs, on");
    CHECK(accessible_name(s, deco).empty());

    gameplay::ManualInput in;
    in.set_mouse_position({-100, -100});
    update(s, &in);
    update_accessibility(s, 0.016f);
    CHECK(take_announcements(s).empty());
    in.set_key("Down", true);
    update(s, &in);
    update_accessibility(s, 0.016f);
    REQUIRE(focused(s) == play);
    const auto said = take_announcements(s);
    REQUIRE(said.size() == 1);
    CHECK(said[0] == "Start game, button");
    update_accessibility(s, 0.016f); // same focus: nothing new
    CHECK(take_announcements(s).empty());

    announce(s, "Checkpoint reached");
    CHECK(take_announcements(s) == std::vector<std::string>{"Checkpoint reached"});
}

TEST_CASE("accessibility: subtitles stay above keep_clear elements in the lower screen (ADR-1339)") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = make_canvas(s);
    const Entity box = make_element(s, c, "Dialogue Box", {80, 380}, {1120, 300});
    s.world().add<UiPanelComponent>(box).color = {0, 0, 0, 0.9f};
    show_subtitle(s, "[A door creaks]", 3.0f);
    std::vector<DrawItem> items;
    layout(s);
    build_draw_list(s, items);
    const DrawItem* line = find_text(items, "door creaks");
    REQUIRE(line);
    CHECK(line->rect.y + line->rect.h > 380.0f); // no keep_clear: drawn over the box

    s.world().add<UiAccessibleComponent>(box).keep_clear = true;
    items.clear();
    build_draw_list(s, items);
    line = find_text(items, "door creaks");
    REQUIRE(line);
    CHECK(line->rect.y + line->rect.h <= 380.0f); // above the box
    CHECK(line->rect.y > 0.0f);

    // An element reaching high up the screen would leave no room: ignored.
    s.world().get<UiRectComponent>(box)->position = {80, 100};
    layout(s);
    items.clear();
    build_draw_list(s, items);
    line = find_text(items, "door creaks");
    REQUIRE(line);
    CHECK(line->rect.y > 720.0f * 0.6f);

    // A hidden element does not move the subtitles.
    s.world().get<UiRectComponent>(box)->position = {80, 380};
    s.world().get<UiRectComponent>(box)->visible = false;
    layout(s);
    items.clear();
    build_draw_list(s, items);
    line = find_text(items, "door creaks");
    REQUIRE(line);
    CHECK(line->rect.y + line->rect.h > 380.0f);
}

TEST_CASE("accessibility: subtitle boxes are sized by characters, not UTF-8 bytes") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    show_subtitle(s, "\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", 3.0f); // 8 x e-acute, 16 bytes
    show_subtitle(s, "eeeeeeee", 3.0f);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    std::vector<float> widths;
    for (const DrawItem& d : items)
        if (d.kind == DrawItem::Kind::Rect) widths.push_back(d.rect.w);
    REQUIRE(widths.size() == 2);
    CHECK(widths[0] == doctest::Approx(widths[1]));
}

TEST_CASE("accessibility: subtitle boxes use the installed text measure (ADR-1575)") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    CHECK_FALSE(has_text_measure(s));
    // A fake font: 10 px per byte, rows of 30 px; wrapped at the rect's width.
    std::vector<DrawItem> seen;
    set_text_measure(s, [&seen](const DrawItem& d) {
        seen.push_back(d);
        const float w = 10.0f * static_cast<float>(d.text.size());
        if (!d.wrap || w <= d.rect.w) return math::Vec2{w, 30.0f};
        return math::Vec2{d.rect.w, 30.0f * std::ceil(w / d.rect.w)};
    });
    CHECK(has_text_measure(s));
    show_subtitle(s, "short", 3.0f);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    REQUIRE_FALSE(seen.empty());
    CHECK_FALSE(seen.front().wrap);
    CHECK(seen.front().text == "short");
    const DrawItem* text = find_text(items, "short");
    REQUIRE(text);
    CHECK(text->rect.w == doctest::Approx(50.0f)); // measured width, not 0.52 em per character
    CHECK(text->rect.h == doctest::Approx(std::max(30.0f, seen.front().font_size)));
    const DrawItem* box = nullptr;
    for (const DrawItem& d : items)
        if (d.kind == DrawItem::Kind::Rect) box = &d;
    REQUIRE(box);
    CHECK(box->rect.w > text->rect.w);
    CHECK(box->rect.x == doctest::Approx((1280.0f - box->rect.w) * 0.5f));

    // A long line wraps at the box's inner width and the box grows by the measured rows.
    clear_subtitles(s);
    seen.clear();
    show_subtitle(s, std::string(300, 'x'), 3.0f);
    build_draw_list(s, items);
    REQUIRE(seen.size() == 2);
    CHECK(seen[1].wrap);
    const DrawItem* longer = find_text(items, std::string(300, 'x').c_str());
    REQUIRE(longer);
    CHECK(longer->rect.w == doctest::Approx(seen[1].rect.w));
    CHECK(longer->rect.h == doctest::Approx(30.0f * std::ceil(3000.0f / seen[1].rect.w)));

    // Clearing the measure falls back to the estimate.
    set_text_measure(s, {});
    CHECK_FALSE(has_text_measure(s));
    build_draw_list(s, items);
    CHECK(seen.size() == 2);
}

TEST_CASE("accessibility: grow_with_text resizes element rectangles and reflows layouts (ADR-1584)") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = make_canvas(s);
    const Entity fixed = make_element(s, c, "Fixed", {10, 10}, {300, 60});
    const Entity tall = make_element(s, c, "Tall", {10, 100}, {300, 60});
    s.world().get<UiRectComponent>(tall)->grow_with_text = TextScaleGrow::Height;
    const Entity both = make_element(s, c, "Both", {10, 200}, {300, 60});
    s.world().get<UiRectComponent>(both)->grow_with_text = TextScaleGrow::Both;
    // A stretched width keeps following the parent; its fixed height grows.
    const Entity bar = make_element(s, c, "Bar", {0, 300}, {0, 40});
    {
        auto& r = *s.world().get<UiRectComponent>(bar);
        r.anchor_max = {1, 0};
        r.grow_with_text = TextScaleGrow::Both;
    }
    // A vertical list: grown rows push the rows below down.
    const Entity list = make_element(s, c, "List", {700, 10}, {400, 600});
    s.world().add<UiLayoutComponent>(list).spacing = 10;
    Entity rows[3];
    for (int i = 0; i < 3; ++i) {
        rows[i] = make_element(s, list, "Row", {0, 0}, {380, 50});
        s.world().get<UiRectComponent>(rows[i])->grow_with_text = TextScaleGrow::Height;
    }
    auto rect = [&](Entity e) { return s.world().get<UiStateComponent>(e)->rect; };
    layout(s);
    CHECK(rect(tall).h == doctest::Approx(60));
    CHECK(rect(rows[1]).y == doctest::Approx(10 + 12 + 50 + 10));

    AccessibilitySettings a;
    a.text_scale = 1.5f;
    set_accessibility(s, a);
    layout(s);
    CHECK(rect(fixed).h == doctest::Approx(60));
    CHECK(rect(fixed).w == doctest::Approx(300));
    CHECK(rect(tall).h == doctest::Approx(90));
    CHECK(rect(tall).w == doctest::Approx(300));
    CHECK(rect(tall).y == doctest::Approx(100)); // pivot at the top: grows downwards
    CHECK(rect(both).w == doctest::Approx(450));
    CHECK(rect(both).h == doctest::Approx(90));
    CHECK(rect(bar).w == doctest::Approx(1280));
    CHECK(rect(bar).h == doctest::Approx(60));
    CHECK(rect(rows[0]).h == doctest::Approx(75));
    CHECK(rect(rows[1]).y == doctest::Approx(10 + 12 + 75 + 10));
    CHECK(rect(rows[2]).y == doctest::Approx(10 + 12 + 2 * (75 + 10)));

    // A centred pivot grows about the centre; the field round-trips through the schema.
    auto& r = *s.world().get<UiRectComponent>(tall);
    r.pivot = {0.5f, 0.5f};
    layout(s);
    CHECK(rect(tall).y == doctest::Approx(100 - 45));
    a.text_scale = 1.0f;
    set_accessibility(s, a);
    layout(s);
    CHECK(rect(tall).h == doctest::Approx(60));
}
