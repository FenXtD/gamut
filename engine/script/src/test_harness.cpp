// SPDX-License-Identifier: Apache-2.0
// Luau source of the project test harness (ADR-0850); see test_harness.hpp for the test API.
#include "gamut/script/test_harness.hpp"

namespace gamut::script {

namespace {

// Module-level `H.run` holds the running case so that a scene transition inside a test (which
// drops every script instance, including the harness's) continues it: the runner attaches the
// harness to the new scene and its `start` picks the run up again.
constexpr std::string_view kSource = R"luau(
-- Gamut project test harness (ADR-0850). Attached by the test runner; not for game scripts.
local H = {}
H.module = ""
H.case = ""
H.timeout = 600
H.state = { done = false, status = "", message = "", input = {}, frames = 0, logs = {}, expected_errors = {}, allow_errors = false }
H.run = nil

local SKIP = {}

local function show(v: any, depth: number?): string
    local d = depth or 0
    local kind = type(v)
    if kind == "string" then
        return string.format("%q", v)
    elseif kind == "vector" then
        return string.format("(%g, %g, %g)", v.x, v.y, v.z)
    elseif kind == "table" then
        if d >= 2 then
            return "{...}"
        end
        local parts = {}
        local keys = {}
        for k in v do
            table.insert(keys, k)
        end
        table.sort(keys, function(a, b)
            return tostring(a) < tostring(b)
        end)
        for i, k in keys do
            if i > 8 then
                table.insert(parts, "...")
                break
            end
            table.insert(parts, tostring(k) .. " = " .. show(v[k], d + 1))
        end
        return "{" .. table.concat(parts, ", ") .. "}"
    end
    return tostring(v)
end

local function same(a: any, b: any, eps: number?): boolean
    if type(a) ~= type(b) then
        return false
    end
    local kind = type(a)
    if kind == "number" then
        if eps then
            return math.abs(a - b) <= eps
        end
        return a == b
    elseif kind == "vector" then
        if eps then
            return math.abs(a.x - b.x) <= eps and math.abs(a.y - b.y) <= eps and math.abs(a.z - b.z) <= eps
        end
        return a == b
    elseif kind == "table" then
        if a == b then
            return true
        end
        for k, x in a do
            if not same(x, b[k], eps) then
                return false
            end
        end
        for k in b do
            if a[k] == nil then
                return false
            end
        end
        return true
    end
    return a == b
end

local function prefix(msg: string?): string
    if msg and msg ~= "" then
        return msg .. ": "
    end
    return ""
end

local Context = {}
Context.__index = Context

function Context:expect(cond: any, msg: string?)
    if not cond then
        error(msg or "expectation failed", 2)
    end
end

function Context:equal(actual: any, expected: any, msg: string?)
    if not same(actual, expected, nil) then
        error(prefix(msg) .. "expected " .. show(expected) .. ", got " .. show(actual), 2)
    end
end

function Context:near(actual: any, expected: any, eps: number?, msg: string?)
    local e = eps or 1e-4
    if type(actual) ~= "number" and type(actual) ~= "vector" then
        error(prefix(msg) .. "near() compares numbers or vectors, got " .. type(actual), 2)
    end
    if not same(actual, expected, e) then
        error(prefix(msg) .. "expected " .. show(expected) .. " within " .. tostring(e) .. ", got " .. show(actual), 2)
    end
end

-- Errors that game scripts are meant to raise during this case (issue #30). Without `fn` the
-- pattern (plain text, not a Lua pattern) must match a script error raised later in the case;
-- `gamut test` consumes the matching errors instead of failing the case on them. With `fn`, an
-- error `fn` raises itself that contains the text passes at once; otherwise the pattern is
-- registered as above, so `fn` may provoke the error through a game script.
function Context:expect_error(pattern: string, fn: (() -> ())?)
    if type(pattern) ~= "string" or pattern == "" then
        error("expect_error() needs the text of the expected error", 2)
    end
    if fn ~= nil then
        if type(fn) ~= "function" then
            error("expect_error() takes a function as its second argument", 2)
        end
        local ok, e = pcall(fn)
        if not ok then
            local text = if type(e) == "string" then e else show(e)
            if string.find(text, pattern, 1, true) then
                return
            end
            error("expected an error containing " .. string.format("%q", pattern) .. ", got: " .. text, 2)
        end
    end
    table.insert(H.state.expected_errors, pattern)
end

function Context:fail(msg: string?)
    error(msg or "failed", 2)
end

function Context:skip(reason: string?)
    error({ [SKIP] = true, reason = reason or "skipped" }, 0)
end

function Context:wait(frames: number?)
    local n = math.max(1, math.floor(frames or 1))
    coroutine.yield({ frames = n })
end

function Context:wait_seconds(seconds: number)
    coroutine.yield({ seconds = math.max(0, seconds) })
end

function Context:wait_until(fn: () -> any, frames: number?, msg: string?)
    local limit = math.max(1, math.floor(frames or H.timeout))
    for _ = 1, limit do
        if fn() then
            return
        end
        coroutine.yield({ frames = 1 })
    end
    if fn() then
        return
    end
    error(prefix(msg) .. "condition not met within " .. tostring(limit) .. " frames", 2)
end

local function queue(op: string, control: string, frames: number?)
    if type(control) ~= "string" or control == "" then
        error(op .. "() needs a control name such as \"Space\" or \"Pad.South\"", 3)
    end
    table.insert(H.state.input, { op = op, control = control, frames = frames or 0 })
end

function Context:press(control: string, frames: number?)
    queue("press", control, math.max(1, math.floor(frames or 1)))
end

function Context:hold(control: string)
    queue("hold", control, 0)
end

function Context:release(control: string)
    queue("release", control, 0)
end

-- Analog and pointer input (ADR-1056). An axis keeps its value until release() or axis(c, 0).
function Context:axis(control: string, value: number)
    if type(value) ~= "number" then
        error("axis() needs a value from -1 to 1", 2)
    end
    queue("axis", control, 0)
    H.state.input[#H.state.input].value = math.clamp(value, -1, 1)
end

local function pointer(op: string, x: any, y: any)
    if type(x) ~= "number" or type(y) ~= "number" then
        error(op .. "() needs two numbers (pixels)", 3)
    end
    table.insert(H.state.input, { op = op, x = x, y = y })
end

function Context:mouse_to(x: number, y: number)
    pointer("mouse_to", x, y)
end

function Context:mouse_by(dx: number, dy: number)
    pointer("mouse_by", dx, dy)
end

function Context:scroll(notches: number)
    if type(notches) ~= "number" then
        error("scroll() needs a number of wheel notches", 2)
    end
    table.insert(H.state.input, { op = "scroll", value = notches })
end

function Context:type(text: string)
    if type(text) ~= "string" then
        error("type() needs a string", 2)
    end
    table.insert(H.state.input, { op = "type", text = text })
end

function Context:compose(text: string, cursor: number?)
    if type(text) ~= "string" then
        error("compose() needs a string (\"\" ends the composition)", 2)
    end
    if cursor ~= nil and type(cursor) ~= "number" then
        error("compose() cursor must be a byte offset", 2)
    end
    table.insert(H.state.input, { op = "compose", text = text, cursor = cursor or #text })
end

-- Several gamepads and touch (ADR-1649). Pad.* controls go to gamepad 0 until t:pad(n) picks
-- another (0..3); controls held on one pad stay on it. Fingers use window-normalised positions.
function Context:pad(index: number)
    if type(index) ~= "number" or index ~= math.floor(index) or index < 0 or index > 3 then
        error("pad() needs a gamepad index from 0 to 3", 2)
    end
    table.insert(H.state.input, { op = "pad", value = index })
end

local function finger(op: string, id: any, x: any, y: any, extra: any)
    if type(id) ~= "number" or id ~= math.floor(id) or id < 0 then
        error(op .. "() needs a finger id (a whole number, 0 or more)", 3)
    end
    if op ~= "lift" and (type(x) ~= "number" or type(y) ~= "number") then
        error(op .. "() needs x and y from 0 to 1 (window-normalised)", 3)
    end
    local q = { op = if op == "lift" then "lift" else "touch", id = id }
    if op ~= "lift" then
        q.x = math.clamp(x, 0, 1)
        q.y = math.clamp(y, 0, 1)
        q.pressure = 1
        q.frames = 0
        if op == "touch" and type(extra) == "number" then
            q.pressure = math.clamp(extra, 0, 1)
        elseif op == "tap" then
            q.frames = math.max(1, math.floor(if type(extra) == "number" then extra else 1))
        end
    end
    table.insert(H.state.input, q)
end

function Context:touch(id: number, x: number, y: number, pressure: number?)
    finger("touch", id, x, y, pressure)
end

function Context:lift(id: number)
    finger("lift", id, nil, nil, nil)
end

local next_tap = 0
function Context:tap(x: number, y: number, frames: number?)
    next_tap += 1
    finger("tap", 1000000 + next_tap, x, y, frames) -- an id of its own, so taps never move a finger
end

function Context:log(...: any)
    local parts = {}
    for i = 1, select("#", ...) do
        local v = select(i, ...)
        table.insert(parts, if type(v) == "string" then v else show(v))
    end
    table.insert(H.state.logs, table.concat(parts, " "))
end

local function finish(status: string, message: string?)
    local s = H.state
    if s.done then
        return
    end
    s.done = true
    s.status = status
    s.message = message or ""
end

local function error_text(e: any): string
    if type(e) == "string" then
        return e
    end
    return show(e)
end

local function teardown(run: any)
    local T = run.module
    if type(T.teardown) == "function" then
        local ok, e = pcall(T.teardown, run.object, run.ctx)
        if not ok and H.state.status == "passed" then
            H.state.status = "failed"
            H.state.message = "teardown: " .. error_text(e)
        end
    end
end

function H:start()
    if H.run then
        return -- a scene transition re-attached the harness: continue the running case
    end
    local ok, T = pcall(require, self.module)
    if not ok then
        finish("error", error_text(T))
        return
    end
    if type(T) ~= "table" then
        finish("error", self.module .. " must return a table of test functions")
        return
    end
    local fn = T[self.case]
    if type(fn) ~= "function" then
        finish("error", self.module .. " has no test function '" .. self.case .. "'")
        return
    end
    H.timeout = tonumber(T.timeout) or self.timeout
    H.state.allow_errors = T.allow_script_errors == true
    local object = setmetatable({}, { __index = T })
    local ctx = setmetatable({ frame = 0, time = 0 }, Context)
    local co = coroutine.create(function()
        if type(T.setup) == "function" then
            T.setup(object, ctx)
        end
        fn(object, ctx)
    end)
    H.run = { module = T, object = object, ctx = ctx, co = co, wait_frames = 0, wait_seconds = 0 }
end

function H:update(dt: number)
    local run = H.run
    local s = H.state
    if s.done or not run then
        return
    end
    local ctx = run.ctx
    ctx.frame += 1
    ctx.time += dt
    s.frames = ctx.frame
    if run.wait_frames > 0 then
        run.wait_frames -= 1
    end
    if run.wait_seconds > 0 then
        run.wait_seconds -= dt
    end
    if run.wait_frames <= 0 and run.wait_seconds <= 1e-6 then
        local ok, r = coroutine.resume(run.co)
        if not ok then
            if type(r) == "table" and r[SKIP] then
                finish("skipped", r.reason)
            else
                finish("failed", error_text(r))
            end
        elseif coroutine.status(run.co) == "dead" then
            finish("passed", nil)
        elseif type(r) == "table" then
            run.wait_frames = r.frames or 0
            run.wait_seconds = r.seconds or 0
        end
    end
    if not s.done and ctx.frame >= H.timeout then
        finish("failed", "timed out after " .. tostring(H.timeout) .. " frames")
    end
    if s.done then
        teardown(run)
    end
end

return H
)luau";

} // namespace

std::string_view test_harness_source() noexcept { return kSource; }

} // namespace gamut::script
