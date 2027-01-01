// SPDX-License-Identifier: Apache-2.0
// UI style sheets (ADR-2513): parsing, selectors, the cascade and restyled draw items.
#include "gamut/gameui/style.hpp"
#include "gamut/gameui/gameui.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/scene/reflect.hpp"

#include <doctest.h>

#include <chrono>
#include <cmath>
#include <ostream>
#include <string>
#include <filesystem>
#include <thread>

using namespace gamut;
using namespace gamut::gameui;
using scene::Entity;
using scene::Scene;

namespace {

Entity node(Scene& s, Entity parent, const char* name, math::Vec2 size = {200, 60}) {
    const Entity e = s.create(name, parent);
    UiRectComponent r;
    r.size = size;
    s.world().add<UiRectComponent>(e, r);
    return e;
}

void classes(Scene& s, Entity e, const char* c) { s.world().add<UiStyleComponent>(e).classes = c; }

bool same(math::Color a, math::Color b) {
    return std::abs(a.r - b.r) < 1e-3f && std::abs(a.g - b.g) < 1e-3f && std::abs(a.b - b.b) < 1e-3f && std::abs(a.a - b.a) < 1e-3f;
}

// Installs a loader serving one in-memory sheet for the duration of a test.
struct SheetScope {
    explicit SheetScope(std::string text) {
        auto sheet = std::make_shared<const StyleSheet>(parse_style_sheet(text));
        set_style_sheet_loader([sheet](std::string_view path) -> Result<std::shared_ptr<const StyleSheet>> {
            if (path != "ui/test.vstyle") return make_error(ErrorCode::NotFound, std::string(path) + ": not found");
            return sheet;
        });
    }
    ~SheetScope() { set_style_sheet_loader({}); }
    SheetScope(const SheetScope&) = delete;
    SheetScope& operator=(const SheetScope&) = delete;
};

} // namespace

