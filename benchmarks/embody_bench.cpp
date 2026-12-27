// SPDX-License-Identifier: Apache-2.0
// Embodiment benchmarks (ADR-1300, EXPERIMENTAL): one repetition is 30 fixed 1/60 s ticks of N
// standing humanoids (16 bones each) 3 m apart, measured after 1 s of settling. "_embodied" runs
// the balance controllers plus physics; "_powered" runs the same powered ragdolls with no
// controller (they fall, so their physics is not identical, but it bounds the physics share);
// "controller_only" times Embodiment::update alone on a frozen standing pose. Items are
// character-ticks.
#include "bench_harness.hpp"

#include "../tests/embody/embody_rig.hpp"

#include <memory>
#include <string>

using namespace gamut;
using namespace gamut::embody_test;

namespace {

constexpr int kTicks = 30;

std::unique_ptr<World> crowd(int n, bool embodied) {
    auto w = std::make_unique<World>();
    for (int i = 0; i < n; ++i) {
        const Body b = humanoid(w->scene, {static_cast<float>(i % 8) * 3.0f, 0, static_cast<float>(i / 8) * 3.0f});
        w->scene.world().get<physics::RagdollComponent>(b.root)->mode = physics::RagdollComponent::Mode::Powered;
        if (embodied) w->bodies.add(b.root);
    }
    w->run(1.0f);
    return w;
}

} // namespace

int main(int argc, char** argv) {
    bench::Harness h(bench::parse_options(argc, argv));
    for (const int n : {1, 8, 32}) {
        const auto items = static_cast<std::uint64_t>(n * kTicks);
        const std::string tag = std::to_string(n) + "_humanoids";
        if (h.selected("embody/tick_" + tag + "_embodied")) {
            auto w = crowd(n, true);
            h.run("embody/tick_" + tag + "_embodied", items, [&] { w->run(kTicks * w->dt); });
        }
        if (h.selected("embody/tick_" + tag + "_powered")) {
            auto w = crowd(n, false);
            h.run("embody/tick_" + tag + "_powered", items, [&] { w->run(kTicks * w->dt); });
        }
        if (h.selected("embody/controller_only_" + tag)) {
            auto w = crowd(n, true);
            h.run("embody/controller_only_" + tag, items, [&] {
                // The physics state is frozen between updates, so this is the controller's own cost
                // (sensing, ground probes, strategy, torques, drives) on a standing pose.
                for (int t = 0; t < kTicks; ++t) w->bodies.update(w->scene, *w->physics, w->dt);
            });
        }
    }
    return h.finish();
}
