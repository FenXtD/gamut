// SPDX-License-Identifier: Apache-2.0
// Motion matching (ADR-0366): the character picks its next animation frame from a database of
// clips instead of an authored state machine.
//
// Put a `MotionMatching` component on an Animator entity. Its clips (by default the locomotion
// clips: Idle*, Walk*, Run*, Sprint*) are sampled into a pose database at 30 frames per second.
// Each frame stores a feature vector in the character's own frame: both feet's positions and
// velocities, the hips velocity, and where the character will be (and face) 1/3, 2/3 and 1 second
// later. Every `search_interval` the system builds the same vector for "now" from the pose on
// screen and a predicted trajectory (a critically damped spring from the current velocity toward
// the desired one, Holden "Spring-It-On") and jumps to the closest frame. Switches are
// inertialized (ADR-0262), so there is no cross-fade cost and no pop.
//
// Desired motion comes from how the entity actually moves (`follow_movement`, any mover: a
// CharacterController, a nav agent, a script), or from `desired_velocity` set by a script
// (entity:set_desired_velocity). Clips may be in place: their implied speed comes from the
// planted foot, so the starter characters' in-place locomotion works unchanged; `speed_warp`
// adapts the playback rate to the actual speed within a small range to keep feet from sliding.
//
// Like Unreal's Pose Search, and unlike a state machine, adding clips adds behaviour without
// wiring: starts, stops, plants and strafes are chosen when they fit. While enabled it replaces
// the Animator's clip or controller; face layers (Expression, Eyes, lip sync), hand poses, body
// shape, IK, foot placement and spring bones run on top as usual.
//
// Optimisation: features are normalised once per database; search is a brute-force scan pruned
// by two levels of bounding boxes (16 and 64 frames, Holden 2020), and only runs at the search
// interval or when a one-shot clip ends. Databases are shared by every character with the same
// model and clip list.
#pragma once
#include "gamut/animation/animation.hpp"
#include "gamut/core/math.hpp"
#include "gamut/scene/scene.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gamut::animation {

class AnimationSystem;

struct MotionMatchingComponent {
    bool enabled{true};
    std::string clips;             // comma-separated clip names; empty = Idle*, Walk*, Run*, Sprint*
    bool follow_movement{true};    // desired velocity from the entity's own movement
    math::Vec3 desired_velocity;   // world m/s, used when follow_movement is off
    bool face_movement{true};      // predict the character turning to face where it goes
    float search_interval{0.1f};   // seconds between searches
    float transition{0.25f};       // inertialized switch duration (seconds)
    float trajectory_halflife{0.2f}; // responsiveness of the predicted trajectory (seconds)
    float pose_weight{1.0f};       // feet and hips features
    float trajectory_weight{1.5f}; // future positions and facing
    float switch_cost{0.05f};      // a new frame must be this much better than continuing
    bool speed_warp{true};         // adapt the playback rate to the actual speed (0.8..1.25)
    // Tagged subsets (ADR-1582): `tags` names groups of database clips by pattern
    // ("crouch: Crouch*, *_Crouch; armed: *Rifle*", `*` matches any run of characters, case is
    // ignored) and `active_tags` lists the tags in force ("crouch, armed"). The search then uses
    // the clips whose tags are all active and that carry at least one of them; with no active
    // tags, only untagged clips. A playing clip that falls out of the subset is left at the next
    // search. Empty `tags`: every clip, as before. No clip in the subset: every clip. A pattern
    // ending in `@start..end` tags only that part of the clip, in seconds (ADR-1599:
    // "wave: Idle@2..3.5"); leaving the part ends the clip at the next search.
    std::string tags;
    std::string active_tags;
    // Mirroring (ADR-1583): the database also holds every clip mirrored left to right (joints
    // paired by name: Foot.L / Foot.R, Hand_L / Hand_R, LeftArm / RightArm, l_ / r_), so a left
    // turn or a left-foot start also serves as the right one. Needs a symmetric rest pose with the
    // character's left-right axis along model x.
    bool mirror{false};
    // Root motion (ADR-1589): the hips' horizontal travel and turn in the playing clip move and
    // turn the entity (when the Animator's apply_root_motion is on; always reported through
    // AnimationSystem::root_motion), and the pose keeps the hips at the clip's start. For clips
    // that travel instead of playing in place; use it with a scripted desired velocity
    // (follow_movement off), since following the entity's own movement would feed back.
    bool root_motion{false};
    // ADR-1600: the node root motion reads (empty: the hips), for rigs that carry travel on a
    // separate root bone above the hips; it is pinned instead of the hips, so the hips keep their
    // sway. `root_vertical` also moves the entity by the node's vertical travel (steps, climbs).
    std::string root_node;
    bool root_vertical{false};
};

