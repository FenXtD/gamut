// SPDX-License-Identifier: Apache-2.0
// Extra viewports and Quad View (ADR-1065).
#include "../render/gpu_fixture.hpp"
#include "gamut/core/fs.hpp"
#include "gamut/editor/editor.hpp"
#include "gamut/gameplay/gameplay.hpp"
#include "gamut/ui/ui.hpp"

#include <imgui.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>

using namespace gamut;
using namespace gamut::scene;
using gamut::test::gpu;
namespace sfs = std::filesystem;

namespace {

struct Harness {
    std::unique_ptr<ui::UiContext> ui;
    std::unique_ptr<editor::Editor> ed;
    sfs::path dir;

    bool init() {
        auto& ctx = *gpu().ctx;
        dir = sfs::temp_directory_path() / ("gamut_views_" + Uuid::generate().to_string().substr(0, 8));
        sfs::create_directories(dir);
        auto u = ui::UiContext::create(ctx, rhi::Format::RGBA8_UNORM, nullptr, nullptr);
        if (!u) return false;
        ui = std::move(u).value();
        editor::EditorOptions o;
        o.recent_file = dir / "recent.json";
        o.default_project_dir = dir;
        o.diagnostics_dir = dir / "diagnostics";
        auto e = editor::Editor::create(ctx, *ui, nullptr, nullptr, o);
        if (!e) return false;
        ed = std::move(e).value();
        ed->set_viewport_size_override(320, 180);
        return true;
    }
    void frames(int n) {
        auto& dev = gpu().ctx->device();
        for (int i = 0; i < n; ++i) {
            ui->new_frame(1.0f / 60.0f, {1280.0f, 720.0f});
            ed->frame(1.0f / 60.0f);
            auto cmd = dev.begin_commands();
            REQUIRE(ed->render(cmd).ok());
            REQUIRE(ui->prepare(cmd).ok());
            cmd.submit_and_wait();
        }
    }
    std::vector<std::uint8_t> read(rhi::TextureHandle t) {
        auto px = gpu().ctx->device().read_texture(t);
        REQUIRE(px.ok());
        return std::move(px).value();
    }
    ~Harness() {
        ed.reset();
        ui.reset();
        std::error_code ec;
        sfs::remove_all(dir, ec);
    }
};

constexpr std::uint32_t kW = 160, kH = 90;

// Largest channel difference between the centres of two RGBA8 frames.
int centre_diff(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    const std::size_t i = (static_cast<std::size_t>(kH / 2) * kW + kW / 2) * 4;
    int m = 0;
    for (int c = 0; c < 3; ++c) m = std::max(m, std::abs(int(a[i + c]) - int(b[i + c])));
    return m;
}

} // namespace

