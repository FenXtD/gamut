// SPDX-License-Identifier: Apache-2.0
// In-game UI tests (Slice 15): layout, scaling, visibility, interaction, navigation, draw lists.
#include "gamut/gameui/gameui.hpp"
#include "gamut/gameui/localization.hpp"
#include "gamut/core/json.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <cmath>
#include <ostream>

using namespace gamut;
using namespace gamut::gameui;
using math::Vec2;
using scene::Entity;
using scene::Scene;

namespace {

Entity canvas(Scene& s, const char* name = "Canvas") {
    const Entity e = s.create(name);
    s.world().add<UiCanvasComponent>(e);
    return e;
}

Entity element(Scene& s, Entity parent, const char* name, UiRectComponent r) {
    const Entity e = s.create(name, parent);
    s.world().add<UiRectComponent>(e, r);
    return e;
}

UiRectComponent corner(Vec2 anchor, Vec2 pivot, Vec2 pos, Vec2 size) {
    UiRectComponent r;
    r.anchor_min = r.anchor_max = anchor;
    r.pivot = pivot;
    r.position = pos;
    r.size = size;
    return r;
}

const Rect& rect(Scene& s, Entity e) { return s.world().get<UiStateComponent>(e)->rect; }

void check_rect(const Rect& r, float x, float y, float w, float h) {
    CHECK(r.x == doctest::Approx(x));
    CHECK(r.y == doctest::Approx(y));
    CHECK(r.w == doctest::Approx(w));
    CHECK(r.h == doctest::Approx(h));
}

Entity button(Scene& s, Entity parent, const char* name, UiRectComponent r, const char* action) {
    const Entity e = element(s, parent, name, r);
    s.world().add<UiButtonComponent>(e).action = action;
    return e;
}

} // namespace

TEST_CASE("ui: anchors, pivots, stretching and nesting at the reference resolution") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = canvas(s);
    // Top-left corner, 20 px in.
    const Entity tl = element(s, c, "tl", corner({0, 0}, {0, 0}, {20, 20}, {200, 50}));
    // Bottom-right, pivot at its own bottom-right.
    const Entity br = element(s, c, "br", corner({1, 1}, {1, 1}, {-10, -10}, {100, 40}));
    // Centred.
    const Entity mid = element(s, c, "mid", corner({0.5f, 0.5f}, {0.5f, 0.5f}, {0, 0}, {300, 100}));
    // Full-width bar at the top, 60 high, 16 px margins (size.x is added to the span).
    UiRectComponent bar;
    bar.anchor_min = {0, 0};
    bar.anchor_max = {1, 0};
    bar.pivot = {0.5f, 0};
    bar.position = {0, 0};
    bar.size = {-32, 60};
    const Entity top = element(s, c, "bar", bar);
    // Child stretched over its parent with 5 px insets.
    UiRectComponent fill;
    fill.anchor_min = {0, 0};
    fill.anchor_max = {1, 1};
    fill.size = {-10, -10};
    const Entity inner = element(s, mid, "inner", fill);
    layout(s);
    check_rect(rect(s, tl), 20, 20, 200, 50);
    check_rect(rect(s, br), 1280 - 10 - 100, 720 - 10 - 40, 100, 40);
    check_rect(rect(s, mid), 490, 310, 300, 100);
    check_rect(rect(s, top), 16, 0, 1248, 60);
    check_rect(rect(s, inner), 495, 315, 290, 90);
    CHECK(stats(s).canvases == 1);
    CHECK(stats(s).elements == 5);
    CHECK(stats(s).visible == 5);
}

TEST_CASE("ui: canvases scale with the screen by width, height or a blend") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity e = element(s, c, "e", corner({0, 0}, {0, 0}, {10, 10}, {100, 50}));
    set_screen_size(s, {2560, 1440}); // 2x the reference
    layout(s);
    check_rect(rect(s, e), 20, 20, 200, 100);
    CHECK(s.world().get<UiStateComponent>(e)->scale == doctest::Approx(2.0f));
    // Ultrawide 2560x720, matching height: scale 1; matching width: scale 2; 0.5: sqrt(2).
    set_screen_size(s, {2560, 720});
    layout(s);
    CHECK(s.world().get<UiStateComponent>(e)->scale == doctest::Approx(1.0f));
    s.world().get<UiCanvasComponent>(c)->match = 0;
    layout(s);
    CHECK(s.world().get<UiStateComponent>(e)->scale == doctest::Approx(2.0f));
    s.world().get<UiCanvasComponent>(c)->match = 0.5f;
    layout(s);
    CHECK(s.world().get<UiStateComponent>(e)->scale == doctest::Approx(std::sqrt(2.0f)));
    s.world().get<UiCanvasComponent>(c)->scale_mode = ScaleMode::ConstantPixelSize;
    layout(s);
    check_rect(rect(s, e), 10, 10, 100, 50);
}

TEST_CASE("ui: vertical and horizontal layouts stack visible children") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity menu = element(s, c, "menu", corner({0.5f, 0.5f}, {0.5f, 0.5f}, {0, 0}, {300, 400}));
    auto& lay = s.world().add<UiLayoutComponent>(menu);
    lay.spacing = 10;
    lay.padding = 20;
    const Entity a = element(s, menu, "a", corner({0, 0}, {0, 0}, {999, 999}, {100, 50}));
    const Entity hidden = element(s, menu, "hidden", corner({0, 0}, {0, 0}, {0, 0}, {100, 50}));
    s.world().get<UiRectComponent>(hidden)->visible = false;
    const Entity b = element(s, menu, "b", corner({0, 0}, {0, 0}, {0, 0}, {100, 70}));
    layout(s);
    // Menu at (490, 160) 300x400: stretch on the cross axis, stacked from the padding.
    check_rect(rect(s, a), 510, 180, 260, 50);
    check_rect(rect(s, b), 510, 240, 260, 70);
    CHECK_FALSE(s.world().get<UiStateComponent>(hidden)->visible);
    auto* lay2 = s.world().get<UiLayoutComponent>(menu); // layout() added UiState: re-fetch
    lay2->align = LayoutAlign::Center;
    layout(s);
    check_rect(rect(s, a), 590, 180, 100, 50);
    lay2 = s.world().get<UiLayoutComponent>(menu);
    lay2->align = LayoutAlign::End;
    lay2->direction = LayoutDirection::Horizontal;
    layout(s);
    check_rect(rect(s, a), 510, 560 - 20 - 50, 100, 50);
    check_rect(rect(s, b), 620, 560 - 20 - 70, 100, 70);
}

TEST_CASE("ui: visibility and opacity propagate, clipping intersects, sort order draws on top") {
    register_components();
    Scene s;
    const Entity back = canvas(s, "back");
    const Entity front = canvas(s, "front");
    s.world().get<UiCanvasComponent>(front)->sort_order = 5;
    s.world().get<UiCanvasComponent>(back)->sort_order = -1;
    const Entity f = element(s, front, "f", corner({0, 0}, {0, 0}, {0, 0}, {100, 100}));
    s.world().add<UiPanelComponent>(f);
    const Entity panel = element(s, back, "panel", corner({0, 0}, {0, 0}, {0, 0}, {100, 100}));
    s.world().add<UiPanelComponent>(panel).color = {1, 0, 0, 1};
    s.world().get<UiRectComponent>(panel)->opacity = 0.5f;
    s.world().get<UiRectComponent>(panel)->clip_children = true;
    const Entity label = element(s, panel, "label", corner({0, 0}, {0, 0}, {50, 50}, {100, 100}));
    auto& t = s.world().add<UiTextComponent>(label);
    t.text = "Score";
    t.font_size = 20;
    s.world().get<UiRectComponent>(label)->opacity = 0.5f;
    layout(s);
    const auto* ls = s.world().get<UiStateComponent>(label);
    CHECK(ls->opacity == doctest::Approx(0.25f));
    check_rect(ls->clip, 0, 0, 100, 100);
    CHECK(s.world().get<UiStateComponent>(f)->order > ls->order); // front canvas after back
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    REQUIRE(items.size() == 3);
    CHECK(items[0].entity == panel);
    CHECK(items[0].color.a == doctest::Approx(0.5f));
    CHECK(items[1].kind == DrawItem::Kind::Text);
    CHECK(items[1].text == "Score");
    CHECK(items[1].font_size == doctest::Approx(20));
    CHECK(items[1].color.a == doctest::Approx(0.25f));
    CHECK(items[2].entity == f);
    // Hidden parent hides the subtree; hidden canvas hides everything under it.
    s.world().get<UiRectComponent>(panel)->visible = false;
    layout(s);
    CHECK_FALSE(s.world().get<UiStateComponent>(label)->visible);
    s.world().get<UiCanvasComponent>(front)->visible = false;
    layout(s);
    build_draw_list(s, items);
    CHECK(items.empty());
    // Elements outside any canvas and removed components lose their state.
    s.world().remove<UiRectComponent>(f);
    layout(s);
    CHECK_FALSE(s.world().has<UiStateComponent>(f));
}

