// SPDX-License-Identifier: Apache-2.0
// Two Studios editing one scene together (ADR-2607): share, join with the invite, and every
// edit, undo and redo reaches the other side.
#include "doctest.h"
#include "editor_harness.hpp"

#include <chrono>
#include <thread>

using namespace gamut;
using namespace gamut::scene;
using gamut::test::editor_harness::Harness;

namespace {

// Runs both Studios until `pred` holds (at most 200 frames each). A software-rendered test frame
// takes up to a second, so between frames the network is also serviced a few times, as the
// frames of a Studio on a GPU would.
template <typename Pred> bool both_until(Harness& a, Harness& b, Pred pred) {
    for (int i = 0; i < 200; ++i) {
        if (pred()) return true;
        a.frames(1);
        b.frames(1);
        for (int k = 0; k < 4 && !pred(); ++k) {
            a.ed->update_collab();
            b.ed->update_collab();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }
    return pred();
}

std::string name_of(Scene& s, const Uuid& id) {
    const Entity e = s.find(id);
    if (e.is_null()) return {};
    const Name* n = s.world().get<Name>(e);
    return n ? n->value : std::string();
}

} // namespace

TEST_CASE("studio collaboration: two Studios edit one scene together (ADR-2607)") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness a, b;
    REQUIRE(a.init());
    REQUIRE(b.init());
    REQUIRE(a.ed->create_project(a.dir / "Game", "Game", "3d").ok());
    REQUIRE(b.ed->create_project(b.dir / "Game", "Game", "3d").ok()); // the same project, checked out twice
    a.frames(1);
    b.frames(1);
    a.ed->set_collab_name("Ana");
    b.ed->set_collab_name("Ben");

    // Nothing to set up: Share, then Join with the invite.
    REQUIRE(a.ed->collab_share().ok());
    const std::string invite = a.ed->collab_invite();
    REQUIRE(invite.starts_with("gamut://collab/"));
    CHECK(a.ed->show_collaboration());
    CHECK_FALSE(a.ed->collab_share().ok()); // already sharing

    // A cube Ben will see arrive with the scene.
    const Entity cube = a.ed->create_entity(editor::Primitive::Cube);
    const Uuid cube_id = a.ed->edit_scene().uuid(cube);

    REQUIRE(b.ed->collab_join(invite).ok());
    const bool joined = both_until(a, b, [&] { return b.ed->collab_session() && b.ed->collab_session()->live(); });
    if (!joined)
        for (const auto& line : b.ed->collab_activity())
            MESSAGE("Ben's activity: " << line);
    REQUIRE(joined);
    CHECK_FALSE(b.ed->edit_scene().find(cube_id).is_null());
    CHECK(b.ed->scene_path() == "scenes/main.vscene"); // Save writes the same scene in Ben's checkout
    CHECK(b.ed->edit_scene().size() == a.ed->edit_scene().size());
    CHECK(a.ed->collab_session()->users().size() == 2);

    // Ben renames the cube: Ana sees it.
    b.ed->rename(b.ed->edit_scene().find(cube_id), "Ben's crate");
    REQUIRE(both_until(a, b, [&] { return name_of(a.ed->edit_scene(), cube_id) == "Ben's crate"; }));
    CHECK(a.ed->dirty()); // Ana's scene changed and needs saving

    // Ana deletes it, Ben sees it go, and Ana's undo brings it back for both.
    a.ed->select(a.ed->edit_scene().find(cube_id));
    a.ed->delete_selected();
    REQUIRE(both_until(a, b, [&] { return b.ed->edit_scene().find(cube_id).is_null(); }));
    a.ed->undo();
    REQUIRE(both_until(a, b, [&] { return name_of(b.ed->edit_scene(), cube_id) == "Ben's crate"; }));
    a.ed->redo();
    REQUIRE(both_until(a, b, [&] { return b.ed->edit_scene().find(cube_id).is_null(); }));

    // Ben creates something: Ana gets it.
    const Entity sphere = b.ed->create_entity(editor::Primitive::Sphere);
    const Uuid sphere_id = b.ed->edit_scene().uuid(sphere);
    REQUIRE(both_until(a, b, [&] { return !a.ed->edit_scene().find(sphere_id).is_null(); }));

    // Presence: Ana sees what Ben selected.
    b.ed->select(b.ed->edit_scene().find(sphere_id));
    REQUIRE(both_until(a, b, [&] {
        for (const auto& u : a.ed->collab_session()->users())
            if (u.name == "Ben" && !u.presence.selection.empty() && u.presence.selection.front() == sphere_id)
                return true;
        return false;
    }));

    // Ana makes Ben a viewer: his edits no longer go through and his scene stays the shared one.
    REQUIRE(a.ed->collab_session()->host()->set_permission(b.ed->collab_session()->me(), collab::Permission::Viewer));
    REQUIRE(both_until(a, b, [&] { return !b.ed->collab_session()->can_edit(); }));
    b.ed->rename(b.ed->edit_scene().find(sphere_id), "Not allowed");
    int pumped = 0; // let anything that would arrive arrive (about 10 frames and 40 network updates)
    (void)both_until(a, b, [&] { return ++pumped > 50; });
    CHECK(name_of(a.ed->edit_scene(), sphere_id) != "Not allowed");
    CHECK(name_of(b.ed->edit_scene(), sphere_id) != "Not allowed");

    // Stopping the share ends the session for Ben, who keeps the scene.
    a.ed->collab_leave();
    CHECK_FALSE(a.ed->in_collab_session());
    REQUIRE(both_until(a, b, [&] { return !b.ed->in_collab_session(); }));
    CHECK_FALSE(b.ed->edit_scene().find(sphere_id).is_null());
    CHECK_FALSE(b.ed->collab_activity().empty());
}

TEST_CASE("studio collaboration: joining refuses to throw away unsaved work, and bad invites explain themselves") {
    GAMUT_REQUIRE_GPU_OR_SKIP();
    Harness h;
    REQUIRE(h.init());
    REQUIRE(h.ed->create_project(h.dir / "Game", "Game", "3d").ok());
    h.frames(1);
    auto bad = h.ed->collab_join("hello");
    REQUIRE_FALSE(bad.ok());
    CHECK(bad.error().message.find("not a Gamut invite") != std::string::npos);
    (void)h.ed->create_entity(editor::Primitive::Cube);
    REQUIRE(h.ed->dirty());
    const std::string invite = "gamut://collab/127.0.0.1:41990/" + std::string(64, '1') + "/pw";
    auto unsaved = h.ed->collab_join(invite);
    REQUIRE_FALSE(unsaved.ok());
    CHECK(unsaved.error().message.find("unsaved") != std::string::npos);
    CHECK_FALSE(h.ed->in_collab_session());
    // New Scene while sharing ends the session (the shared scene is gone).
    REQUIRE(h.ed->save_scene().ok());
    REQUIRE(h.ed->collab_share().ok());
    h.ed->new_scene();
    CHECK_FALSE(h.ed->in_collab_session());
}