TEST_CASE("editor: Quad View opens Top, Front and Right views with their own cameras (ADR-1065)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Views", "Views", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK(ed.extra_viewports_open() == 0);
    CHECK_FALSE(ed.quad_view());

    // A cube far from the template's camera and sun, with the main camera on it.
    const Entity cube = ed.create_entity(editor::Primitive::Cube);
    ed.active_scene().world().get<Transform>(cube)->position = {20, 0.5f, 20};
    ed.select(cube);
    ed.frame_selected();
    const editor::EditorCamera main_before = ed.editor_camera();

    ed.set_quad_view(true);
    CHECK(ed.quad_view());
    REQUIRE(ed.extra_viewports_open() == 3);
    CHECK(ed.extra_viewport_view(0) == editor::ViewportView::Top);
    CHECK(ed.extra_viewport_view(1) == editor::ViewportView::Front);
    CHECK(ed.extra_viewport_view(2) == editor::ViewportView::Right);
    for (int i = 0; i < editor::Editor::kExtraViewports; ++i) {
        CHECK(ed.extra_viewport_camera(i)->target == main_before.target); // they start on the main focus
        ed.set_extra_viewport_size(i, kW, kH);
    }
    h.frames(2);
    for (int i = 0; i < editor::Editor::kExtraViewports; ++i) {
        CAPTURE(i);
        CHECK(ed.extra_viewport_renders(i) >= 2);
        CHECK(ed.extra_viewport_texture(i));
    }
    // Opening and rendering the extra views leaves the main camera alone.
    CHECK(ed.editor_camera().target == main_before.target);
    CHECK(ed.editor_camera().view == main_before.view);
    CHECK(ed.editor_camera().distance == main_before.distance);

    // The Top view sees the cube in its centre; moving the cube away changes that pixel.
    const auto with_cube = h.read(ed.extra_viewport_texture(0));
    CHECK(ed.pick_in_extra_viewport(0, {kW / 2.0f, kH / 2.0f}, {float(kW), float(kH)}) == cube);
    CHECK(ed.pick_in_extra_viewport(0, {1.0f, 1.0f}, {float(kW), float(kH)}).is_null()); // empty ground
    ed.active_scene().world().get<Transform>(cube)->position = {500, 0.5f, 500};
    h.frames(1);
    const auto without_cube = h.read(ed.extra_viewport_texture(0));
    CHECK(centre_diff(with_cube, without_cube) > 20);

    // Frame Selected in one view moves only that view's camera.
    ed.frame_selected_in_extra_viewport(1);
    CHECK(ed.extra_viewport_camera(1)->target.x == doctest::Approx(500.0f));
    CHECK(ed.extra_viewport_camera(0)->target.x == doctest::Approx(20.0f));
    CHECK(ed.editor_camera().target.x == doctest::Approx(main_before.target.x));

    // Changing one view's projection; perspective views can follow the main camera.
    ed.set_extra_viewport_view(2, editor::ViewportView::Perspective);
    CHECK(ed.extra_viewport_view(2) == editor::ViewportView::Perspective);
    ed.match_extra_viewport_to_main(2);
    CHECK(ed.extra_viewport_camera(2)->yaw == doctest::Approx(ed.editor_camera().yaw));
    CHECK(ed.extra_viewport_camera(2)->distance == doctest::Approx(ed.editor_camera().distance));

    // Closing one view leaves Quad View but keeps the others.
    ed.set_extra_viewport_open(0, false);
    CHECK_FALSE(ed.quad_view());
    CHECK(ed.extra_viewports_open() == 2);
    const auto renders = ed.extra_viewport_renders(0);
    h.frames(1);
    CHECK(ed.extra_viewport_renders(0) == renders); // closed views cost nothing
}

TEST_CASE("editor: extra viewports are remembered per project (ADR-1065)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    const sfs::path root = h.dir / "Remember";
    REQUIRE(h.ed->create_project(root, "Remember", "empty").ok());
    h.frames(1);
    auto& ed = *h.ed;
    REQUIRE(ed.save_scene().ok());
    ed.set_extra_viewport_open(1, true);
    ed.set_extra_viewport_view(1, editor::ViewportView::Back);
    editor::EditorCamera c = *ed.extra_viewport_camera(1);
    c.target = {3, 4, 5};
    c.distance = 12.0f;
    ed.set_extra_viewport_camera(1, c);
    const sfs::path file = root / ".gamut" / "viewports.json";
    REQUIRE(sfs::exists(file));

    REQUIRE(ed.open_project(root).ok());
    h.frames(1);
    CHECK(ed.extra_viewports_open() == 1);
    REQUIRE(ed.extra_viewport_open(1));
    CHECK(ed.extra_viewport_view(1) == editor::ViewportView::Back);
    CHECK(ed.extra_viewport_camera(1)->target == math::Vec3{3, 4, 5});
    CHECK(ed.extra_viewport_camera(1)->distance == doctest::Approx(12.0f));

    // A damaged file is ignored, not fatal; closing every view removes the file.
    REQUIRE(fs::write_text_atomic(file, R"({"format": "gamut.viewports", "views": [{"open": true, "view": "Nope", "distance": "x", "target": [1e30, null]}]})").ok());
    REQUIRE(ed.open_project(root).ok());
    h.frames(1);
    REQUIRE(ed.extra_viewport_open(0));
    CHECK(ed.extra_viewport_view(0) == editor::ViewportView::Perspective);
    CHECK(std::isfinite(ed.extra_viewport_camera(0)->distance));
    ed.set_extra_viewport_open(0, false);
    CHECK_FALSE(sfs::exists(file));
}