TEST_CASE("ui: pointer hover, press and click on release, with modal canvases") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity play = button(s, c, "Play", corner({0, 0}, {0, 0}, {100, 100}, {200, 60}), "play");
    const Entity label = element(s, play, "Label", corner({0, 0}, {0, 0}, {0, 0}, {200, 60}));
    s.world().add<UiTextComponent>(label).text = "Play";
    gameplay::ManualInput in;
    in.set_mouse_position({150, 120});
    update(s, &in);
    CHECK(s.world().get<UiStateComponent>(play)->hovered);
    CHECK(pointer_over_ui(s));
    CHECK(pick(s, {150, 120}) == label);          // topmost element
    CHECK(pick(s, {150, 120}, true) == play);     // topmost button
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    REQUIRE(!items.empty());
    const auto& btn = s.world().get<UiButtonComponent>(play);
    CHECK(items[0].color.r == doctest::Approx(btn->hovered.r));
    // Press, release over it: one click.
    in.end_frame();
    in.set_mouse(0, true);
    update(s, &in);
    CHECK(s.world().get<UiStateComponent>(play)->pressed);
    CHECK(events(s).empty());
    in.end_frame();
    in.set_mouse(0, false);
    update(s, &in);
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].button == play);
    CHECK(events(s)[0].action == "play");
    in.end_frame();
    update(s, &in);
    CHECK(events(s).empty()); // events last one update
    // Press, drag off, release: no click.
    in.set_mouse(0, true);
    update(s, &in);
    in.end_frame();
    in.set_mouse_position({600, 600});
    update(s, &in);
    CHECK_FALSE(s.world().get<UiStateComponent>(play)->pressed);
    CHECK_FALSE(pointer_over_ui(s));
    in.end_frame();
    in.set_mouse(0, false);
    update(s, &in);
    CHECK(events(s).empty());
    // Disabled buttons do not react.
    s.world().get<UiButtonComponent>(play)->interactable = false;
    in.set_mouse_position({150, 120});
    in.end_frame();
    update(s, &in);
    CHECK_FALSE(s.world().get<UiStateComponent>(play)->hovered);
    CHECK_FALSE(click(s, play));
    s.world().get<UiButtonComponent>(play)->interactable = true;
    // A modal canvas on top blocks the button and reports the pointer over UI everywhere.
    const Entity modal = canvas(s, "Modal");
    s.world().get<UiCanvasComponent>(modal)->sort_order = 10;
    s.world().get<UiCanvasComponent>(modal)->blocks_input = true;
    in.end_frame();
    update(s, &in);
    CHECK_FALSE(s.world().get<UiStateComponent>(play)->hovered);
    in.set_mouse_position({1200, 700});
    in.end_frame();
    update(s, &in);
    CHECK(pointer_over_ui(s));
    CHECK(s.world().get<UiStateComponent>(play)->clicks == 1);
}

TEST_CASE("ui rich text: <link> spans carry their id (ADR-1458)") {
    const math::Color white{1, 1, 1, 1};
    auto runs = parse_rich_text("Visit the <link=shop><u>shop</u></link> or <link=\"a b\">ask</link><link='x'>!</link>", white, false);
    REQUIRE(runs.size() == 5);
    CHECK(runs[0].text == "Visit the ");
    CHECK(runs[0].link.empty());
    CHECK(runs[1].text == "shop");
    CHECK(runs[1].link == "shop");
    CHECK(runs[1].underline); // links are styled only by the tags inside them
    CHECK(runs[2].text == " or ");
    CHECK(runs[2].link.empty());
    CHECK(runs[3].text == "ask");
    CHECK(runs[3].link == "a b");
    CHECK(runs[4].text == "!");
    CHECK(runs[4].link == "x"); // a different link is its own run, even with the same style
    // Nested links: the innermost wins, the outer resumes after it.
    runs = parse_rich_text("<link=out>a<link=in>b</link>c</link>", white, false);
    REQUIRE(runs.size() == 3);
    CHECK(runs[0].link == "out");
    CHECK(runs[1].link == "in");
    CHECK(runs[2].link == "out");
    // Empty, unquoted-with-spaces and unterminated ids stay literal; a stray </link> is dropped.
    runs = parse_rich_text("<link=>a <link=a b>b <link=\"c>c </link>d", white, false);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0].text == "<link=>a <link=a b>b <link=\"c>c d");
    CHECK(runs[0].link.empty());
}

TEST_CASE("ui: clicking a rich-text link sends a Link event, ahead of the button under it (ADR-1458)") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity panel = button(s, c, "Card", corner({0, 0}, {0, 0}, {100, 100}, {400, 60}), "card");
    const Entity label = element(s, panel, "Label", corner({0, 0}, {0, 0}, {0, 0}, {400, 60}));
    auto& t = s.world().add<UiTextComponent>(label);
    t.rich = true;
    t.text = "Read the <link=rules>rules</link>";
    gameplay::ManualInput in;
    in.set_mouse_position({300, 130});
    update(s, &in);
    // What the renderer reports for the drawn text: the word "rules" on its line.
    set_link_spans(s, {{label, "rules", {280, 110, 60, 40}}});
    REQUIRE(link_at(s, {300, 130}));
    CHECK(link_at(s, {300, 130})->id == "rules");
    CHECK(link_at(s, {150, 130}) == nullptr);
    const auto press_release = [&](math::Vec2 down, math::Vec2 up) {
        in.end_frame();
        in.set_mouse_position(down);
        in.set_mouse(0, true);
        update(s, &in);
        in.end_frame();
        in.set_mouse_position(up);
        in.set_mouse(0, false);
        update(s, &in);
    };
    press_release({300, 130}, {310, 125});
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Link);
    CHECK(events(s)[0].button == label);
    CHECK(events(s)[0].action == "rules"); // the card button did not also click
    // Off the link, the button under the text still clicks as before.
    press_release({150, 130}, {150, 130});
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Click);
    CHECK(events(s)[0].button == panel);
    // Pressing on the link and releasing elsewhere clicks nothing.
    press_release({300, 130}, {150, 130});
    CHECK(events(s).empty());
    // A panel drawn over the text blocks its link.
    const Entity cover = element(s, c, "Cover", corner({0, 0}, {0, 0}, {250, 100}, {200, 60}));
    s.world().add<UiPanelComponent>(cover);
    press_release({300, 130}, {300, 130});
    for (const ClickEvent& e : events(s)) CHECK(e.kind != UiEventKind::Link);
    s.world().destroy(cover);
    // Hidden text: no link, and the spans clear when the renderer reports none.
    s.world().get<UiRectComponent>(label)->visible = false;
    update(s, &in);
    CHECK(link_at(s, {300, 130}) == nullptr);
    s.world().get<UiRectComponent>(label)->visible = true;
    update(s, &in);
    set_link_spans(s, {});
    CHECK(link_at(s, {300, 130}) == nullptr);
}

TEST_CASE("ui: the link under the pointer gets a hover fill behind its lines (ADR-1616)") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity label = element(s, c, "Terms", corner({0, 0}, {0, 0}, {100, 120}, {400, 60}));
    auto& t = s.world().add<UiTextComponent>(label);
    t.rich = true;
    t.text = "Read the <link=terms>terms</link> and <link=privacy>privacy</link> notes";
    gameplay::ManualInput in;
    in.set_mouse_position({-100, -100});
    update(s, &in);
    set_link_spans(s, {{label, "terms", {200, 120, 50, 30}}, {label, "terms", {100, 150, 30, 30}}, {label, "privacy", {170, 150, 70, 30}}});
    const auto fills = [&]() {
        layout(s);
        std::vector<DrawItem> items;
        build_draw_list(s, items);
        int n = 0;
        bool before_text = true, text_seen = false;
        for (const DrawItem& d : items) {
            if (d.entity != label) continue;
            if (d.kind == DrawItem::Kind::Text) text_seen = true;
            if (d.kind == DrawItem::Kind::Rect && d.color.a > 0) {
                ++n;
                before_text = before_text && !text_seen;
                CHECK(d.border_width == 0.0f);
            }
        }
        CHECK(before_text); // glyphs stay on top
        return n;
    };
    CHECK(fills() == 0);
    in.end_frame();
    in.set_mouse_position({210, 130}); // over the first line of "terms"
    update(s, &in);
    REQUIRE(hovered_link(s) == LinkRef{label, "terms"});
    CHECK(fills() == 2); // both lines of the link
    in.end_frame();
    in.set_mouse_position({200, 160}); // "privacy"
    update(s, &in);
    CHECK(fills() == 1);
    s.world().get<UiTextComponent>(label)->link_hover.a = 0; // turned off
    CHECK(fills() == 0);
    s.world().get<UiTextComponent>(label)->link_hover.a = 0.3f;
    in.end_frame();
    in.set_mouse_position({150, 70}); // off every link
    update(s, &in);
    CHECK(fills() == 0);
    CHECK(scene::find_schema("UiText")->field("link_hover") != nullptr);
}

