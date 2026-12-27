-- The hiker. Walks relative to the camera with "move_x"/"move_y" (WASD, arrows, left stick),
-- sprints with "sprint" and jumps with "jump" over the terrain's collision. The child "Robot"
-- (the Mannequin M starter character) faces the direction of travel. On the ground motion
-- matching animates it (its MotionMatching component); in the air its animation controller plays
-- the jump from "jump" and "grounded". "Dust" puffs on
-- take-off and landing.
--
-- Multiplayer: the hiker is the scene's player template (NetworkIdentity `player_template`), so
-- a server gives every client its own copy. The server moves each copy with its client's input
-- and the owning client predicts it (`net.authority()` or `is_local()`); everyone else only runs
-- the cosmetics, from how far the hiker moved.
--
-- With `autopilot` on (scenes/autoplay.vscene) the hiker walks straight to the nearest unlit
-- beacon. When it stops making progress up a slope it jumps, then side-steps for a moment.
local State = require("scripts/ridge_state.luau")

local Hiker = {}
Hiker.speed = 5
Hiker.sprint = 1.6            -- speed multiplier while sprinting
Hiker.jump_speed = 6
Hiker.camera = "Main Camera"  -- movement is relative to this camera
Hiker.bounds = 74             -- stay within this distance of the centre on X and Z
Hiker.autopilot = false

function Hiker:start()
    self.robot = self.entity:find_child("Robot")
    self.dust = self.entity:find_child("Dust")
    self.cam = scene.find(self.camera)
    self.air_time = 0
    self.check = 0
    self.last = self.entity.position
    self.prev = self.entity.position
    self.detour = 0
    self.detour_sign = 1
    if net.authority() then
        -- Stand on the ground: the scene places the hiker roughly, the terrain decides.
        local p = self.entity.position
        local ground = terrain.height(p.x, p.z)
        if ground then self.entity.position = vector.create(p.x, ground + 0.1, p.z) end
    end
end

local function flat(v) return vector.create(v.x, 0, v.z) end

-- Direction (length up to 1) the player is asking for, relative to the camera.
function Hiker:wanted()
    local stick = input.vector("move_x", "move_y")
    if not self.cam or not self.cam.valid then return vector.create(stick.x, 0, -stick.y) end
    local fwd = flat(self.cam.forward)
    if vector.magnitude(fwd) < 1e-3 then fwd = vector.create(0, 0, -1) end
    fwd = vector.normalize(fwd)
    local right = vector.create(-fwd.z, 0, fwd.x)
    return right * stick.x + fwd * stick.y
end

-- Autopilot: towards the nearest unlit beacon, with a jump and then a side-step when stuck.
function Hiker:steer(dt)
    local target = State.nearest_unlit(self.entity.position)
    if not target then return vector.create(0, 0, 0), false end
    local to = flat(target.position - self.entity.position)
    if vector.magnitude(to) < 0.5 then return vector.create(0, 0, 0), false end
    local dir = vector.normalize(to)
    local jump = false
    self.check += dt
    if self.check >= 1 then
        local moved = vector.magnitude(flat(self.entity.position - self.last))
        self.last = self.entity.position
        self.check = 0
        if moved < 1.2 and self.detour <= 0 then
            jump = true
            self.detour = 1.2
            self.detour_sign = -self.detour_sign
        end
    end
    if self.detour > 0 then
        self.detour -= dt
        dir = vector.normalize(dir + vector.create(-dir.z, 0, dir.x) * (1.5 * self.detour_sign))
    end
    return dir, jump
end

function Hiker:drive(dt)
    local dir, auto_jump
    if self.autopilot then dir, auto_jump = self:steer(dt) else dir = self:wanted() end
    local speed = self.speed * ((input.action("sprint") or self.autopilot) and self.sprint or 1)
    local move = dir * speed
    local p = self.entity.position
    if (p.x >= self.bounds and move.x > 0) or (p.x <= -self.bounds and move.x < 0) then move = vector.create(0, 0, move.z) end
    if (p.z >= self.bounds and move.z > 0) or (p.z <= -self.bounds and move.z < 0) then move = vector.create(move.x, 0, 0) end
    self.entity:move_character(move)
    local jumped = self.entity.grounded and (auto_jump or input.action_pressed("jump"))
    if jumped then self.entity:jump(self.jump_speed) end
    if net.authority() and p.y < -20 then
        self.entity.position = vector.create(0, (terrain.height(0, 0) or 0) + 1, 0)
    end
    return jumped
end

function Hiker:update(dt)
    local e = self.entity
    local jumped = false
    if net.authority() or e:is_local() then jumped = self:drive(dt) end

    -- Cosmetics on every machine, from how far the hiker actually moved this frame.
    local p = e.position
    local d = vector.create(p.x - self.prev.x, 0, p.z - self.prev.z)
    local rise = p.y - self.prev.y
    self.prev = p
    local ground_speed = dt > 0 and vector.magnitude(d) / dt or 0
    local grounded = e.grounded
    if net.is_client() and not e:is_local() then grounded = math.abs(rise) < 0.05 end
    if jumped and self.dust then self.dust:emit_particles(14) end
    if grounded and self.was_grounded == false and self.dust then self.dust:emit_particles(10) end
    self.was_grounded = grounded
    if not self.robot then return end
    if ground_speed > 0.3 then self.robot.rotation = vector.create(0, math.deg(math.atan2(d.x, d.z)), 0) end
    self.air_time = grounded and 0 or self.air_time + dt
    -- On the ground the body's MotionMatching component picks locomotion frames from the
    -- Idle/Walk/Run/Sprint clips; in the air it hands over to the animation controller, which
    -- plays the jump and fall.
    if jumped then self.since_jump = 0 else self.since_jump = (self.since_jump or 10) + dt end
    local matching = self.air_time < 0.15 and self.since_jump > 0.3
    if matching ~= self.matching and self.robot:get("MotionMatching") then
        self.matching = matching
        self.robot:set("MotionMatching", { enabled = matching })
    end
    self.robot:set_anim_param("speed", ground_speed)
    self.robot:set_anim_param("grounded", self.air_time < 0.15)
    if jumped then self.robot:anim_trigger("jump") end
end

return Hiker