TEST_CASE("editor: the transform gizmo drags in an extra viewport with that view's camera (ADR-1514)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Gizmo", "Gizmo", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity cube = ed.create_entity(editor::Primitive::Cube);
    ed.active_scene().world().get<Transform>(cube)->position = {4, 0.5f, -3};
    ed.active_scene().update_transforms();
    ed.select(cube);
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    ed.gizmo_settings().snap = false;
    const editor::EditorCamera main_before = ed.editor_camera();

    ed.set_extra_viewport_open(0, true);
    ed.set_extra_viewport_view(0, editor::ViewportView::Top);
    editor::EditorCamera c = *ed.extra_viewport_camera(0);
    c.target = {4, 0.5f, -3};
    c.distance = 10.0f; // ten metres of ground from top to bottom
    ed.set_extra_viewport_camera(0, c);
    h.frames(3);
    const auto rect = ed.extra_viewport_screen_rect(0);
    REQUIRE(rect);
    const math::Vec2 size{(*rect)[2], (*rect)[3]};
    REQUIRE(size.x > 100.0f);
    REQUIRE(size.y > 100.0f);
    const auto pivot = ed.extra_viewport_project(0, {4, 0.5f, -3}, size);
    const auto along_x = ed.extra_viewport_project(0, {5, 0.5f, -3}, size);
    REQUIRE(pivot);
    REQUIRE(along_x);
    math::Vec2 dir{along_x->x - pivot->x, along_x->y - pivot->y};
    const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y);
    REQUIRE(len > 1.0f);
    const float px_per_m = len;
    dir = {dir.x / len, dir.y / len};
    // A point on the X arrow, in screen space.
    const float hx = (*rect)[0] + pivot->x + dir.x * 60.0f, hy = (*rect)[1] + pivot->y + dir.y * 60.0f;

    ImGuiIO& io = ImGui::GetIO();
    const std::size_t undo_before = ed.undo_stack().position();
    // A click on the handle without moving neither moves the cube nor changes the selection.
    io.AddMousePosEvent(hx, hy);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(1);
    CHECK(ed.selected() == cube);
    CHECK(ed.active_scene().world().get<Transform>(cube)->position.x == doctest::Approx(4.0f));
    CHECK(ed.undo_stack().position() == undo_before);

    // Dragging the X arrow 80 pixels moves the cube along X only, by what the Top view shows.
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    for (int k = 1; k <= 4; ++k) {
        io.AddMousePosEvent(hx + dir.x * 20.0f * float(k), hy + dir.y * 20.0f * float(k));
        h.frames(1);
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(1);
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
    const math::Vec3 moved = ed.active_scene().world().get<Transform>(cube)->position;
    MESSAGE("moved to x=" << moved.x << " (expected " << 4.0f + 80.0f / px_per_m << ")");
    CHECK(moved.x == doctest::Approx(4.0f + 80.0f / px_per_m).epsilon(0.05));
    CHECK(moved.y == doctest::Approx(0.5f));
    CHECK(moved.z == doctest::Approx(-3.0f));
    CHECK(ed.selected() == cube);
    REQUIRE(ed.undo_stack().position() == undo_before + 1);
    // The main camera is untouched, and one undo puts the cube back.
    CHECK(ed.editor_camera().target == main_before.target);
    CHECK(ed.editor_camera().view == main_before.view);
    ed.undo();
    CHECK(ed.active_scene().world().get<Transform>(cube)->position.x == doctest::Approx(4.0f));

    // Closing the view in the middle of a drag cancels it.
    io.AddMousePosEvent(hx, hy);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    io.AddMousePosEvent(hx + dir.x * 40.0f, hy + dir.y * 40.0f);
    h.frames(1);
    ed.set_extra_viewport_open(0, false);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
    CHECK(ed.active_scene().world().get<Transform>(cube)->position.x == doctest::Approx(4.0f));
    CHECK(ed.undo_stack().position() == undo_before);
}