TEST_CASE("ui: keyboard navigation stops on rich-text links and Enter follows them (ADR-1461)") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    s.world().get<UiCanvasComponent>(c)->keyboard_navigation = true;
    const Entity play = button(s, c, "Play", corner({0, 0}, {0, 0}, {100, 50}, {200, 40}), "play");
    const Entity label = element(s, c, "Terms", corner({0, 0}, {0, 0}, {100, 120}, {400, 60}));
    auto& t = s.world().add<UiTextComponent>(label);
    t.rich = true;
    t.text = "Read the <link=terms>terms</link> and <link=privacy>privacy</link> notes";
    const Entity quit = button(s, c, "Quit", corner({0, 0}, {0, 0}, {100, 200}, {200, 40}), "quit");
    gameplay::ManualInput in;
    in.set_mouse_position({-100, -100});
    update(s, &in);
    // What the renderer reported: "terms" on two lines, then "privacy".
    set_link_spans(s, {{label, "terms", {200, 120, 50, 30}}, {label, "terms", {100, 150, 30, 30}}, {label, "privacy", {170, 150, 70, 30}}});
    const auto tap = [&](const char* key) {
        in.end_frame();
        in.set_key(key, true);
        update(s, &in);
        in.end_frame();
        in.set_key(key, false);
        update(s, &in);
    };
    tap("Down");
    CHECK(focused(s) == play);
    CHECK(focused_link(s).text.is_null());
    tap("Down");
    CHECK(focused(s).is_null()); // the first link, not a widget
    CHECK(focused_link(s) == LinkRef{label, "terms"});
    tap("Down");
    CHECK(focused_link(s) == LinkRef{label, "privacy"});
    // Enter sends the link's event.
    in.end_frame();
    in.set_key("Enter", true);
    update(s, &in);
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Link);
    CHECK(events(s)[0].button == label);
    CHECK(events(s)[0].action == "privacy");
    in.set_key("Enter", false);
    tap("Down");
    CHECK(focused(s) == quit);
    CHECK(focused_link(s).text.is_null());
    tap("Up");
    CHECK(focused_link(s) == LinkRef{label, "privacy"});
    // The focused link gets a ring around each line it covers, in the text's colour.
    focus_link(s, label, "terms");
    layout(s);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    int rings = 0;
    for (const DrawItem& d : items)
        if (d.entity == label && d.kind == DrawItem::Kind::Rect) {
            ++rings;
            CHECK(d.border_width > 0);
            CHECK(d.color.a == 0.0f);
            CHECK(d.border_color.r == doctest::Approx(t.color.r));
        }
    CHECK(rings == 2);
    // Hovering a link on a navigable canvas focuses it, as hovering a button does.
    in.end_frame();
    in.set_mouse_position({200, 160});
    update(s, &in);
    CHECK(hovered_link(s) == LinkRef{label, "privacy"});
    CHECK(focused_link(s) == LinkRef{label, "privacy"});
    in.end_frame();
    in.set_mouse_position({150, 70});
    update(s, &in);
    CHECK(hovered_link(s).text.is_null());
    CHECK(focused(s) == play);
    CHECK(focused_link(s).text.is_null());
    // Links that were not drawn cannot take focus, and focus leaves a link that is gone.
    CHECK_FALSE(focus_link(s, label, "missing"));
    CHECK(focus_link(s, label, "terms"));
    CHECK(focused(s).is_null());
    set_link_spans(s, {});
    update(s, &in);
    CHECK(focused_link(s).text.is_null());
    // Widget focus clears link focus.
    set_link_spans(s, {{label, "terms", {200, 120, 50, 30}}});
    CHECK(focus_link(s, label, "terms"));
    focus(s, quit);
    CHECK(focused_link(s).text.is_null());
}

TEST_CASE("ui: keyboard navigation cycles focus and activates buttons") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    s.world().get<UiCanvasComponent>(c)->keyboard_navigation = true;
    const Entity menu = element(s, c, "Menu", corner({0.5f, 0.5f}, {0.5f, 0.5f}, {0, 0}, {300, 300}));
    s.world().add<UiLayoutComponent>(menu);
    const Entity resume = button(s, menu, "Resume", corner({0, 0}, {0, 0}, {0, 0}, {0, 50}), "resume");
    const Entity off = button(s, menu, "Off", corner({0, 0}, {0, 0}, {0, 0}, {0, 50}), "off");
    s.world().get<UiButtonComponent>(off)->interactable = false;
    const Entity quit = button(s, menu, "Quit", corner({0, 0}, {0, 0}, {0, 0}, {0, 50}), "quit");
    gameplay::ManualInput in;
    in.set_mouse_position({-100, -100});
    update(s, &in);
    CHECK(focused(s).is_null());
    in.set_key("Down", true);
    update(s, &in);
    CHECK(focused(s) == resume);
    CHECK(s.world().get<UiStateComponent>(resume)->focused);
    in.end_frame();
    in.set_key("Down", false);
    in.end_frame();
    in.set_key("S", true); // skips the disabled button
    update(s, &in);
    CHECK(focused(s) == quit);
    in.end_frame();
    in.set_key("S", false);
    in.set_key("Down", true);
    update(s, &in);
    CHECK(focused(s) == resume); // wraps
    in.end_frame();
    in.set_key("Down", false);
    in.set_key("Up", true);
    update(s, &in);
    CHECK(focused(s) == quit);
    in.end_frame();
    in.set_key("Up", false);
    in.set_key("Enter", true);
    update(s, &in);
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].action == "quit");
    // Hovering a button on a navigable canvas moves the focus to it.
    in.end_frame();
    in.set_key("Enter", false);
    const Rect r = rect(s, resume);
    in.set_mouse_position({r.x + 5, r.y + 5});
    update(s, &in);
    CHECK(focused(s) == resume);
    // Hiding the focused button clears the focus.
    s.world().get<UiRectComponent>(resume)->visible = false;
    in.end_frame();
    update(s, &in);
    CHECK(focused(s).is_null());
}

TEST_CASE("ui: components serialize through their schemas and draw items carry styles") {
    register_components();
    for (const char* name : {"UiCanvas", "UiRect", "UiPanel", "UiImage", "UiText", "UiButton", "UiLayout", "UiScroll", "UiSlider", "UiToggle", "UiTextInput", "UiProgressBar"}) {
        CAPTURE(name);
        const auto* schema = scene::find_schema(name);
        REQUIRE(schema);
        CHECK(schema->category == "UI");
    }
    Scene s;
    const Entity c = canvas(s);
    const Entity e = element(s, c, "Badge", corner({1, 0}, {1, 0}, {-8, 8}, {120, 40}));
    auto& p = s.world().add<UiPanelComponent>(e);
    p.corner_radius = 12;
    p.border_width = 2;
    auto& t = s.world().add<UiTextComponent>(e);
    t.text = "Coins 2 / 3";
    t.align = TextAlign::Right;
    t.vertical_align = VerticalAlign::Top;
    t.wrap = true;
    t.font = "fonts/title.ttf";
    auto& img = s.world().add<UiImageComponent>(e);
    img.tint = {0.5f, 0.5f, 1, 1};
    const json::Value saved = s.save();
    Scene loaded;
    REQUIRE(loaded.load(saved).ok());
    const Entity le = loaded.find_by_name("Badge");
    REQUIRE_FALSE(le.is_null());
    const auto* lt = loaded.world().get<UiTextComponent>(le);
    REQUIRE(lt);
    CHECK(lt->text == "Coins 2 / 3");
    CHECK(lt->align == TextAlign::Right);
    CHECK(lt->vertical_align == VerticalAlign::Top);
    CHECK(lt->font == "fonts/title.ttf");
    CHECK(loaded.world().get<UiPanelComponent>(le)->corner_radius == doctest::Approx(12));
    set_screen_size(loaded, {2560, 1440});
    layout(loaded);
    std::vector<DrawItem> items;
    build_draw_list(loaded, items);
    REQUIRE(items.size() == 3); // panel, image, text in that order
    CHECK(items[0].kind == DrawItem::Kind::Rect);
    CHECK(items[0].corner_radius == doctest::Approx(24));
    CHECK(items[0].border_width == doctest::Approx(4));
    CHECK(items[1].kind == DrawItem::Kind::Image);
    CHECK(items[1].color.r == doctest::Approx(0.5f));
    CHECK(items[2].kind == DrawItem::Kind::Text);
    CHECK(items[2].font_size == doctest::Approx(56));
    CHECK(items[2].shadow_offset.y == doctest::Approx(4));
    check_rect(items[2].rect, 2560 - 16 - 240, 16, 240, 80);
}

TEST_CASE("ui: the simulation system updates UI before scripts run") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity b = button(s, c, "B", corner({0, 0}, {0, 0}, {0, 0}, {100, 100}), "go");
    gameplay::Simulation sim;
    add_ui_systems(sim);
    gameplay::ManualInput in;
    sim.input = &in;
    std::size_t seen = 0;
    sim.add_system("observer", gameplay::Phase::Update, [&](Scene& scene, const gameplay::FrameTime&) { seen += events(scene).size(); });
    in.set_mouse_position({50, 50});
    in.set_mouse(0, true);
    sim.tick(s, 1.0f / 60.0f);
    in.end_frame();
    in.set_mouse(0, false);
    sim.tick(s, 1.0f / 60.0f);
    CHECK(seen == 1);
    CHECK(s.world().get<UiStateComponent>(b)->clicks == 1);
    REQUIRE(sim.find("ui.update"));
    CHECK(sim.find("ui.update")->phase == gameplay::Phase::PreUpdate);
}

TEST_CASE("localization: string tables parse, flatten and reject bad documents") {
    auto t = StringTable::parse(R"({"name":"Français","strings":{"menu":{"start":"Commencer","quit":"Quitter"},"hud.score":"Score : {score}"}})");
    REQUIRE(t.ok());
    CHECK(t->display_name() == "Français");
    CHECK(t->size() == 3);
    REQUIRE(t->find("menu.start"));
    CHECK(*t->find("menu.start") == "Commencer");
    CHECK(*t->find("hud.score") == "Score : {score}");
    CHECK_FALSE(t->find("menu"));
    CHECK_FALSE(StringTable::parse("[]").ok());
    CHECK_FALSE(StringTable::parse(R"({"name":"x"})").ok());
    CHECK_FALSE(StringTable::parse(R"({"strings":{"a":1}})").ok());
    CHECK_FALSE(StringTable::parse(R"({"strings":{"":"x"}})").ok());
    CHECK_FALSE(StringTable::parse(R"({"strings":{"a":"x")").ok());
    std::string deep = R"({"strings":)";
    for (int i = 0; i < 40; ++i) deep += R"({"k":)";
    deep += "\"v\"";
    for (int i = 0; i < 40; ++i) deep += "}";
    deep += "}";
    CHECK_FALSE(StringTable::parse(deep).ok());
}