// Feature layout (all in the character's frame, x right, y up, z forward).
inline constexpr std::size_t kMotionFeatureCount = 27;
inline constexpr std::array<float, 3> kMotionTrajectoryTimes{1.0f / 3.0f, 2.0f / 3.0f, 1.0f};

struct MotionDatabaseSettings {
    std::vector<std::string> clips; // empty = the locomotion clips by name
    std::string left_foot{"Foot.L"}, right_foot{"Foot.R"}, hips{"Hips"};
    float sample_rate{30.0f};
    float pose_weight{1.0f}, trajectory_weight{1.5f};
    bool mirror{false}; // add a mirrored copy of every clip (ADR-1583)
    std::string root;   // node root motion reads; empty = the hips (ADR-1600)
};

// Whether a clip without its own loop flag loops in the database: names containing Start, Stop,
// Turn or Pivot (any case) play once, the others loop (ADR-1588). A clip's ClipLoop flag, set in
// the model's clip list, overrides this.
[[nodiscard]] bool motion_clip_loops_by_name(std::string_view name);
// Left/right counterpart of every node of `set` by name (a node without one maps to itself).
[[nodiscard]] std::vector<std::int32_t> motion_mirror_pairs(const AnimationSet& set);
// Name of the counterpart of `name` ("Foot.L" -> "Foot.R", "LeftHand" -> "RightHand"), empty when
// it has no side.
[[nodiscard]] std::string motion_mirror_name(std::string_view name);
// Mirrors a local pose across the model's x = 0 plane: each node takes its counterpart's
// model-space motion relative to the rest pose, reflected (ADR-1583). `pairs` from
// motion_mirror_pairs; the rest pose is assumed symmetric. Scale is taken from the counterpart.
void mirror_motion_pose(const AnimationSet& set, std::span<const std::int32_t> pairs, std::span<NodePose> pose);

class MotionDatabase {
public:
    struct Range {
        std::int32_t clip{-1}; // AnimationSet clip index
        std::uint32_t first{0}, count{0};
        bool loop{false};
        float speed{0}; // mean implied root speed (m/s)
        float step{0};  // seconds between frames
        float duration{0};
        bool mirrored{false}; // the clip played mirrored (ADR-1583)
        // Hips in model space at the clip's end (the loop's closing key), for root motion
        // across a loop (ADR-1589).
        math::Vec3 root_end;
        float root_end_yaw{0};
        float root_end_height{0};
    };
    // Horizontal hips position and yaw (radians about +Y, from the rest pose) in model space.
    struct RootSample {
        math::Vec3 position;
        float yaw{0};
        float height{0}; // the travel node's model-space height (ADR-1600)
    };
    struct Match {
        std::int32_t frame{-1};
        float cost{0};
    };

    // Builds a database from `set`. Fails when the feet or hips are missing or no clip matches.
    [[nodiscard]] static Result<std::shared_ptr<const MotionDatabase>> build(const AnimationSet& set,
                                                                           const MotionDatabaseSettings& settings);