TEST_CASE("editor: box selection and asset drops work in an extra viewport (ADR-1516)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Box", "Box", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    const Entity a = ed.create_entity(editor::Primitive::Cube);
    const Entity b = ed.create_entity(editor::Primitive::Cube);
    ed.active_scene().world().get<Transform>(a)->position = {4, 0.5f, -3};
    ed.active_scene().world().get<Transform>(b)->position = {8, 0.5f, -3};
    ed.active_scene().update_transforms();
    ed.clear_selection();

    ed.set_extra_viewport_open(0, true);
    ed.set_extra_viewport_view(0, editor::ViewportView::Top);
    editor::EditorCamera c = *ed.extra_viewport_camera(0);
    c.target = {6, 0.5f, -3};
    c.distance = 10.0f;
    ed.set_extra_viewport_camera(0, c);
    h.frames(3);
    const auto rect = ed.extra_viewport_screen_rect(0);
    REQUIRE(rect);
    const math::Vec2 size{(*rect)[2], (*rect)[3]};
    const auto pa = ed.extra_viewport_project(0, {4, 0.5f, -3}, size);
    const auto pb = ed.extra_viewport_project(0, {8, 0.5f, -3}, size);
    REQUIRE(pa);
    REQUIRE(pb);
    REQUIRE(pb->x - pa->x > 40.0f);

    // A left drag around the first cube in the Top view selects it and not the other one.
    ImGuiIO& io = ImGui::GetIO();
    const float x0 = (*rect)[0] + pa->x - 30.0f, y0 = (*rect)[1] + pa->y - 30.0f;
    const float x1 = (*rect)[0] + pa->x + 30.0f, y1 = (*rect)[1] + pa->y + 30.0f;
    io.AddMousePosEvent(x0, y0);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    io.AddMousePosEvent((x0 + x1) * 0.5f, (y0 + y1) * 0.5f);
    h.frames(1);
    io.AddMousePosEvent(x1, y1);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(1);
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
    REQUIRE(ed.selection().size() == 1);
    CHECK(ed.selected() == a);
    // The same through the API, additive: a box around the second cube adds it.
    CHECK(ed.box_select_in_extra_viewport(0, {pb->x - 30, pb->y - 30}, {pb->x + 30, pb->y + 30}, size, true) == 1);
    CHECK(ed.selection().size() == 2);

    // A prefab dropped on the Top view lands on that view's focus point, as one undo step.
    auto prefab = ed.create_prefab(b);
    REQUIRE(prefab.ok());
    c.target = {30, 0, 40};
    ed.set_extra_viewport_camera(0, c);
    const math::Vec3 main_target = ed.editor_camera().target;
    const std::size_t undo_before = ed.undo_stack().position();
    const Entity dropped = ed.drop_asset_in_viewport(prefab.value(), 0);
    REQUIRE_FALSE(dropped.is_null());
    const math::Vec3 at = ed.active_scene().world().get<Transform>(dropped)->position;
    CHECK(at.x == doctest::Approx(30.0f));
    CHECK(at.z == doctest::Approx(40.0f));
    CHECK(ed.undo_stack().position() == undo_before + 1);
    CHECK(ed.editor_camera().target == main_target); // the main camera is left alone
    // The main viewport still drops on its own focus point; other asset kinds are ignored.
    const Entity in_main = ed.drop_asset_in_viewport(prefab.value());
    REQUIRE_FALSE(in_main.is_null());
    CHECK(ed.active_scene().world().get<Transform>(in_main)->position.x == doctest::Approx(main_target.x));
    CHECK(ed.drop_asset_in_viewport(Uuid::generate(), 0).is_null());
}

