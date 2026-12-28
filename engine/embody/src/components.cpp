// SPDX-License-Identifier: Apache-2.0
// The Embodied component (ADR-1321) and the Profile it selects.
#include "gamut/embody/embody.hpp"
#include "gamut/scene/reflect.hpp"

#include <algorithm>
#include <mutex>

namespace gamut::embody {

void register_components() {
    static std::once_flag once;
    std::call_once(once, [] {
        scene::Schema<EmbodiedComponent>("Embodied", "Physics 3D")
            .field(&EmbodiedComponent::enabled, "enabled")
            .enumeration(&EmbodiedComponent::species, "species", {"human", "quadruped"})
            .field(&EmbodiedComponent::power_ragdoll, "power_ragdoll",
                   {.tooltip = "Switch an Off or Kinematic Ragdoll on this entity to Powered when Play starts"})
            .field(&EmbodiedComponent::reflex_latency, "reflex_latency",
                   {.min = 0, .max = 0.5f, .speed = 0.005f, .tooltip = "s before the body reacts; 0 = species default", .advanced = true})
            .field(&EmbodiedComponent::can_step, "can_step", {.tooltip = "Take recovery steps when pushed"})
            .field(&EmbodiedComponent::protect_head, "protect_head", {.tooltip = "Reach towards a fall with the arms"})
            .field(&EmbodiedComponent::fatigue_scale, "fatigue_scale",
                   {.min = 0, .max = 100, .speed = 0.05f, .tooltip = "Multiplies how fast muscles tire; 0 = never", .advanced = true})
            .field(&EmbodiedComponent::heal_rate, "heal_rate",
                   {.min = 0, .max = 10, .speed = 0.005f, .tooltip = "Injury healed per second", .advanced = true})
            .field(&EmbodiedComponent::get_up_after, "get_up_after",
                   {.min = 0, .max = 60, .speed = 0.05f, .tooltip = "s lying down before standing back up by itself; 0 = stays down"})
            .field(&EmbodiedComponent::get_up_blend, "get_up_blend",
                   {.min = 0.05f, .max = 5, .speed = 0.01f, .tooltip = "s to blend from the lying pose to the animation when getting up", .advanced = true})
            .commit();
    });
}

Profile profile_for(const EmbodiedComponent& c) {
    Profile p = c.species == EmbodiedComponent::Species::Quadruped ? quadruped_profile() : human_profile();
    if (c.reflex_latency > 0) p.reflex_latency = c.reflex_latency;
    p.can_step = c.can_step;
    p.protect_head_with_arms = p.protect_head_with_arms && c.protect_head;
    p.fatigue_rate *= std::max(0.0f, c.fatigue_scale);
    p.heal_rate = std::max(0.0f, c.heal_rate);
    return p;
}

} // namespace gamut::embody
