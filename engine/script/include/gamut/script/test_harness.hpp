// SPDX-License-Identifier: Apache-2.0
// The built-in Luau harness behind project tests (`gamut test`, Studio's Test Runner; ADR-0850).
//
// A project test file is a Luau module in the project's `tests/` folder whose name ends in
// `.test.luau`. Every function field whose name starts with `test_` is one test case; it runs
// inside the real game (scene, scripts, physics, animation, AI) as a coroutine, so it can wait
// for frames and press controls:
//
//     local T = {}
//     T.scene = "scenes/main.vscene"         -- optional; default: the startup scene
//     T.timeout = 600                         -- optional frame limit per case (default 600)
//     function T:setup(t) end                 -- optional, before every case
//     function T:teardown(t) end              -- optional, after every case (also after failures)
//     function T:test_player_jumps(t)
//         local p = scene.find("Player")
//         t:expect(p ~= nil, "the scene has a Player")
//         local y = p.position.y
//         t:press("Space")                    -- held for one frame
//         t:wait(10)                          -- frames
//         t:expect(p.position.y > y, "Space makes the player jump")
//     end
//     return T
//
// `t` (the case context): `expect(cond, msg?)`, `equal(actual, expected, msg?)` (deep for tables,
// exact for vectors), `near(actual, expected, eps?, msg?)` (numbers and vectors, eps 1e-4),
// `fail(msg)`, `skip(reason)`, `expect_error(text, fn?)` (issue #30), `wait(frames?)`, `wait_seconds(s)`, `wait_until(fn, frames?, msg?)`,
// `press(control, frames?)`, `hold(control)`, `release(control)`, `axis(control, value)`,
// `mouse_to(x, y)`, `mouse_by(dx, dy)`, `scroll(notches)`, `type(text)` (ADR-1056), `pad(n)`, `touch(id, x, y, pressure?)`, `lift(id)`, `tap(x, y, frames?)` (ADR-1649), `log(...)` and the fields
// `frame` and `time`. A failed expectation ends the case and reports the line that made it.
// Controls are input binding names (`Space`, `Mouse0`, `Pad.South`, `Pad.LeftX+`).
//
// Every case runs in a freshly loaded scene. The runner (project::run_tests) attaches the harness
// to an entity named kTestHarnessEntity and reads `require(kTestHarnessModule).state` after each
// frame: `done`, `status` ("passed" | "failed" | "skipped" | "error"), `message` and the queued
// `input` requests, plus `expected_errors` (t:expect_error texts) and `allow_errors`
// (T.allow_script_errors). Game-script errors counted by the host during the case fail it unless
// one of those consumes them (ADR-2410).
#pragma once
#include <string_view>

namespace gamut::script {

// Module path of the harness (never a file: served through HostOptions::virtual_modules).
inline constexpr std::string_view kTestHarnessModule = "<gamut>/test_harness.luau";
// Name of the entity that carries the harness script during a test case.
inline constexpr std::string_view kTestHarnessEntity = "__gamut_test";

// Luau source of the harness module.
[[nodiscard]] std::string_view test_harness_source() noexcept;

} // namespace gamut::script