TEST_CASE("editor: a dropped asset lands under the pointer, resting on the surface there (ADR-1517)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Drop", "Drop", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.active_scene();
    // A 40 m floor with its top at y = 0 and a 2 m crate on it; a unit cube prefab to drop.
    const Entity floor = ed.create_entity(editor::Primitive::Cube);
    s.world().get<Transform>(floor)->position = {0, -0.5f, 0};
    s.world().get<Transform>(floor)->scale = {40, 1, 40};
    const Entity crate = ed.create_entity(editor::Primitive::Cube);
    s.world().get<Transform>(crate)->position = {6, 1, 0};
    s.world().get<Transform>(crate)->scale = {2, 2, 2};
    const Entity unit = ed.create_entity(editor::Primitive::Cube);
    s.world().get<Transform>(unit)->position = {0, 50, 0};
    s.update_transforms();
    auto prefab = ed.create_prefab(unit);
    REQUIRE(prefab.ok());

    ed.set_extra_viewport_open(0, true);
    ed.set_extra_viewport_view(0, editor::ViewportView::Top);
    editor::EditorCamera c = *ed.extra_viewport_camera(0);
    c.target = {3, 0, 0};
    c.distance = 30.0f;
    ed.set_extra_viewport_camera(0, c);
    h.frames(2);
    const auto rect = ed.extra_viewport_screen_rect(0);
    REQUIRE(rect);
    const math::Vec2 size{(*rect)[2], (*rect)[3]};
    const auto px = [&](math::Vec3 w) {
        const auto p = ed.extra_viewport_project(0, w, size);
        REQUIRE(p);
        return *p;
    };

    // On the floor: the cube's bottom sits on y = 0 where the pointer is.
    const std::size_t undo_before = ed.undo_stack().position();
    const Entity a = ed.drop_asset_in_viewport(prefab.value(), 0, px({-4, 0, 3}), size);
    REQUIRE_FALSE(a.is_null());
    math::Vec3 p = s.world().get<Transform>(a)->position;
    CHECK(p.x == doctest::Approx(-4.0f).epsilon(0.02));
    CHECK(p.z == doctest::Approx(3.0f).epsilon(0.02));
    CHECK(p.y == doctest::Approx(0.5f).epsilon(0.001));
    CHECK(ed.undo_stack().position() == undo_before + 1);
    // Undo removes it; redo brings it back where it rested, not where it was first placed.
    ed.undo();
    CHECK(s.find(s.uuid(a)).is_null());
    ed.redo();
    bool found = false;
    s.world().each<Transform>([&](Entity, const Transform& t) {
        if (std::abs(t.position.x + 4.0f) < 0.1f && std::abs(t.position.z - 3.0f) < 0.1f) {
            found = true;
            CHECK(t.position.y == doctest::Approx(0.5f).epsilon(0.001));
        }
    });
    CHECK(found);

    // On the crate: it rests on the crate's top at y = 2.
    const Entity b = ed.drop_asset_in_viewport(prefab.value(), 0, px({6, 2, 0}), size);
    REQUIRE_FALSE(b.is_null());
    p = s.world().get<Transform>(b)->position;
    CHECK(p.x == doctest::Approx(6.0f).epsilon(0.02));
    CHECK(p.y == doctest::Approx(2.5f).epsilon(0.001));

    // Past the floor's edge nothing is hit: the ground plane y = 0 catches it.
    editor::EditorCamera far = c;
    far.target = {60, 0, 0};
    ed.set_extra_viewport_camera(0, far);
    const Entity d = ed.drop_asset_in_viewport(prefab.value(), 0, px({65, 0, 0}), size);
    REQUIRE_FALSE(d.is_null());
    p = s.world().get<Transform>(d)->position;
    CHECK(p.x == doctest::Approx(65.0f).epsilon(0.02));
    CHECK(p.y == doctest::Approx(0.5f).epsilon(0.001));

    // Without a pointer position it still lands on the view's focus point.
    const Entity f = ed.drop_asset_in_viewport(prefab.value(), 0);
    REQUIRE_FALSE(f.is_null());
    CHECK(s.world().get<Transform>(f)->position.x == doctest::Approx(60.0f));
}