TEST_CASE("ui style: colours, values, variables and diagnostics parse like CSS") {
    math::Color c;
    CHECK(parse_style_color("#fff", c));
    CHECK(same(c, {1, 1, 1, 1}));
    CHECK(parse_style_color("#ff000080", c));
    CHECK(same(c, {1, 0, 0, 128 / 255.0f}));
    CHECK(parse_style_color("rgba(0, 255, 0, 0.5)", c));
    CHECK(same(c, {0, 1, 0, 0.5f}));
    CHECK(parse_style_color("rgb(0,0,255)", c));
    CHECK(same(c, {0, 0, 1, 1}));
    CHECK(parse_style_color("Transparent", c));
    CHECK(c.a == 0);
    CHECK_FALSE(parse_style_color("#12345", c));
    CHECK_FALSE(parse_style_color("rgb(1,2)", c));
    CHECK_FALSE(parse_style_color("chartreuse", c));

    const StyleSheet sheet = parse_style_sheet(R"(
        /* theme */
        :root { --accent: #3b82f6; --radius: 8px; --alias: var(--accent); }
        Button.primary:hover, #Start { background: var(--alias); corner-radius: var(--radius); }
        .menu > Text { font-size: 32; bold: yes; text-align: center; font: "fonts/title.ttf"; }
        Text { colour: red; font-size: -3; color: var(--missing); }
        Widget { background: red; }
        :root { background: red; }
        Panel { border-width: 2 }
    )");
    REQUIRE(sheet.rules.size() == 3);
    const StyleRule& r0 = sheet.rules[0];
    REQUIRE(r0.selectors.size() == 2);
    CHECK(r0.selectors[0].parts.size() == 1);
    CHECK(r0.selectors[0].parts[0].type == "Button");
    CHECK(r0.selectors[0].parts[0].classes == std::vector<std::string>{"primary"});
    CHECK(r0.selectors[0].parts[0].states == StyleHover);
    CHECK(r0.selectors[0].specificity == (2u << 8 | 1u));
    CHECK(r0.selectors[1].specificity == 1u << 16);
    REQUIRE(r0.declarations.size() == 2); // corner-radius does not apply to buttons, but it parses
    CHECK(same(r0.declarations[0].value.color, math::Color::hex(0x3b82f6)));
    const StyleRule& r1 = sheet.rules[1];
    REQUIRE(r1.selectors[0].parts.size() == 2);
    CHECK(r1.selectors[0].combinators == std::vector<char>{'>'});
    REQUIRE(r1.declarations.size() == 4);
    CHECK(r1.declarations[3].value.text == "fonts/title.ttf");
    CHECK(sheet.rules[2].declarations.size() == 1);
    // colour (unknown), -3 (negative), var(--missing), Widget (unknown type), :root property.
    REQUIRE(sheet.diagnostics.size() == 5);
    CHECK(sheet.diagnostics[0].line == 6);
    bool unknown_type = false;
    for (const StyleDiagnostic& d : sheet.diagnostics) unknown_type |= d.message.find("unknown element type 'Widget'") != std::string::npos;
    CHECK(unknown_type);

    const StyleSheet broken = parse_style_sheet("Button { background: red; \n} } Text { color: blue");
    CHECK(broken.rules.size() == 1);
    CHECK(broken.diagnostics.size() == 2);
    CHECK(parse_style_sheet(starter_style_sheet()).diagnostics.empty());
}

TEST_CASE("ui style: selectors match types, classes, names, states and ancestors") {
    register_components();
    Scene s;
    const Entity canvas = s.create("Canvas");
    s.world().add<UiCanvasComponent>(canvas);
    const Entity menu = node(s, canvas, "Menu", {400, 400});
    classes(s, menu, "menu dark");
    s.world().add<UiPanelComponent>(menu);
    const Entity row = node(s, menu, "Row");
    const Entity start = node(s, row, "Start");
    s.world().add<UiButtonComponent>(start);
    classes(s, start, "primary");
    const Entity label = node(s, start, "Label");
    s.world().add<UiTextComponent>(label);
    layout(s);

    const auto match = [&](const char* sel, Entity e) {
        const StyleSheet sh = parse_style_sheet(std::string(sel) + " { color: red; }");
        REQUIRE_MESSAGE(sh.rules.size() == 1, sel);
        return style_matches(s, sh.rules[0].selectors[0], e);
    };
    CHECK(match("Button", start));
    CHECK_FALSE(match("Button", label));
    CHECK(match("*", row));
    CHECK(match("Element", row));
    CHECK(match(".primary", start));
    CHECK(match("Button.primary", start));
    CHECK_FALSE(match("Button.secondary", start));
    CHECK(match(".menu.dark", menu));
    CHECK(match("#Start", start));
    CHECK(match(".menu Text", label));
    CHECK(match("Canvas .menu Button Text", label));
    CHECK_FALSE(match(".menu > Text", label));
    CHECK(match(".menu > Element > Button", start));
    CHECK(match("Button > Text", label));
    CHECK_FALSE(match("Button:hover", start));
    s.world().get<UiStateComponent>(start)->hovered = true;
    CHECK(match("Button:hover", start));
    CHECK(match(".primary:hover Text", label));
    CHECK_FALSE(match("Button:hover:pressed", start));
    s.world().get<UiButtonComponent>(start)->interactable = false;
    CHECK(match("Button:disabled", start));
    const Entity sw = node(s, menu, "Switch");
    s.world().add<UiToggleComponent>(sw).on = true;
    layout(s);
    CHECK(match("Toggle:on", sw));
    CHECK(match("Toggle:checked", sw));
}

TEST_CASE("ui style: later and more specific rules win per property") {
    register_components();
    Scene s;
    const Entity canvas = s.create("Canvas");
    s.world().add<UiCanvasComponent>(canvas);
    const Entity t = node(s, canvas, "Title");
    s.world().add<UiTextComponent>(t);
    classes(s, t, "title");
    layout(s);
    const StyleSheet sheet = parse_style_sheet(R"(
        .title { color: red; font-size: 40; }
        Text { color: blue; font-size: 20; bold: true; }
        Text { font-size: 30; }
        #Title { bold: false; }
    )");
    const ResolvedStyle r = resolve_style(s, sheet, t);
    REQUIRE(r.get(StyleProperty::Color));
    CHECK(same(r.get(StyleProperty::Color)->color, {1, 0.23f, 0.19f, 1})); // class beats type
    CHECK(r.get(StyleProperty::FontSize)->number == doctest::Approx(40));
    CHECK_FALSE(r.get(StyleProperty::Bold)->flag);                          // id beats everything
    CHECK_FALSE(r.get(StyleProperty::Tint));
    const StyleSheet order = parse_style_sheet("Text { font-size: 10; } Text { font-size: 12; }");
    CHECK(resolve_style(s, order, t).get(StyleProperty::FontSize)->number == doctest::Approx(12));
}

TEST_CASE("ui style: a canvas's sheet restyles draw items and follows element state") {
    register_components();
    SheetScope scope(R"(
        :root { --accent: #3b82f6; }
        Panel { background: #102030; corner-radius: 4; border-color: white; border-width: 2; }
        Button { background: #222222; }
        Button:hover { background: var(--accent); }
        Button > Text { color: #ffcc00; font-size: 30; text-align: right; }
        ProgressBar { fill: #00ff00; background: transparent; }
        .ghost { background: transparent; }
    )");
    Scene s;
    const Entity canvas = s.create("Canvas");
    auto& cv = s.world().add<UiCanvasComponent>(canvas);
    cv.style_sheet = "ui/test.vstyle";
    cv.scale_mode = ScaleMode::ConstantPixelSize;
    const Entity panel = node(s, canvas, "Backdrop", {600, 400});
    s.world().add<UiPanelComponent>(panel).color = {1, 0, 0, 1};
    const Entity btn = node(s, panel, "Play", {200, 60});
    s.world().add<UiButtonComponent>(btn);
    const Entity label = node(s, btn, "Label", {200, 60});
    s.world().add<UiTextComponent>(label).text = "Play";
    const Entity bar = node(s, panel, "Health", {200, 20});
    s.world().add<UiProgressBarComponent>(bar).value = 0.5f;
    set_screen_size(s, {1280, 720});
    layout(s);

    std::vector<DrawItem> items;
    build_draw_list(s, items);
    const auto item_of = [&](Entity e, DrawItem::Kind k, int nth = 0) -> const DrawItem* {
        for (const DrawItem& d : items)
            if (d.entity == e && d.kind == k && nth-- == 0) return &d;
        return nullptr;
    };
    const DrawItem* bg = item_of(panel, DrawItem::Kind::Rect);
    REQUIRE(bg);
    CHECK(same(bg->color, math::Color::hex(0x102030)));
    CHECK(bg->corner_radius == doctest::Approx(4));
    CHECK(bg->border_width == doctest::Approx(2));
    const DrawItem* b = item_of(btn, DrawItem::Kind::Rect);
    REQUIRE(b);
    CHECK(same(b->color, math::Color::hex(0x222222)));
    const DrawItem* txt = item_of(label, DrawItem::Kind::Text);
    REQUIRE(txt);
    CHECK(same(txt->color, math::Color::hex(0xffcc00)));
    CHECK(txt->font_size == doctest::Approx(30));
    CHECK(txt->align == TextAlign::Right);
    // A transparent background draws nothing; only the 50% fill remains.
    const DrawItem* fill = item_of(bar, DrawItem::Kind::Rect);
    REQUIRE(fill);
    CHECK(same(fill->color, {0, 1, 0, 1}));
    CHECK(fill->rect.w == doctest::Approx(100));
    CHECK_FALSE(item_of(bar, DrawItem::Kind::Rect, 1));

    // Hover restyles through the :hover rule.
    s.world().get<UiStateComponent>(btn)->hovered = true;
    build_draw_list(s, items);
    CHECK(same(item_of(btn, DrawItem::Kind::Rect)->color, math::Color::hex(0x3b82f6)));
    // Components keep their authored values: the sheet only changes what is drawn.
    CHECK(same(s.world().get<UiPanelComponent>(panel)->color, {1, 0, 0, 1}));
    CHECK(style_sheet_error("ui/test.vstyle").empty());

    // A class rule on the button wins over the type rule.
    s.world().get<UiStateComponent>(btn)->hovered = false;
    classes(s, btn, "ghost");
    build_draw_list(s, items);
    CHECK_FALSE(item_of(btn, DrawItem::Kind::Rect));

    // A missing sheet leaves the components' own look and reports why.
    s.world().get<UiCanvasComponent>(canvas)->style_sheet = "ui/missing.vstyle"; // components may have moved
    build_draw_list(s, items);
    CHECK(same(item_of(panel, DrawItem::Kind::Rect)->color, {1, 0, 0, 1}));
    CHECK(style_sheet_error("ui/missing.vstyle").find("not found") != std::string::npos);
}

TEST_CASE("ui style: the directory loader reads sheets and reloads them when they change") {
    register_components();
    const auto root = std::filesystem::temp_directory_path() / "gamut_style_loader_test";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root / "ui");
    REQUIRE(fs::write_text_atomic(root / "ui" / "menu.vstyle", "Panel { background: #ff0000; }").ok());
    const StyleSheetLoader loader = style_sheet_directory_loader(root);
    auto first = loader("ui/menu.vstyle");
    REQUIRE(first);
    REQUIRE((*first)->rules.size() == 1);
    CHECK(same((*first)->rules[0].declarations[0].value.color, {1, 0, 0, 1}));
    auto again = loader("ui/menu.vstyle");
    REQUIRE(again);
    CHECK(again->get() == first->get()); // cached
    CHECK_FALSE(loader("../outside.vstyle"));
    CHECK_FALSE(loader("ui/none.vstyle"));

    REQUIRE(fs::write_text_atomic(root / "ui" / "menu.vstyle", "Panel { background: #0000ff; } Text { color: white; }").ok());
    std::filesystem::last_write_time(root / "ui" / "menu.vstyle", std::filesystem::last_write_time(root / "ui" / "menu.vstyle") + std::chrono::seconds(2));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    auto reloaded = loader("ui/menu.vstyle");
    REQUIRE(reloaded);
    CHECK((*reloaded)->rules.size() == 2);
    CHECK(same((*reloaded)->rules[0].declarations[0].value.color, {0, 0, 1, 1}));

    // UiStyle and UiCanvas.style_sheet serialize through their schemas.
    Scene s;
    const Entity canvas = s.create("Canvas");
    s.world().add<UiCanvasComponent>(canvas).style_sheet = "ui/menu.vstyle";
    const Entity e = node(s, canvas, "Title");
    classes(s, e, "title big");
    Scene loaded;
    REQUIRE(loaded.load(s.save()).ok());
    CHECK(loaded.world().get<UiCanvasComponent>(loaded.find_by_name("Canvas"))->style_sheet == "ui/menu.vstyle");
    CHECK(loaded.world().get<UiStyleComponent>(loaded.find_by_name("Title"))->classes == "title big");
    std::filesystem::remove_all(root);
}

TEST_CASE("ui style: class lists add, remove and test one word at a time") {
    std::string c;
    CHECK(add_style_class(c, "selected"));
    CHECK(c == "selected");
    CHECK_FALSE(add_style_class(c, "selected"));
    CHECK(add_style_class(c, "big"));
    CHECK(c == "selected big");
    CHECK(has_style_class(c, "big"));
    CHECK_FALSE(has_style_class(c, "bi"));
    CHECK_FALSE(has_style_class(c, ""));
    std::string messy = "  a,b   c ";
    CHECK(remove_style_class(messy, "b"));
    CHECK(messy == "a c");
    CHECK_FALSE(remove_style_class(messy, "b"));
    CHECK(remove_style_class(c, "selected"));
    CHECK(c == "big");
}
