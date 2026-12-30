// SPDX-License-Identifier: Apache-2.0
// Per-animator motion matching runtime (ADR-0366), owned by the animator state.
#pragma once
#include "gamut/animation/motion_matching.hpp"
#include "gamut/animation/spring.hpp"

#include <memory>
#include <string>
#include <vector>

namespace gamut::animation {

struct MotionMatchRun {
    std::weak_ptr<const AnimationSet> set; // the set the database was built for
    std::string clips;                     // component clip list it was built with
    float pose_weight{-1}, trajectory_weight{-1};
    bool mirror{false};
    std::string root_node;
    std::shared_ptr<const MotionDatabase> db;
    std::string error;
    std::int32_t frame{-1}; // database frame playing (-1 = not started)
    float time{0};          // seconds into its clip
    float search_timer{0};
    float rate{1}, speed{0}, cost{0};
    std::uint32_t switches{0};
    bool has_last{false};
    math::Vec3 last_pos, velocity; // world, measured from the entity's movement
    math::Vec3 simulated, simulated_acc; // world, following desired_velocity (scripted desire)
    Inertializer inertia;
    std::vector<NodePose> hist_last, hist_prev;
    float hist_dt{0};
    // Tagged subset (ADR-1582): per-range search flags for these tags (empty = all).
    std::string tags, active_tags;
    std::vector<std::uint8_t> allowed;
    bool filter_built{false};
};

struct MotionStep {
    bool searched{false}, switched{false};
    std::uint32_t channels{0};
    // Root motion of this step (ADR-1589), in the entity's local frame before its scale.
    bool root_active{false};
    math::Vec3 root_delta{};
    float root_yaw{0};
};

// (Re)binds the shared database for the component's clip list; false when it cannot be built
// (run.error says why).
bool attach_motion_database(MotionMatchRun& run, const MotionMatchingComponent& c,
                            const std::shared_ptr<const AnimationSet>& set);
// Searches when due, advances playback and writes the pose (rest + clip, inertialized).
MotionStep step_motion_matching(MotionMatchRun& run, const MotionMatchingComponent& c, const AnimationSet& set,
                                const math::Mat4& world, float dt, std::vector<NodePose>& pose, std::uint8_t max_lod);

} // namespace gamut::animation
