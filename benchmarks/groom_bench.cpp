// SPDX-License-Identifier: Apache-2.0
// Groom benchmarks: the default component groom (scalp, eyebrows, eyelashes on the
// procedural head). "groom/sim_step" is one GuideSim::step of the scalp layer at 60 Hz with the
// head sphere, items are guide points; "groom/deform_full" rebuilds every render strand at full
// LOD, items are strand points; "groom/deform_lod50" keeps half the strands and 6 segments.
// "groom/sim_step_field" is the same step colliding with the head's distance field instead of the
// sphere, "groom/sim_step_half" with the mid-distance simulation LOD (ADR-0995), "groom/sim_step_144hz"
// one frame of a 144 Hz game (fixed substeps, ADR-1000: 5 substeps in every 6 frames). "groom/field_build" builds the head distance field, items are grid nodes.
// "groom/rod_step" is the same swaying step with the physical Cosserat rod solver (RodSim,
// ADR-1911) at its defaults (2 substeps, one direct solve each); items are guide points.
// "groom/sim_step_animated" adds art-directed animation (ADR-1916): a 12-chain auto rig swung by
// forward kinematics, posed onto the guides and blended in with root-to-tip pin weights each frame;
// "groom/sim_step_rods_animated" is the same with solver Rods (ADR-1917): the pose is the rods'
// rest shape each frame and the pins blend them toward it.
// "groom/clump_tier_build" builds a layer's clump tier (ADR-1924); "groom/deform_far_strands" and
// "groom/deform_far_clumps" deform a 100 px head with thinned strands and with that tier.
// "groom/component_rig_sway" is the Groom component's auto rig (ADR-1918) swayed, bent and handed
// to GuideSim::set_animation, without the step.
// "groom/rig_pose" is the forward kinematics and pose_guides part alone.
// "_1thread" runs serially, "_jobs" on the job system.
#include "bench_harness.hpp"

#include "gamut/core/jobs.hpp"
#include "gamut/groom/cards.hpp"
#include "gamut/groom/component.hpp"
#include "gamut/groom/field.hpp"
#include "gamut/groom/rig.hpp"
#include "gamut/groom/rods.hpp"
#include "gamut/groom/simulation.hpp"

#include <cmath>
#include <string>

using namespace gamut;