TEST_CASE("localization: placeholders, locale fallback and keyed UI text") {
    const auto param = [](std::string_view n) -> std::optional<std::string> {
        if (n == "score") return std::string("42");
        return std::nullopt;
    };
    CHECK(format_text("Score: {score}", param) == "Score: 42");
    CHECK(format_text("{missing} {score}", param) == "{missing} 42");
    CHECK(format_text("{{score}} {", param) == "{score} {");
    CHECK(format_text("plain", nullptr) == "plain");

    auto loc = std::make_shared<Localization>("en");
    StringTable en, fr;
    en.set("menu.start", "Start");
    en.set("menu.quit", "Quit");
    fr.set("menu.start", "Commencer");
    loc->add("en", std::move(en));
    loc->add("fr", std::move(fr));
    CHECK(loc->locale() == "en");
    CHECK(loc->locales() == std::vector<std::string>{"en", "fr"});
    CHECK_FALSE(loc->set_locale("de"));
    CHECK(loc->locale() == "en");
    const auto rev = loc->revision();
    CHECK(loc->set_locale("fr"));
    CHECK(loc->revision() > rev);
    CHECK(*loc->find("menu.start") == "Commencer");
    CHECK(*loc->find("menu.quit") == "Quit"); // falls back to "en"
    CHECK_FALSE(loc->find("menu.none"));

    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity keyed = element(s, c, "Start", corner({0, 0}, {0, 0}, {0, 0}, {100, 20}));
    auto& t1 = s.world().add<UiTextComponent>(keyed);
    t1.text = "Start (fallback)";
    t1.key = "menu.start";
    const Entity unknown = element(s, c, "Other", corner({0, 0}, {0, 0}, {0, 30}, {100, 20}));
    auto& t2 = s.world().add<UiTextComponent>(unknown);
    t2.text = "Literal";
    t2.key = "menu.none";
    layout(s);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    REQUIRE(items.size() == 2);
    CHECK(items[0].text == "Start (fallback)"); // no localization bound yet
    bind_localization(s, loc);
    CHECK(localization_of(s) == loc.get());
    build_draw_list(s, items);
    REQUIRE(items.size() == 2);
    CHECK(items[0].text == "Commencer");
    CHECK(items[1].text == "Literal");
    loc->set_locale("en");
    build_draw_list(s, items);
    CHECK(items[0].text == "Start");
    // The key round-trips through the component schema (scene files).
    const auto* schema = scene::find_schema("UiText");
    REQUIRE(schema);
    bool has_key = false;
    for (const auto& f : schema->fields) has_key = has_key || f.name == "key";
    CHECK(has_key);
    bind_localization(s, nullptr);
    CHECK_FALSE(localization_of(s));
}

TEST_CASE("ui: scroll views clamp to their content and scroll by wheel, drag, focus and API") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = canvas(s);
    s.world().get<UiCanvasComponent>(c)->keyboard_navigation = true;
    // 300 x 200 view at (100, 100) with a vertical list of ten 50-high buttons (8 spacing, 12 padding).
    const Entity view = element(s, c, "List", corner({0, 0}, {0, 0}, {100, 100}, {300, 200}));
    s.world().add<UiScrollComponent>(view);
    s.world().add<UiLayoutComponent>(view);
    std::vector<Entity> items;
    for (int i = 0; i < 10; ++i) {
        const std::string name = "Item " + std::to_string(i);
        items.push_back(button(s, view, name.c_str(), corner({0, 0}, {0, 0}, {0, 0}, {100, 50}), "pick"));
    }
    layout(s);
    // Content: 12 + 10*50 + 9*8 + 12 = 596; range 596 - 200 = 396.
    const auto* vs = s.world().get<UiStateComponent>(view);
    CHECK(vs->scroll_max.x == doctest::Approx(0));
    CHECK(vs->scroll_max.y == doctest::Approx(396));
    check_rect(rect(s, items[0]), 112, 112, 276, 50);
    // Children are clipped to the view even without clip_children.
    check_rect(s.world().get<UiStateComponent>(items[9])->clip, 100, 100, 300, 200);
    // Overshooting offsets clamp in the same layout.
    s.world().get<UiScrollComponent>(view)->offset = {50, 10000};
    layout(s);
    CHECK(s.world().get<UiScrollComponent>(view)->offset.y == doctest::Approx(396));
    CHECK(s.world().get<UiScrollComponent>(view)->offset.x == doctest::Approx(50)); // horizontal off: kept, unused
    CHECK(rect(s, items[9]).y + rect(s, items[9]).h == doctest::Approx(300 - 12));    // last item at the bottom
    REQUIRE(scroll_to(s, view, {0, 0}));
    check_rect(rect(s, items[0]), 112, 112, 276, 50);
    CHECK_FALSE(scroll_to(s, c, {0, 10}));

    // Wheel: one notch down scrolls by wheel_step (60) when the pointer is over the view.
    gameplay::ManualInput in;
    in.set_mouse_position({200, 150});
    in.add_mouse_wheel(-1);
    update(s, &in);
    CHECK(s.world().get<UiScrollComponent>(view)->offset.y == doctest::Approx(60));
    CHECK(rect(s, items[0]).y == doctest::Approx(52)); // moved in the same update
    in.end_frame();
    in.set_mouse_position({600, 150}); // outside: no scroll
    in.add_mouse_wheel(-1);
    update(s, &in);
    CHECK(s.world().get<UiScrollComponent>(view)->offset.y == doctest::Approx(60));

    // Drag: press on a button, move 100 px up: scrolls by 100 and does not click.
    in.end_frame();
    in.set_mouse_position({200, 250});
    in.set_mouse(0, true);
    update(s, &in);
    in.end_frame();
    in.set_mouse_position({200, 150});
    update(s, &in);
    CHECK(s.world().get<UiScrollComponent>(view)->offset.y == doctest::Approx(160));
    in.end_frame();
    in.set_mouse(0, false);
    update(s, &in);
    CHECK(events(s).empty());
    // A press without movement still clicks.
    in.end_frame();
    in.set_mouse(0, true);
    update(s, &in);
    in.end_frame();
    in.set_mouse(0, false);
    update(s, &in);
    REQUIRE(events(s).size() == 1);

    // Keyboard focus scrolls the focused button into view.
    REQUIRE(scroll_to(s, view, {0, 0}));
    in.end_frame();
    in.set_mouse_position({900, 600}); // away from the list so hover does not move focus
    focus(s, items[0]);
    for (int i = 0; i < 9; ++i) {
        in.end_frame();
        in.set_key("Down", true);
        update(s, &in);
        in.end_frame();
        in.set_key("Down", false);
        update(s, &in);
    }
    CHECK(focused(s) == items[9]);
    const Rect last = rect(s, items[9]);
    CHECK(last.y >= 100 - 0.01f);
    CHECK(last.y + last.h <= 300 + 0.01f);
    CHECK(s.world().get<UiScrollComponent>(view)->offset.y > 300);
    // Content that shrinks clamps the offset back on the next layout.
    for (int i = 3; i < 10; ++i) s.world().get<UiRectComponent>(items[static_cast<std::size_t>(i)])->visible = false;
    layout(s);
    CHECK(s.world().get<UiStateComponent>(view)->scroll_max.y == doctest::Approx(0));
    CHECK(s.world().get<UiScrollComponent>(view)->offset.y == doctest::Approx(0));
    check_rect(rect(s, items[0]), 112, 112, 276, 50);
}

TEST_CASE("ui widgets: sliders drag, snap, step with the keyboard and report changes") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = canvas(s);
    s.world().get<UiCanvasComponent>(c)->keyboard_navigation = true;
    // 400 x 40 slider at (100, 100); 20 px handle, so the value spans x in [110, 490].
    const Entity sl = element(s, c, "Volume", corner({0, 0}, {0, 0}, {100, 100}, {400, 40}));
    UiSliderComponent slider;
    slider.value = 0.25f;
    slider.handle_size = 20;
    slider.action = "volume";
    s.world().add<UiSliderComponent>(sl, slider);
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    step();
    CHECK(stats(s).widgets == 1);
    CHECK(pointer_over_ui(s) == false);

    // Press on the track at 3/4, drag to the far left and beyond, release.
    in.set_mouse_position({110 + 380 * 0.75f, 120});
    in.set_mouse(0, true);
    step();
    CHECK(s.world().get<UiSliderComponent>(sl)->value == doctest::Approx(0.75f));
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Changed);
    CHECK(events(s)[0].action == "volume");
    CHECK(events(s)[0].value == doctest::Approx(0.75f));
    CHECK(pointer_over_ui(s));
    in.set_mouse_position({20, 300}); // outside the slider: the drag keeps control
    step();
    CHECK(s.world().get<UiSliderComponent>(sl)->value == 0.0f);
    in.set_mouse(0, false);
    step();
    CHECK(events(s).empty()); // releasing is not a change or a click
    in.set_mouse_position({300, 120});
    step();
    CHECK(s.world().get<UiSliderComponent>(sl)->value == 0.0f); // no longer dragging

    // Snapping to a step and clamping through set_value.
    auto* comp = s.world().get<UiSliderComponent>(sl);
    comp->min_value = 0;
    comp->max_value = 10;
    comp->step = 2.5f;
    CHECK(set_value(s, sl, 6.4f));
    CHECK(comp->value == doctest::Approx(7.5f));
    CHECK_FALSE(set_value(s, sl, 7.4f)); // snaps to the same value: no event
    CHECK(set_value(s, sl, 99));
    CHECK(comp->value == doctest::Approx(10));

    // Focused slider: Left/Right step by `step`.
    focus(s, sl);
    in.set_key("Left", true);
    step();
    CHECK(comp->value == doctest::Approx(7.5f));
    in.set_key("Left", false);
    step();

    // Vertical sliders: bottom is the minimum.
    comp->vertical = true;
    comp->step = 0;
    s.world().get<UiRectComponent>(sl)->size = {40, 400};
    step();
    in.set_mouse_position({120, 110 + 380 * 0.2f}); // 20 % from the top
    in.set_mouse(0, true);
    step();
    CHECK(comp->value == doctest::Approx(8.0f).epsilon(0.01));
    in.set_mouse(0, false);
    step();

    // Draw items: track, fill and handle.
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    CHECK(items.size() == 3);
}