    [[nodiscard]] std::size_t frames() const noexcept { return frame_range_.size(); }
    [[nodiscard]] std::span<const Range> ranges() const noexcept { return ranges_; }
    [[nodiscard]] const Range& range_of(std::size_t frame) const noexcept { return ranges_[frame_range_[frame]]; }
    [[nodiscard]] float time_of(std::size_t frame) const noexcept;
    // Frame index nearest to `time` in clip `clip` (-1 when the clip is not in the database).
    [[nodiscard]] std::int32_t frame_at(std::int32_t clip, float time) const noexcept;
    // Frame nearest to `time` in range `range` (wrapping or clamped as the range plays).
    [[nodiscard]] std::int32_t frame_in(std::size_t range, float time) const noexcept;
    // The travel node (the hips unless a root is set) at `time` in range `range`, interpolated between frames; `time` at the duration of
    // a loop gives its closing key, so travel over one cycle is root_at(r, duration) - root_at(r, 0).
    [[nodiscard]] RootSample root_at(std::size_t range, float time) const noexcept;
    // The hips node the database measures (AnimationSet node index).
    [[nodiscard]] std::int32_t hips_node() const noexcept { return hips_; }
    // The node root_at measures: MotionDatabaseSettings::root, else the hips (ADR-1600).
    [[nodiscard]] std::int32_t travel_node() const noexcept { return travel_; }
    // Left/right node pairs used for mirrored ranges (empty without mirroring).
    [[nodiscard]] std::span<const std::int32_t> mirror_pairs() const noexcept { return mirror_pairs_; }
    // Normalised features of a frame.
    [[nodiscard]] std::span<const float> features(std::size_t frame) const noexcept {
        return {features_.data() + frame * kMotionFeatureCount, kMotionFeatureCount};
    }
    // Raw (unnormalised) features of a frame, for tests and tooling.
    [[nodiscard]] std::array<float, kMotionFeatureCount> raw_features(std::size_t frame) const noexcept;
    // Normalises a raw feature vector in place (same weights as the database).
    void normalize(std::span<float> raw) const noexcept;
    // Closest searchable frame to a normalised query (pruned scan). `exclude_*` is a frame range
    // [begin, end) that is skipped (the clip already playing near the current time).
    [[nodiscard]] Match search(std::span<const float> query, std::int32_t exclude_begin = -1,
                               std::int32_t exclude_end = -1) const noexcept;
    // Same result by a plain scan (reference for tests and benchmarks).
    [[nodiscard]] Match search_brute(std::span<const float> query, std::int32_t exclude_begin = -1,
                                     std::int32_t exclude_end = -1) const noexcept;
    // As above, searching only allowed frames (ADR-1582): `allowed_ranges` has one entry per range
    // (`allowed_ranges[range]` non-zero) or, for tags with time ranges (ADR-1599), one per frame;
    // an empty span allows all.
    [[nodiscard]] Match search(std::span<const float> query, std::int32_t exclude_begin, std::int32_t exclude_end,
                               std::span<const std::uint8_t> allowed_ranges) const noexcept;
    [[nodiscard]] Match search_brute(std::span<const float> query, std::int32_t exclude_begin, std::int32_t exclude_end,
                                     std::span<const std::uint8_t> allowed_ranges) const noexcept;
    [[nodiscard]] std::uint32_t range_index(std::size_t frame) const noexcept { return frame_range_[frame]; }
    // Whether `frame` passes a filter as taken by search (per range or per frame, empty: all).
    [[nodiscard]] bool allows(std::span<const std::uint8_t> allowed, std::size_t frame) const noexcept {
        if (allowed.size() == frames()) return allowed[frame] != 0;
        if (allowed.size() == ranges_.size()) return allowed[frame_range_[frame]] != 0;
        return true;
    }
    [[nodiscard]] float cost(std::span<const float> query, std::size_t frame) const noexcept;
    [[nodiscard]] float frame_time() const noexcept { return frame_dt_; }
    [[nodiscard]] std::span<const std::uint8_t> animated_nodes() const noexcept { return animated_; }

private:
    std::vector<Range> ranges_;
    std::vector<std::uint32_t> frame_range_;
    std::vector<float> features_; // normalised, frames * kMotionFeatureCount
    std::vector<std::uint8_t> searchable_;
    std::array<float, kMotionFeatureCount> mean_{}, scale_{};
    std::vector<float> small_min_, small_max_, large_min_, large_max_;
    std::vector<std::uint8_t> animated_; // node -> some database clip animates it
    std::vector<std::int32_t> mirror_pairs_;
    std::vector<math::Vec3> root_pos_; // per frame, model space
    std::vector<float> root_yaw_;
    std::int32_t hips_{-1};
    std::int32_t travel_{-1};
    std::vector<float> root_height_;
    float frame_dt_{1.0f / 30.0f};
};

// Raw query features for a pose frame of `db` combined with a predicted trajectory (positions and
// facing directions in the character frame, xz used).
[[nodiscard]] std::array<float, kMotionFeatureCount> motion_query(const MotionDatabase& db, std::size_t pose_frame,
                                                                  std::span<const math::Vec3, 3> positions,
                                                                  std::span<const math::Vec3, 3> directions);

// Predicts the trajectory of a character moving at `velocity` toward `desired` (both in the
// character frame) with a critically damped spring of `halflife`; `facing_yaw_rate`-free: the
// future facing turns toward the desired direction when `face_movement` (else stays forward).
void predict_trajectory(math::Vec3 velocity, math::Vec3 desired, float halflife, bool face_movement,
                        std::span<math::Vec3, 3> positions, std::span<math::Vec3, 3> directions);

// Search flags for MotionMatchingComponent::tags and active_tags (ADR-1582): empty when every
// frame may be searched (no tags, or nothing in the subset). Up to 32 tags; patterns of a tag are
// separated by ',' and tags by ';'. A pattern may end in `@start..end` (seconds into the clip,
// either side may be left out: `Walk*@0.5..1.2`, `Idle@2..`) to tag only those frames (ADR-1599);
// then the flags are one per frame, else one per range.
[[nodiscard]] std::vector<std::uint8_t> motion_tag_filter(const MotionDatabase& db, const AnimationSet& set, std::string_view tags,
                                                          std::string_view active_tags);
// `*`-wildcard match ignoring ASCII case.
[[nodiscard]] bool motion_clip_pattern_match(std::string_view pattern, std::string_view name) noexcept;

void register_motion_matching_components();
[[nodiscard]] std::vector<std::string> default_motion_clips(const AnimationSet& set);

} // namespace gamut::animation