int main(int argc, char** argv) {
    bench::Harness h(bench::parse_options(argc, argv));
    jobs::JobSystem workers(0);
    groom::GroomComponent c;
    c.regions = "scalp";
    const groom::Groom g = groom::build_component_groom(c);
    if (g.layers.empty()) return 2;
    const groom::Layer& layer = g.layers[0];
    const groom::Sphere head{{0, 0, 0}, c.head_radius};
    const groom::DistanceField field = groom::build_distance_field(groom::make_head_surface(c.head_radius));
    for (const bool threaded : {false, true}) {
        const std::string suffix = threaded ? "_jobs" : "_1thread";
        jobs::JobSystem* js = threaded ? &workers : nullptr;
        for (const int variant : {0, 1, 2, 3, 4, 5}) {
            const bool use_field = variant == 1;
            const std::string name = std::string("groom/sim_step") +
                                     (variant == 1 ? "_field" : variant == 2 ? "_half" : variant == 3 ? "_144hz" : variant == 4 ? "_animated" : variant == 5 ? "_rods_animated" : "") + suffix;
            if (!h.selected(name)) continue;
            groom::GuideSim sim;
            sim.reset(layer, groom::Attachment{});
            groom::SimSettings s;
            if (variant == 2) s = groom::sim_lod_settings(s, groom::SimLod::Half);
            groom::HairRig rig;
            std::vector<math::Vec3> pose;
            std::vector<float> pins;
            if (variant == 5) s.solver = groom::Solver::Rods;
            if (variant >= 4) {
                auto r = groom::auto_rig(layer);
                if (!r) return 3;
                rig = std::move(*r);
                pose.resize(rig.influences.size());
                pins = groom::ramp_weights(layer, 0.5f, 0.0f);
            }
            float t = 0;
            const float dt = variant == 3 ? 1.0f / 144 : 1.0f / 60;
            // The head sways so the simulation never comes to rest.
            const auto step = [&] {
                t += dt;
                const groom::Attachment at{{0.05f * std::sin(t * 3.0f), 0, 0}, math::Quat::axis_angle({0, 1, 0}, 0.3f * std::sin(t * 2.0f)), 1.0f};
                if (variant >= 4) {
                    std::vector<math::Quat> local(rig.joints.size(), math::Quat::axis_angle({1, 0, 0}, 0.1f * std::sin(t * 4.0f)));
                    (void)groom::pose_guides(rig, layer, groom::forward_kinematics(rig, local), pose);
                    (void)sim.set_animation(pose, pins);
                }
                if (use_field) {
                    sim.set_field(&field, at);
                    sim.step(dt, at, s, {}, {}, js);
                } else {
                    sim.step(dt, at, s, std::span(&head, 1), {}, js);
                }
            };
            for (int i = 0; i < 60; ++i) step();
            h.run(name, sim.positions().size(), step);
        }
        if (h.selected("groom/rod_step" + suffix)) {
            groom::RodSim rods;
            rods.reset(layer, groom::Attachment{});
            const groom::RodSettings rs;
            float t = 0;
            const auto step = [&] {
                t += 1.0f / 60;
                const groom::Attachment at{{0.05f * std::sin(t * 3.0f), 0, 0}, math::Quat::axis_angle({0, 1, 0}, 0.3f * std::sin(t * 2.0f)), 1.0f};
                rods.step(1.0f / 60, at, rs, std::span(&head, 1), {}, js);
            };
            for (int i = 0; i < 60; ++i) step();
            h.run("groom/rod_step" + suffix, rods.positions().size(), step);
        }
        const std::vector<math::Vec3> guides = groom::guide_points(layer);
        groom::StrandBuffer out;
        for (const auto& [name, lod] : {std::pair{std::string("deform_full"), groom::Lod{}}, std::pair{std::string("deform_lod50"), groom::Lod{0.5f, 6}}}) {
            if (!h.selected("groom/" + name + suffix)) continue;
            groom::deform_strands(layer, guides, lod, out, js);
            h.run("groom/" + name + suffix, out.points.size(), [&] { groom::deform_strands(layer, guides, lod, out, js); });
        }
    }
    if (h.selected("groom/clump_tier_build")) { // ADR-1924: once per layer, the first time it is drawn small
        h.run("groom/clump_tier_build", layer.strands.size(), [&] { (void)groom::make_clump_tier(layer); });
    }
    if (h.selected("groom/deform_far")) { // ADR-1924: a 100 px head, thinned strands against the clump tier
        const std::vector<math::Vec3> pts = groom::guide_points(layer);
        const groom::Lod lod = groom::select_lod(100.0f, 1.0f, layer.style);
        auto tier = groom::make_clump_tier(layer);
        if (!tier) return 4;
        groom::StrandBuffer a, b;
        h.run("groom/deform_far_strands", layer.strands.size(), [&] { groom::deform_strands(layer, pts, lod, a); });
        h.run("groom/deform_far_clumps", tier->strands.size(), [&] { groom::deform_strands(*tier, pts, groom::Lod{1.0f, lod.max_segments}, b); });
    }
    if (h.selected("groom/component_rig_sway")) { // ADR-1918: sway and bend posed and handed to the sim, items are guide points
        groom::GroomComponent cc = c;
        cc.rig = groom::HairRigSource::Auto;
        cc.rig_sway = 0.4f, cc.rig_bend = {0.2f, 0, 0};
        auto r = groom::build_component_rig(cc, layer);
        if (!r) return 3;
        groom::GuideSim sim;
        sim.reset(layer, groom::Attachment{});
        float t = 0;
        h.run("groom/component_rig_sway", r->pose.size(), [&] {
            t += 1.0f / 60;
            (void)groom::animate_component_rig(*r, cc, layer, t, sim);
        });
    }
    if (h.selected("groom/rig_pose")) { // forward kinematics and pose_guides alone, items are guide points
        auto r = groom::auto_rig(layer);
        if (!r) return 3;
        std::vector<math::Vec3> pose(r->influences.size());
        float t = 0;
        h.run("groom/rig_pose", pose.size(), [&] {
            t += 1.0f / 60;
            std::vector<math::Quat> local(r->joints.size(), math::Quat::axis_angle({1, 0, 0}, 0.1f * std::sin(t * 4.0f)));
            (void)groom::pose_guides(*r, layer, groom::forward_kinematics(*r, local), pose);
        });
    }
    if (h.selected("groom/field_build")) {
        const groom::Surface head_surface = groom::make_head_surface(c.head_radius);
        h.run("groom/field_build", field.d.size(), [&] { (void)groom::build_distance_field(head_surface); });
    }
    if (h.selected("groom/cook_scalp")) {
        std::uint64_t strands = layer.strands.size();
        h.run("groom/cook_scalp", strands, [&] { (void)groom::build_component_groom(c); });
    }
    return h.finish();
}