TEST_CASE("ui widgets: toggles, progress bars and change events reach the right element") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity t = element(s, c, "Fullscreen", corner({0, 0}, {0, 0}, {10, 10}, {60, 30}));
    s.world().add<UiToggleComponent>(t).action = "fullscreen";
    const Entity bar = element(s, c, "Health", corner({0, 0}, {0, 0}, {10, 100}, {200, 20}));
    s.world().add<UiProgressBarComponent>(bar).value = 0.3f;
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    step();
    in.set_mouse_position({40, 25});
    in.set_mouse(0, true);
    step();
    CHECK_FALSE(s.world().get<UiToggleComponent>(t)->on); // flips on release, like a button
    in.set_mouse(0, false);
    step();
    CHECK(s.world().get<UiToggleComponent>(t)->on);
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Changed);
    CHECK(events(s)[0].value == 1.0f);
    CHECK(events(s)[0].action == "fullscreen");
    CHECK(set_value(s, t, 0));
    CHECK_FALSE(s.world().get<UiToggleComponent>(t)->on);
    s.world().get<UiToggleComponent>(t)->interactable = false;
    step();
    CHECK_FALSE(click(s, t));

    std::vector<DrawItem> items;
    build_draw_list(s, items);
    // Toggle: track and knob; progress bar: background and fill 30 % wide.
    REQUIRE(items.size() == 4);
    CHECK(items[3].rect.w == doctest::Approx(60.0f));
    CHECK(items[2].rect.w == doctest::Approx(200.0f));
    s.world().get<UiProgressBarComponent>(bar)->value = 0;
    build_draw_list(s, items);
    CHECK(items.size() == 3);
}

TEST_CASE("ui widgets: text fields select, use the clipboard, move by words and repeat held keys") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity field = element(s, c, "Name", corner({0, 0}, {0, 0}, {10, 10}, {300, 44}));
    UiTextInputComponent ti;
    ti.action = "name";
    ti.max_length = 16;
    ti.text = "hello brave world";
    s.world().add<UiTextInputComponent>(field, ti);
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    auto press = [&](const char* key) {
        in.set_key(key, true);
        step();
        in.set_key(key, false);
        step();
    };
    auto chord = [&](const char* mod, const char* key) {
        in.set_key(mod, true);
        press(key);
        in.set_key(mod, false);
        step();
    };
    // Re-fetched each time: the first update adds UI state components, which can move storage.
    auto text = [&]() -> std::string& { return s.world().get<UiTextInputComponent>(field)->text; };
    step();
    REQUIRE(begin_editing(s, field));
    CHECK(text_selection(s).caret == text().size());
    CHECK(text_selection(s).anchor == text().size());

    // Ctrl+Left jumps a word at a time; Ctrl+Right back to the end of a word.
    chord("LeftCtrl", "Left");
    CHECK(text_selection(s).caret == 12); // before "world"
    chord("LeftCtrl", "Left");
    CHECK(text_selection(s).caret == 6); // before "brave"
    chord("RightCtrl", "Right");
    CHECK(text_selection(s).caret == 11); // after "brave"

    // Shift+Home selects back to the start; typing replaces the selection.
    chord("LeftShift", "Home");
    CHECK(text_selection(s).anchor == 11);
    CHECK(text_selection(s).caret == 0);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    int sb = -1, se = -1;
    for (const auto& d : items)
        if (d.kind == DrawItem::Kind::Text && d.scroll_to_caret) sb = d.selection_begin, se = d.selection_end;
    CHECK(sb == 0);
    CHECK(se == 11);
    in.add_text("so");
    step();
    CHECK(text() == "so world");
    CHECK(text_selection(s).caret == 2);
    CHECK(text_selection(s).anchor == 2);

    // Ctrl+A, Ctrl+C copies; Ctrl+X cuts; Ctrl+V pastes, newlines flattened to spaces.
    chord("LeftCtrl", "A");
    CHECK(text_selection(s).anchor == 0);
    CHECK(text_selection(s).caret == text().size());
    chord("LeftCtrl", "C");
    CHECK(in.clipboard_text() == "so world");
    CHECK(text() == "so world");
    chord("LeftCtrl", "X");
    CHECK(text().empty());
    in.set_clipboard_text("a\r\nb\tc");
    chord("LeftCtrl", "V");
    CHECK(text() == "a b c");
    // Pastes respect max_length (16 code points, multi-byte safe).
    in.set_clipboard_text("ééééééééééééééééé");
    chord("LeftCtrl", "V");
    CHECK(text() == "a b cééééééééééé");
    // Malformed UTF-8 is dropped byte by byte and the valid text around it is kept (ADR-1394):
    // overlong NUL, an encoded surrogate, a code point above U+10FFFF, F5 and a truncated lead.
    chord("LeftCtrl", "A");
    in.set_clipboard_text("x\xC0\x80y\xED\xA0\x80z\xF4\x90\x80\x80w\xF5v\xE2u");
    chord("LeftCtrl", "V");
    CHECK(text() == "xyzwvu");
    chord("LeftCtrl", "A");
    in.set_clipboard_text("a b cééééééééééé");
    chord("LeftCtrl", "V");
    CHECK(text() == "a b cééééééééééé");

    // Shift+Left extends; plain Left collapses to the selection start; Backspace deletes a selection.
    press("End");
    in.set_key("LeftShift", true);
    press("Left");
    press("Left");
    in.set_key("LeftShift", false);
    CHECK(text_selection(s).anchor == text().size());
    CHECK(text_selection(s).caret == text().size() - 4);
    press("Backspace");
    CHECK(text() == "a b cééééééééé");

    // Ctrl+Backspace deletes the word before the caret.
    chord("LeftCtrl", "Backspace");
    CHECK(text() == "a b ");

    // Held Backspace repeats after the delay: nothing extra for 29 updates, then steady repeats.
    text() = "abcdefghij";
    set_text_selection(s, 10, 10);
    in.set_key("Backspace", true);
    step(); // press: 1 deleted
    CHECK(text() == "abcdefghi");
    for (int i = 0; i < 29; ++i) step();
    CHECK(text() == "abcdefghi");
    step(); // held for 30 updates: first repeat
    CHECK(text() == "abcdefgh");
    for (int i = 0; i < 6; ++i) step(); // a repeat every 3 updates
    CHECK(text() == "abcdef");
    in.set_key("Backspace", false);
    for (int i = 0; i < 40; ++i) step();
    CHECK(text() == "abcdef");

    // Password fields never copy or cut their text out.
    s.world().get<UiTextInputComponent>(field)->password = true;
    in.set_clipboard_text("keep");
    chord("LeftCtrl", "A");
    chord("LeftCtrl", "C");
    chord("LeftCtrl", "X");
    CHECK(in.clipboard_text() == "keep");
    CHECK(text() == "abcdef");
    // Selection offsets are in the drawn '*' text.
    text() = "ééé";
    set_text_selection(s, 2, 6);
    build_draw_list(s, items);
    for (const auto& d : items)
        if (d.kind == DrawItem::Kind::Text && d.scroll_to_caret) sb = d.selection_begin, se = d.selection_end;
    CHECK(sb == 1);
    CHECK(se == 3);
    // A selection offset inside a code point snaps to its start.
    set_text_selection(s, 1, 5);
    CHECK(text_selection(s).anchor == 0);
    CHECK(text_selection(s).caret == 4);
}