TEST_CASE("editor: spline points and joint handles drag in an extra viewport (ADR-1520)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Handles", "Handles", "empty").ok());
    h.frames(2);
    auto& ed = *h.ed;
    Scene& s = ed.active_scene();
    const Entity road = s.create("Road");
    s.world().get<Transform>(road)->position = {0, 0, -3};
    auto& sp = s.world().add<gameplay::SplineComponent>(road);
    sp.points = {{-2, 0, 0}, {2, 0, 0}};
    sp.type = gameplay::SplineType::Linear;
    const Entity door = s.create("Door");
    s.world().get<Transform>(door)->position = {0, 0, 2};
    s.world().add<physics::JointComponent>(door).type = physics::JointComponent::Type::Point;
    s.update_transforms();
    ed.gizmo_settings().snap = false;

    ed.set_extra_viewport_open(0, true);
    ed.set_extra_viewport_view(0, editor::ViewportView::Top);
    editor::EditorCamera c = *ed.extra_viewport_camera(0);
    c.target = {0, 0, -0.5f};
    c.distance = 12.0f;
    ed.set_extra_viewport_camera(0, c);
    h.frames(3);
    const auto rect = ed.extra_viewport_screen_rect(0);
    REQUIRE(rect);
    const math::Vec2 size{(*rect)[2], (*rect)[3]};
    ImGuiIO& io = ImGui::GetIO();
    // Drags from world `from` to world `to` with the real mouse in the Top view.
    const auto drag = [&](math::Vec3 from, math::Vec3 to) {
        const auto a = ed.extra_viewport_project(0, from, size), b = ed.extra_viewport_project(0, to, size);
        REQUIRE(a);
        REQUIRE(b);
        const float x0 = (*rect)[0] + a->x, y0 = (*rect)[1] + a->y, x1 = (*rect)[0] + b->x, y1 = (*rect)[1] + b->y;
        io.AddMousePosEvent(x0, y0);
        h.frames(1);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        h.frames(1);
        for (int k = 1; k <= 4; ++k) {
            io.AddMousePosEvent(x0 + (x1 - x0) * float(k) / 4.0f, y0 + (y1 - y0) * float(k) / 4.0f);
            h.frames(1);
        }
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        h.frames(1);
        io.AddMousePosEvent(-1000, -1000);
        h.frames(1);
    };

    // The spline's second point moves 1 m along X in the Top view; the selection stays.
    ed.select(road);
    h.frames(1);
    const std::size_t undo0 = ed.undo_stack().position();
    drag({2, 0, -3}, {3, 0, -3});
    const auto& pts = s.world().get<gameplay::SplineComponent>(road)->points;
    MESSAGE("spline point at x=" << pts[1].x);
    CHECK(pts[1].x == doctest::Approx(3.0f).epsilon(0.03));
    CHECK(std::abs(pts[1].z) < 0.05f);
    CHECK(pts[0] == math::Vec3{-2, 0, 0});
    CHECK(ed.selected() == road);
    CHECK(s.world().get<Transform>(road)->position == math::Vec3{0, 0, -3});
    REQUIRE(ed.undo_stack().position() == undo0 + 1);

    // The joint anchor sits on the transform gizmo's pivot; the joint handle wins and moves.
    ed.select(door);
    ed.gizmo_settings().mode = editor::gizmo::Mode::Translate;
    h.frames(1);
    drag({0, 0, 2}, {0, 0, 1});
    const auto* j = s.world().get<physics::JointComponent>(door);
    MESSAGE("anchor at z=" << j->anchor.z);
    CHECK(j->anchor.z == doctest::Approx(-1.0f).epsilon(0.03));
    CHECK(s.world().get<Transform>(door)->position == math::Vec3{0, 0, 2});
    REQUIRE(ed.undo_stack().position() == undo0 + 2);
    CHECK(ed.undo_stack().commands()[ed.undo_stack().position() - 1].label == "Move Joint Anchor");
    ed.undo();
    CHECK(s.world().get<physics::JointComponent>(door)->anchor == math::Vec3{});
}

