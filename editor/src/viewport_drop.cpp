// SPDX-License-Identifier: Apache-2.0
// Assets dropped on a viewport (ADR-1516, ADR-1517): a model or prefab dragged from the Assets
// panel lands where the pointer is, resting on the surface under it, as in Unreal and Unity.
#include "gamut/editor/editor.hpp"

#include "gamut/runtime/scene_view.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace gamut::editor {

using namespace scene;

namespace {

// World box of every mesh in `root`'s subtree (false: no mesh).
template <typename Bounds> bool subtree_box(Scene& s, Entity root, Bounds&& bounds, math::Aabb& box) {
    constexpr float kBig = std::numeric_limits<float>::max();
    box = {{kBig, kBig, kBig}, {-kBig, -kBig, -kBig}};
    bool any = false;
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const Entity e = stack.back();
        stack.pop_back();
        for (const Entity c : s.children(e)) stack.push_back(c);
        bool mesh = false;
        const math::Aabb local = bounds(e, &mesh);
        if (!mesh) continue;
        const math::Mat4 m = s.world_matrix(e);
        for (int i = 0; i < 8; ++i) {
            const math::Vec3 c =
                m.transform_point({i & 1 ? local.max.x : local.min.x, i & 2 ? local.max.y : local.min.y, i & 4 ? local.max.z : local.min.z});
            box.min = math::min(box.min, c);
            box.max = math::max(box.max, c);
            any = true;
        }
    }
    return any;
}

} // namespace

Entity Editor::drop_asset_in_viewport(const Uuid& asset, int view, std::optional<math::Vec2> pixel, math::Vec2 size) {
    if (!db_) return kNullEntity;
    const assets::AssetRecord* rec = db_->find(asset);
    if (!rec || (rec->kind != assets::AssetKind::Model && rec->kind != assets::AssetKind::Prefab)) return kNullEntity;
    const bool extra = view >= 0 && view < kExtraViewports && extra_viewport_open(view);
    if (pixel && (size.x <= 0.0f || size.y <= 0.0f)) pixel.reset();
    Scene& s = active_scene();
    const bool two_d = runtime::scene_view_mode(s) == runtime::ViewMode::TwoD;

    // Where the pointer points, seen through the view's camera.
    std::optional<math::Vec3> at;
    math::Vec3 normal{0, 1, 0};
    const EditorCamera& cam = extra ? *extra_viewport_camera(view) : camera_;
    if (pixel) {
        const EditorCamera saved = camera_;
        camera_ = cam;
        if (two_d) {
            const math::Vec2 w = camera_.camera2d(size.y).screen_to_world(*pixel, size.x, size.y);
            at = math::Vec3{w.x, w.y, 0.0f};
        } else {
            const gizmo::View::Ray ray = gizmo_view(size).ray(*pixel);
            if (const auto hit = raycast_surfaces(ray.origin, ray.direction, 1e5f, {})) {
                at = hit->point;
                normal = hit->normal;
            } else if (ray.direction.y < -1e-4f) { // the ground plane, when nothing is under the pointer
                const float t = -ray.origin.y / ray.direction.y;
                if (t > 0.0f && t < 1e5f) at = ray.origin + ray.direction * t;
            }
        }
        camera_ = saved;
    }

    // instantiate_* place at the camera target: lend it the drop point (or the view's focus).
    const math::Vec3 main_target = camera_.target;
    camera_.target = at ? *at : cam.target;
    const Entity e = rec->kind == assets::AssetKind::Model ? instantiate_asset(asset) : instantiate_prefab(asset);
    camera_.target = main_target;
    if (e.is_null() || !at || two_d) return e;

    // Rest the new object's bounds on the surface: slide it along the normal until the box's
    // lowest point against the surface touches the plane through the hit.
    math::Aabb box;
    if (!subtree_box(s, e, [&](Entity x, bool* mesh) { return entity_bounds(x, mesh); }, box)) return e;
    const math::Vec3 support{normal.x > 0 ? box.min.x : box.max.x, normal.y > 0 ? box.min.y : box.max.y,
                             normal.z > 0 ? box.min.z : box.max.z};
    const float lift = math::dot(*at - support, normal);
    Transform* tr = s.world().get<Transform>(e);
    if (!tr || std::abs(lift) < 1e-7f) return e;
    tr->position = tr->position + normal * lift;
    s.update_transforms();
    if (play_state_ == PlayState::Editing) (void)undo_.amend_last_after(capture_subtrees(s, {s.uuid(e)}));
    return e;
}

} // namespace gamut::editor