TEST_CASE("ui widgets: text fields undo and redo typing, deletes, cuts and pastes") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity field = element(s, c, "Name", corner({0, 0}, {0, 0}, {10, 10}, {300, 44}));
    UiTextInputComponent ti;
    ti.action = "name";
    s.world().add<UiTextInputComponent>(field, ti);
    const Entity other = element(s, c, "Other", corner({0, 0}, {0, 0}, {10, 60}, {300, 44}));
    s.world().add<UiTextInputComponent>(other, ti);
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    auto press = [&](const char* key) {
        in.set_key(key, true);
        step();
        in.set_key(key, false);
        step();
    };
    auto chord = [&](const char* mod, const char* key) {
        in.set_key(mod, true);
        press(key);
        in.set_key(mod, false);
        step();
    };
    auto type = [&](const char* t) {
        in.add_text(t);
        step();
    };
    auto text = [&]() -> std::string& { return s.world().get<UiTextInputComponent>(field)->text; };
    auto changes = [&] {
        std::size_t n = 0;
        for (const auto& e : events(s))
            if (e.kind == UiEventKind::Changed) ++n;
        return n;
    };
    step();
    REQUIRE(begin_editing(s, field));

    // Characters typed one at a time coalesce into a word; a space starts the next step.
    for (const char* ch : {"h", "e", "l", "l", "o"}) type(ch);
    type(" ");
    type("w");
    type("o");
    CHECK(text() == "hello wo");
    in.set_key("LeftCtrl", true);
    in.set_key("Z", true);
    step(); // an undo sends a change event like any edit
    CHECK(text() == "hello");
    CHECK(changes() == 1);
    in.set_key("Z", false);
    in.set_key("LeftCtrl", false);
    step();
    chord("LeftCtrl", "Z");
    CHECK(text().empty());
    in.set_key("LeftCtrl", true);
    in.set_key("Z", true);
    step(); // nothing left to undo: no change
    CHECK(text().empty());
    CHECK(changes() == 0);
    in.set_key("Z", false);
    in.set_key("LeftCtrl", false);
    step();
    chord("LeftCtrl", "Y");
    CHECK(text() == "hello");
    CHECK(text_selection(s).caret == 5);
    in.set_key("LeftShift", true);
    chord("LeftCtrl", "Z"); // Ctrl+Shift+Z redoes too
    in.set_key("LeftShift", false);
    step();
    CHECK(text() == "hello wo");

    // A new edit after an undo drops the redo steps.
    chord("LeftCtrl", "Z");
    CHECK(text() == "hello");
    type("!");
    CHECK(text() == "hello!");
    chord("LeftCtrl", "Y");
    CHECK(text() == "hello!");

    // A run of Backspace is one step; moving the caret ends a run.
    press("Backspace");
    press("Backspace");
    CHECK(text() == "hell");
    press("Left");
    press("Backspace");
    CHECK(text() == "hel");
    chord("LeftCtrl", "Z");
    CHECK(text() == "hell");
    CHECK(text_selection(s).caret == 3);
    chord("LeftCtrl", "Z");
    CHECK(text() == "hello!");

    // Cut and paste are separate steps and restore the selection they replaced.
    chord("LeftCtrl", "A");
    chord("LeftCtrl", "X");
    CHECK(text().empty());
    in.set_clipboard_text("abc");
    chord("LeftCtrl", "V");
    chord("LeftCtrl", "V");
    CHECK(text() == "abcabc");
    chord("LeftCtrl", "Z");
    CHECK(text() == "abc");
    chord("LeftCtrl", "Z");
    CHECK(text().empty());
    chord("LeftCtrl", "Z");
    CHECK(text() == "hello!");
    CHECK(text_selection(s).anchor == 0);
    CHECK(text_selection(s).caret == 6);

    // Typing over a selection is its own step, separate from the typing after it.
    type("x");
    type("y");
    CHECK(text() == "xy");
    chord("LeftCtrl", "Z");
    CHECK(text() == "x");
    chord("LeftCtrl", "Z");
    CHECK(text() == "hello!");

    // Text changed from outside (a script, the inspector) clears the history.
    text() = "set by script";
    set_text_selection(s, 13, 13);
    chord("LeftCtrl", "Z");
    CHECK(text() == "set by script");

    // Editing another field starts a fresh history; coming back does not restore the old one.
    type("!");
    REQUIRE(begin_editing(s, other));
    type("z");
    chord("LeftCtrl", "Z");
    CHECK(s.world().get<UiTextInputComponent>(other)->text.empty());
    REQUIRE(begin_editing(s, field));
    chord("LeftCtrl", "Z");
    CHECK(text() == "set by script!");

    // The history keeps the last 100 steps.
    text().clear();
    set_text_selection(s, 0, 0);
    for (int i = 0; i < 120; ++i) {
        type(" ");
    }
    CHECK(text().size() == 120);
    for (int i = 0; i < 130; ++i) chord("LeftCtrl", "Z");
    CHECK(text().size() == 20);
}

// Pointer selection (ADR-0280): stops as the renderer reports them, 10 px per character from
// x = 20 on one line at y 10..54.
TEST_CASE("ui widgets: text fields place the caret, drag-select, double- and triple-click with the pointer") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity field = element(s, c, "Name", corner({0, 0}, {0, 0}, {10, 10}, {300, 44}));
    UiTextInputComponent ti;
    ti.text = "hello world";
    s.world().add<UiTextInputComponent>(field, ti);
    const Entity other = element(s, c, "Other", corner({0, 0}, {0, 0}, {10, 100}, {300, 44}));
    UiTextInputComponent ti2;
    ti2.text = "abc";
    s.world().add<UiTextInputComponent>(other, ti2);
    const auto stops_for = [](std::size_t n, float y) {
        std::vector<CaretStop> v;
        for (std::uint32_t i = 0; i <= n; ++i) v.push_back({i, 20.0f + 10.0f * static_cast<float>(i), y, y + 44});
        return v;
    };
    set_caret_stops(s, field, stops_for(11, 10));
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    auto at = [](std::size_t i) { return math::Vec2{20.0f + 10.0f * static_cast<float>(i) + 2.0f, 30.0f}; };
    step();
    CHECK(caret_at_point(s, field, at(4)) == 4);
    CHECK(caret_at_point(s, field, {0, 30}) == 0);     // left of the text: start
    CHECK(caret_at_point(s, field, {500, 300}) == 11); // past the end, below the line: end

    // Press places the caret (and starts editing); dragging extends the selection.
    in.set_mouse_position(at(3));
    in.set_mouse(0, true);
    step();
    CHECK(editing(s) == field);
    CHECK(text_selection(s).anchor == 3);
    CHECK(text_selection(s).caret == 3);
    in.set_mouse_position(at(8));
    step();
    CHECK(text_selection(s).anchor == 3);
    CHECK(text_selection(s).caret == 8);
    in.set_mouse(0, false);
    step(); // the release (a click) keeps the selection
    CHECK(editing(s) == field);
    CHECK(text_selection(s).anchor == 3);
    CHECK(text_selection(s).caret == 8);
    for (int i = 0; i < 40; ++i) step(); // no double-click with the next press

    // Shift+click extends from the anchor.
    in.set_key("LeftShift", true);
    in.set_mouse_position(at(1));
    in.set_mouse(0, true);
    step();
    in.set_mouse(0, false);
    step();
    in.set_key("LeftShift", false);
    CHECK(text_selection(s).anchor == 3);
    CHECK(text_selection(s).caret == 1);
    for (int i = 0; i < 40; ++i) step();

    // Double-click selects the word, dragging then grows by whole words' ends; triple-click selects all.
    const auto click_at = [&](math::Vec2 p) {
        in.set_mouse_position(p);
        in.set_mouse(0, true);
        step();
        in.set_mouse(0, false);
        step();
    };
    click_at(at(7));
    click_at(at(7));
    CHECK(text_selection(s).anchor == 6);
    CHECK(text_selection(s).caret == 11);
    click_at(at(7));
    CHECK(text_selection(s).anchor == 0);
    CHECK(text_selection(s).caret == 11);
    for (int i = 0; i < 40; ++i) step();
    click_at(at(2));
    in.set_mouse_position(at(2));
    in.set_mouse(0, true);
    step(); // second press: "hello" selected
    CHECK(text_selection(s).anchor == 0);
    CHECK(text_selection(s).caret == 5);
    in.set_mouse_position(at(9));
    step(); // drag right of the word: the selection runs from the word's start
    CHECK(text_selection(s).anchor == 0);
    CHECK(text_selection(s).caret == 9);
    in.set_mouse(0, false);
    step();
    for (int i = 0; i < 40; ++i) step();

    // A field the renderer has not reported: the caret goes to the end; clicking it ends the other.
    click_at({150, 120});
    CHECK(editing(s) == other);
    CHECK(text_selection(s).caret == 3);

    // Password fields: stops are in drawn '*' offsets, mapped back to bytes; double-click does not
    // reveal word boundaries (it places the caret).
    auto* pw = s.world().get<UiTextInputComponent>(field);
    pw->password = true;
    pw->text = "ééé";
    set_caret_stops(s, field, stops_for(3, 10));
    for (int i = 0; i < 40; ++i) step();
    click_at(at(2));
    CHECK(editing(s) == field);
    CHECK(text_selection(s).caret == 4);
    CHECK(text_selection(s).anchor == 4);
    click_at(at(2));
    CHECK(text_selection(s).anchor == 4);
    CHECK(text_selection(s).caret == 4);
}