TEST_CASE("editor: the terrain brush paints in an extra viewport (ADR-1521)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Brush", "Brush", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    auto made = ed.create_terrain();
    REQUIRE(made.ok());
    Scene& s = ed.edit_scene();
    const Entity t = *made;
    h.frames(2);
    auto data = s.world().get<terrain::TerrainRuntime>(t)->data;
    REQUIRE(data);
    const std::size_t centre = data->index(64, 64);
    const float original = data->heights[centre];
    const math::Vec3 p = s.world().get<Transform>(t)->position;
    ed.select(t, false);
    ed.set_terrain_tool(true);
    ed.terrain_brush() = {.mode = terrain::BrushMode::Raise, .radius = 10, .strength = 1};
    const editor::EditorCamera main_before = ed.editor_camera();

    ed.set_extra_viewport_open(0, true);
    ed.set_extra_viewport_view(0, editor::ViewportView::Top);
    editor::EditorCamera c = *ed.extra_viewport_camera(0);
    c.target = p;
    c.distance = 60.0f;
    ed.set_extra_viewport_camera(0, c);
    h.frames(3);
    const auto rect = ed.extra_viewport_screen_rect(0);
    REQUIRE(rect);
    const math::Vec2 size{(*rect)[2], (*rect)[3]};
    const auto at = ed.extra_viewport_project(0, p, size);
    REQUIRE(at);
    ImGuiIO& io = ImGui::GetIO();
    const std::size_t undo_before = ed.undo_stack().position();
    io.AddMousePosEvent((*rect)[0] + at->x, (*rect)[1] + at->y);
    h.frames(1);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    h.frames(1);
    CHECK(ed.terrain_stroke_active());
    for (int k = 1; k <= 4; ++k) {
        io.AddMousePosEvent((*rect)[0] + at->x + float(k) * 3.0f, (*rect)[1] + at->y);
        h.frames(1);
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    h.frames(1);
    io.AddMousePosEvent(-1000, -1000);
    h.frames(1);
    CHECK_FALSE(ed.terrain_stroke_active());
    MESSAGE("height " << original << " -> " << data->heights[centre]);
    CHECK(data->heights[centre] > original);
    CHECK(ed.undo_stack().position() == undo_before + 1);
    // Painting neither changed the selection nor moved the cameras.
    CHECK(ed.selected() == t);
    CHECK(ed.editor_camera().target == main_before.target);
    CHECK(ed.extra_viewport_camera(0)->target == p);
    ed.undo();
    CHECK(data->heights[centre] == doctest::Approx(original));
}

TEST_CASE("editor: the Path Traced view refines the scene through the GPU path tracer (ADR-2431)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Traced", "Traced", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK_FALSE(ed.reference_view());
    const auto lit = h.read(ed.viewport_texture());
    ed.set_reference_view(true);
    h.frames(3);
    INFO(ed.reference_view_status());
    REQUIRE(ed.reference_view_status().empty());
    CHECK(ed.reference_view_samples() == 3 * editor::Editor::kReferenceSamplesPerFrame);
    const auto traced = h.read(ed.viewport_texture());
    REQUIRE(traced.size() == lit.size());
    // Something lit is visible, and it is not the rasterised frame.
    std::uint64_t sum = 0, changed = 0;
    for (std::size_t i = 0; i < traced.size(); i += 4) {
        sum += traced[i] + traced[i + 1] + traced[i + 2];
        changed += traced[i] != lit[i] || traced[i + 1] != lit[i + 1];
    }
    CHECK(sum / (traced.size() / 4) > 30);
    CHECK(changed > traced.size() / 40);
    // Moving the camera restarts the estimate; an edit re-gathers the scene.
    ed.camera().yaw += 0.3f;
    h.frames(1);
    CHECK(ed.reference_view_samples() == editor::Editor::kReferenceSamplesPerFrame);
    ed.create_entity(editor::Primitive::Cube);
    h.frames(2);
    CHECK(ed.reference_view_samples() == 2 * editor::Editor::kReferenceSamplesPerFrame);
    // Back to the rasterised view; the tracer's buffers are freed.
    ed.set_reference_view(false);
    h.frames(1);
    CHECK(ed.reference_view_samples() == 0);
}

TEST_CASE("editor: the Path Traced view is denoised at doubling sample counts (ADR-2443)") {
    static_assert(!editor::Editor::reference_denoise_due(1) && !editor::Editor::reference_denoise_due(3));
    static_assert(editor::Editor::reference_denoise_due(4) && editor::Editor::reference_denoise_due(32));
    static_assert(!editor::Editor::reference_denoise_due(65) && editor::Editor::reference_denoise_due(128));
    static_assert(!editor::Editor::reference_denoise_due(96) && editor::Editor::reference_denoise_due(192));
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Denoised", "Denoised", "3d").ok());
    h.frames(2);
    auto& ed = *h.ed;
    CHECK(ed.reference_view_denoise()); // on by default
    ed.set_reference_view(true);
    h.frames(3);
    REQUIRE(ed.reference_view_status().empty());
    CHECK_FALSE(ed.reference_view_shown_denoised()); // raw below 4 samples
    CHECK(ed.reference_view_shown_samples() == 3);
    h.frames(1);
    INFO(ed.reference_view_status());
    CHECK(ed.reference_view_shown_denoised());
    CHECK(ed.reference_view_shown_samples() == 4);
    const auto filtered = h.read(ed.viewport_texture());
    h.frames(2); // 6 samples: not due, the 4-sample denoised frame stays
    CHECK(ed.reference_view_samples() == 6);
    CHECK(ed.reference_view_shown_samples() == 4);
    // Turning it off shows the raw estimate at once; the filter smooths neighbouring pixels.
    ed.set_reference_view_denoise(false);
    h.frames(1);
    CHECK_FALSE(ed.reference_view_shown_denoised());
    CHECK(ed.reference_view_shown_samples() == 7);
    const auto raw = h.read(ed.viewport_texture());
    REQUIRE(raw.size() == filtered.size());
    auto roughness = [](const std::vector<std::uint8_t>& px) {
        double sum = 0;
        for (std::size_t i = 4; i < px.size(); i += 4) sum += std::abs(int(px[i]) - int(px[i - 4]));
        return sum;
    };
    MESSAGE("neighbour differences: raw " << roughness(raw) << ", denoised " << roughness(filtered));
    CHECK(roughness(filtered) < roughness(raw));
}