TEST_CASE("ui widgets: text fields edit at the caret, submit, cancel and respect limits") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    s.world().get<UiCanvasComponent>(c)->keyboard_navigation = true;
    const Entity field = element(s, c, "Name", corner({0, 0}, {0, 0}, {10, 10}, {300, 44}));
    UiTextInputComponent ti;
    ti.action = "name";
    ti.max_length = 8;
    s.world().add<UiTextInputComponent>(field, ti);
    const Entity other = button(s, c, "Ok", corner({0, 0}, {0, 0}, {10, 80}, {100, 40}), "ok");
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    auto press = [&](const char* key) {
        in.set_key(key, true);
        step();
        in.set_key(key, false);
        step();
    };
    step();
    // Placeholder shown while empty and not editing.
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    bool placeholder = false;
    for (const auto& d : items) placeholder |= d.kind == DrawItem::Kind::Text && d.text == "Type here";
    CHECK(placeholder);

    // Click to edit; typing goes in, W/S do not move focus while typing.
    in.set_mouse_position({50, 30});
    in.set_mouse(0, true);
    step();
    in.set_mouse(0, false);
    step();
    REQUIRE(editing(s) == field);
    in.add_text("Héllo");
    in.set_key("S", true); // also typed as text by the platform; must not navigate
    step();
    in.set_key("S", false);
    auto& text = s.world().get<UiTextInputComponent>(field)->text;
    CHECK(text == "Héllo");
    CHECK(focused(s) == field);
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Changed);
    CHECK(events(s)[0].text == "Héllo");
    step();
    // Caret editing: Home, Delete, End, Left, Backspace (multi-byte safe).
    press("Home");
    press("Delete");
    CHECK(text == "éllo");
    press("Delete");
    CHECK(text == "llo");
    in.add_text("é");
    step();
    CHECK(text == "éllo");
    press("Backspace");
    CHECK(text == "llo");
    press("End");
    press("Left");
    in.add_text("XYZWVUT"); // limit is 8 characters
    step();
    CHECK(text == "llXYZWVo");
    // Caret drawn at its byte offset while editing.
    build_draw_list(s, items);
    int caret = -2;
    for (const auto& d : items)
        if (d.kind == DrawItem::Kind::Text) caret = d.caret;
    CHECK(caret == 7); // reported in both blink phases so field scrolling never jumps
    // Enter submits and stops editing.
    in.set_key("Enter", true);
    step();
    in.set_key("Enter", false);
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Submitted);
    CHECK(events(s)[0].text == "llXYZWVo");
    CHECK(editing(s).is_null());
    CHECK(s.world().get<UiStateComponent>(other)->clicks == 0); // Enter did not also click a button
    step();

    // Keyboard: focus the field, Enter starts editing, Escape stops without submitting.
    focus(s, field);
    press("Enter");
    CHECK(editing(s) == field);
    in.set_key("Escape", true);
    step();
    in.set_key("Escape", false);
    CHECK(editing(s).is_null());
    CHECK(events(s).empty());
    step();
    // Clicking elsewhere ends editing; password fields draw stars.
    REQUIRE(begin_editing(s, field));
    s.world().get<UiTextInputComponent>(field)->password = true;
    in.set_mouse_position({50, 100});
    in.set_mouse(0, true);
    step();
    CHECK(editing(s).is_null());
    in.set_mouse(0, false);
    step();
    build_draw_list(s, items);
    bool stars = false;
    for (const auto& d : items) stars |= d.kind == DrawItem::Kind::Text && d.text == "********";
    CHECK(stars);
    // Hidden fields stop editing.
    REQUIRE(begin_editing(s, field));
    s.world().get<UiRectComponent>(field)->visible = false;
    step();
    CHECK(editing(s).is_null());
}

TEST_CASE("ui rich text: bold, italic, underline, strikethrough and colour tags become styled runs") {
    const math::Color white{1, 1, 1, 1};
    auto runs = parse_rich_text("Score: <b>42</b> <color=#ff8000>hot</color> <color=red><b>!</b></color>", white, false, 0.5f);
    REQUIRE(runs.size() == 6);
    CHECK(runs[0].text == "Score: ");
    CHECK_FALSE(runs[0].bold);
    CHECK(runs[1].text == "42");
    CHECK(runs[1].bold);
    CHECK(runs[2].text == " ");
    CHECK(runs[3].text == "hot");
    CHECK(runs[3].color.r == doctest::Approx(1.0f));
    CHECK(runs[3].color.g == doctest::Approx(128.0f / 255.0f));
    CHECK(runs[3].color.a == doctest::Approx(0.5f)); // explicit colours take the element opacity
    CHECK(runs[4].text == " ");
    CHECK(runs[5].text == "!");
    CHECK(runs[5].bold);
    CHECK(runs[5].color.g == doctest::Approx(0.23f));
    // Unknown tags and broken markup stay literal; unbalanced closers are ignored.
    runs = parse_rich_text("a <x>b</x> </b></i></color> c < d <color=nope>e", white, true);
    REQUIRE(runs.size() == 1);
    CHECK(runs[0].text == "a <x>b</x>  c < d <color=nope>e");
    CHECK(runs[0].bold);
    CHECK_FALSE(runs[0].italic);
    // Italic, underline and strikethrough nest with each other and with bold / colour.
    runs = parse_rich_text("<i>it <u>both</u></i> <s>gone</s> <u><color=red>red</color></u>", white, false);
    REQUIRE(runs.size() == 6);
    CHECK(runs[0].text == "it ");
    CHECK(runs[0].italic);
    CHECK_FALSE(runs[0].underline);
    CHECK(runs[1].text == "both");
    CHECK(runs[1].italic);
    CHECK(runs[1].underline);
    CHECK(runs[2].text == " ");
    CHECK_FALSE(runs[2].italic);
    CHECK(runs[3].text == "gone");
    CHECK(runs[3].strike);
    CHECK_FALSE(runs[3].underline);
    CHECK(runs[4].text == " ");
    CHECK(runs[5].text == "red");
    CHECK(runs[5].underline);
    CHECK(runs[5].color.g == doctest::Approx(0.23f));
    // <size> takes pixels against the text's own size, a percentage or a relative step, and nests.
    runs = parse_rich_text("a<size=40>B<size=50%>c</size><size=+10>d</size></size>e", white, false, 1.0f, 20.0f);
    REQUIRE(runs.size() == 5);
    CHECK(runs[0].scale == 1.0f);
    CHECK(runs[1].text == "B");
    CHECK(runs[1].scale == doctest::Approx(2.0f));
    CHECK(runs[2].scale == doctest::Approx(0.5f));
    CHECK(runs[3].scale == doctest::Approx(2.5f));
    CHECK(runs[4].text == "e");
    CHECK(runs[4].scale == 1.0f);
    // Sizes are held to 0.25x..4x; bad values stay literal and a stray closer is ignored.
    runs = parse_rich_text("<size=1000>x</size><size=1>y</size><size=abc>z<size=0>w<size=>v</size>", white, false, 1.0f, 20.0f);
    REQUIRE(runs.size() == 3);
    CHECK(runs[0].scale == doctest::Approx(4.0f));
    CHECK(runs[1].scale == doctest::Approx(0.25f));
    CHECK(runs[2].text == "<size=abc>z<size=0>w<size=>v");
    CHECK(runs[2].scale == 1.0f);
    // <font> names a project font by asset path, bare or quoted, and nests like the others.
    runs = parse_rich_text("a<font=fonts/Title.ttf>T<font=\"fonts/My Hand.otf\">h</font>t</font>a<font=>x", white, false);
    REQUIRE(runs.size() == 5);
    CHECK(runs[0].font.empty());
    CHECK(runs[1].font == "fonts/Title.ttf");
    CHECK(runs[2].font == "fonts/My Hand.otf");
    CHECK(runs[3].text == "t");
    CHECK(runs[3].font == "fonts/Title.ttf");
    CHECK(runs[4].text == "a<font=>x");
    CHECK(runs[4].font.empty());

    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity label = element(s, c, "Label", corner({0, 0}, {0, 0}, {0, 0}, {300, 40}));
    auto& t = s.world().add<UiTextComponent>(label);
    t.text = "<b>Rich</b>";
    t.rich = true;
    layout(s);
    std::vector<DrawItem> items;
    build_draw_list(s, items);
    REQUIRE(items.size() == 1);
    CHECK(items[0].rich);
}

TEST_CASE("gameui authoring: local rects round-trip and anchor changes keep the element in place") {
    const Vec2 parent{1280, 720};
    const auto near = [](const Rect& a, const Rect& b) {
        return std::abs(a.x - b.x) < 1e-3f && std::abs(a.y - b.y) < 1e-3f && std::abs(a.w - b.w) < 1e-3f && std::abs(a.h - b.h) < 1e-3f;
    };
    // Centre anchor, centre pivot: 200x60 at the middle.
    UiRectComponent r;
    Rect l = local_rect(r, parent);
    CHECK(near(l, Rect{540, 330, 200, 60}));
    set_local_rect(r, parent, {100, 50, 300, 80});
    CHECK(near(local_rect(r, parent), Rect{100, 50, 300, 80}));
    CHECK(r.size.x == doctest::Approx(300));
    CHECK(r.position.x == doctest::Approx(100 + 150 - 640));

    // Every anchor preset style keeps the rect: corner, edge stretch, full stretch, odd pivots.
    const Rect keep{100, 50, 300, 80};
    const Vec2 mins[] = {{0, 0}, {1, 1}, {0, 0.5f}, {0, 0}, {0.2f, 0.3f}};
    const Vec2 maxs[] = {{0, 0}, {1, 1}, {1, 0.5f}, {1, 1}, {0.6f, 0.9f}};
    const Vec2 pivots[] = {{0, 0}, {1, 1}, {0.5f, 0.5f}, {0.5f, 0.5f}, {0.25f, 0.75f}};
    for (int i = 0; i < 5; ++i) {
        set_anchors(r, parent, mins[i], maxs[i], pivots[i]);
        CHECK(near(local_rect(r, parent), keep));
        CHECK(r.anchor_min.x == doctest::Approx(mins[i].x));
        CHECK(r.anchor_max.y == doctest::Approx(maxs[i].y));
    }
    // Full stretch: size is the inset from the parent (negative = smaller than the parent).
    set_anchors(r, parent, {0, 0}, {1, 1}, {0.5f, 0.5f});
    CHECK(r.size.x == doctest::Approx(300 - 1280));
    // A stretched element follows a resized parent; a corner-anchored one keeps its size.
    CHECK(local_rect(r, {1920, 1080}).w == doctest::Approx(300 + 640));
    set_anchors(r, parent, {1, 1}, {1, 1}, {1, 1});
    const Rect moved = local_rect(r, {1920, 1080});
    CHECK(moved.w == doctest::Approx(300));
    CHECK(moved.x + moved.w == doctest::Approx(1920 - (1280 - 400)));
    // Anchors are clamped to 0..1 and max >= min; negative widths become 0.
    set_anchors(r, parent, {-1, 0.8f}, {2, 0.2f}, {0.5f, 0.5f});
    CHECK(r.anchor_min.x == 0.0f);
    CHECK(r.anchor_max.x == 1.0f);
    CHECK(r.anchor_max.y == doctest::Approx(0.8f));
    set_local_rect(r, parent, {10, 10, -5, 20});
    CHECK(local_rect(r, parent).w == doctest::Approx(0));
}

TEST_CASE("gameui authoring: canvas, parent element, layout placement and parent size") {
    Scene s;
    const Entity c = canvas(s);
    s.world().get<UiCanvasComponent>(c)->reference_size = {1280, 720};
    const Entity panel = element(s, c, "Panel", corner({0.5f, 0.5f}, {0.5f, 0.5f}, {0, 0}, {400, 300}));
    const Entity group = s.create("Group", panel); // no UiRect: transparent for parenting
    const Entity child = element(s, group, "Child", corner({0, 0}, {0, 0}, {10, 10}, {50, 50}));
    const Entity list = element(s, c, "List", corner({0, 0}, {0, 0}, {0, 0}, {200, 400}));
    s.world().add<UiLayoutComponent>(list);
    const Entity item = element(s, list, "Item", corner({0, 0}, {0, 0}, {0, 0}, {100, 40}));
    const Entity outside = s.create("Outside");

    CHECK(canvas_of(s, child) == c);
    CHECK(canvas_of(s, c) == c);
    CHECK(canvas_of(s, outside).is_null());
    CHECK(parent_element(s, child) == panel);
    CHECK(parent_element(s, panel) == c);
    CHECK(parent_element(s, c).is_null());
    CHECK_FALSE(placed_by_layout(s, child));
    CHECK(placed_by_layout(s, item));
    CHECK_FALSE(placed_by_layout(s, list));

    CHECK_FALSE(parent_size(s, child).has_value()); // no layout yet
    set_screen_size(s, {2560, 1440});               // scale 2
    layout(s);
    const auto ps = parent_size(s, child);
    REQUIRE(ps.has_value());
    CHECK(ps->x == doctest::Approx(400));
    const auto cs = parent_size(s, panel);
    REQUIRE(cs.has_value());
    CHECK(cs->x == doctest::Approx(1280));
    CHECK(cs->y == doctest::Approx(720));
}

TEST_CASE("ui: safe-area canvases keep elements clear of notches and the home indicator (ADR-1155)") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    CHECK(safe_insets(s) == SafeInsets{});
    check_rect(safe_area(s), 0, 0, 1280, 720);
    set_safe_insets(s, {60, 30, 60, 20});
    check_rect(safe_area(s), 60, 30, 1160, 670);

    const Entity safe = canvas(s, "Hud");
    s.world().get<UiCanvasComponent>(safe)->use_safe_area = true;
    const Entity tl = element(s, safe, "tl", corner({0, 0}, {0, 0}, {0, 0}, {100, 50}));
    const Entity br = element(s, safe, "br", corner({1, 1}, {1, 1}, {0, 0}, {100, 50}));
    UiRectComponent fill;
    fill.anchor_min = {0, 0};
    fill.anchor_max = {1, 1};
    fill.size = {0, 0};
    const Entity all = element(s, safe, "all", fill);
    // A background canvas still fills the whole screen.
    const Entity back = canvas(s, "Background");
    const Entity bg = element(s, back, "bg", fill);
    layout(s);
    check_rect(rect(s, safe), 0, 0, 1280, 720); // the canvas itself covers the screen
    check_rect(rect(s, tl), 60, 30, 100, 50);
    check_rect(rect(s, br), 1280 - 60 - 100, 720 - 20 - 50, 100, 50);
    check_rect(rect(s, all), 60, 30, 1160, 670);
    check_rect(rect(s, bg), 0, 0, 1280, 720);

    // Bad values are cleaned up; insets that meet leave an empty area where they meet.
    set_safe_insets(s, {-5, std::nanf(""), 0, 0});
    CHECK(safe_insets(s) == SafeInsets{});
    set_screen_size(s, {100, 100});
    set_safe_insets(s, {80, 0, 80, 0});
    check_rect(safe_area(s), 50, 0, 0, 100);
    layout(s);
    CHECK(rect(s, all).w == doctest::Approx(0));
}

TEST_CASE("ui: use_safe_area round-trips through the canvas schema") {
    register_components();
    const auto* schema = scene::find_schema("UiCanvas");
    REQUIRE(schema);
    REQUIRE(schema->field("use_safe_area"));
    UiCanvasComponent on;
    on.use_safe_area = true;
    const json::Value v = schema->save(&on);
    UiCanvasComponent back;
    REQUIRE(schema->load(&back, v).ok());
    CHECK(back.use_safe_area);
    // Scenes saved before ADR-1155 have no key and keep the old behaviour.
    UiCanvasComponent old;
    REQUIRE(schema->load(&old, json::Value::object()).ok());
    CHECK_FALSE(old.use_safe_area);
}

TEST_CASE("ui: layout stops at 256 levels instead of overflowing the stack (ADR-1328)") {
    register_components();
    Scene s;
    set_screen_size(s, {1280, 720});
    const Entity c = canvas(s);
    UiRectComponent r;
    r.size = {10, 10};
    Entity e = c;
    std::vector<Entity> chain;
    for (int i = 0; i < 300000; ++i) chain.push_back(e = element(s, e, "Nested", r));
    layout(s);
    CHECK(s.world().get<UiStateComponent>(chain[100])->order > 0);   // laid out and drawn
    CHECK(s.world().get<UiStateComponent>(chain[100000])->order == 0); // past the limit
}

TEST_CASE("ui widgets: text fields show an IME composition at the caret and leave its keys alone") {
    register_components();
    Scene s;
    const Entity c = canvas(s);
    const Entity field = element(s, c, "Chat", corner({0, 0}, {0, 0}, {10, 10}, {300, 44}));
    UiTextInputComponent ti;
    ti.action = "chat";
    ti.text = "ab";
    s.world().add<UiTextInputComponent>(field, ti);
    gameplay::ManualInput in;
    auto step = [&] {
        update(s, &in);
        in.end_frame();
    };
    step();
    REQUIRE(begin_editing(s, field));
    set_text_selection(s, 1, 1); // caret between a and b
    const auto drawn = [&] {
        std::vector<DrawItem> items;
        build_draw_list(s, items);
        for (const auto& d : items)
            if (d.kind == DrawItem::Kind::Text && d.entity == field) return d;
        return DrawItem{};
    };
    // A pinyin reading: drawn at the caret, underlined range, caret at the IME's cursor, but not
    // part of the text and no Changed event.
    in.set_composition("ni hao", 2);
    step();
    auto& text = s.world().get<UiTextInputComponent>(field)->text;
    CHECK(text == "ab");
    CHECK(events(s).empty());
    DrawItem d = drawn();
    CHECK(d.text == "ani haob");
    CHECK(d.composition_begin == 1);
    CHECK(d.composition_end == 7);
    CHECK(d.caret == 3);
    // Its keys belong to the IME: Backspace, arrows, Enter and Escape leave the field alone.
    for (const char* key : {"Backspace", "Left", "Home", "Enter", "Escape"}) {
        in.set_key(key, true);
        step();
        in.set_key(key, false);
        step();
    }
    CHECK(editing(s) == field);
    CHECK(text == "ab");
    CHECK(text_selection(s).caret == 1);
    // Committing: the converted text is typed at the caret and the composition is gone.
    in.set_composition("");
    in.add_text("\xe4\xbd\xa0\xe5\xa5\xbd"); // 你好
    step();
    CHECK(text == "a\xe4\xbd\xa0\xe5\xa5\xbd" "b");
    REQUIRE(events(s).size() == 1);
    CHECK(events(s)[0].kind == UiEventKind::Changed);
    d = drawn();
    CHECK(d.composition_begin == -1);
    CHECK(d.text == text);
    // Password fields never draw what is being composed.
    s.world().get<UiTextInputComponent>(field)->password = true;
    in.set_composition("secret");
    step();
    d = drawn();
    CHECK(d.composition_begin == -1);
    CHECK(d.text.find("secret") == std::string::npos);
    // Nothing edited: no area for the IME's candidate list.
    in.set_composition("");
    end_editing(s);
    step();
    set_text_input_area(s, TextInputArea{{0, 0, 10, 10}, 1});
    CHECK_FALSE(text_input_area(s).has_value());
}
