-- Follow camera for open terrain: stays `distance` behind and `height` above the target, turns
-- with the "look_x" action (right stick) or the mouse while the right button is held, and never
-- drops below `clearance` metres over the ground under it (terrain.height), so hills between the
-- camera and the hiker push it up instead of hiding the view. In multiplayer it follows this
-- machine's own hiker (`net.local_player()`); a dedicated server has none and leaves it still.
local State = require("scripts/ridge_state.luau")

local Camera = {}
Camera.distance = 11
Camera.height = 6
Camera.yaw = 0            -- degrees; 0 looks down -Z
Camera.turn_speed = 110   -- degrees per second at full stick
Camera.mouse_speed = 0.25 -- degrees per pixel
Camera.clearance = 2.5
Camera.smoothing = 5

function Camera:update(dt)
    if not self.subject or not self.subject.valid then self.subject = State.local_hiker() end
    if not self.subject or not self.subject.valid then return end
    self.yaw += input.value("look_x") * self.turn_speed * dt
    if input.mouse_down(2) then self.yaw += input.mouse_delta().x * self.mouse_speed end
    local yaw = math.rad(self.yaw)
    local focus = self.subject.position + vector.create(0, 1.2, 0)
    local goal = focus + vector.create(math.sin(yaw) * self.distance, self.height, math.cos(yaw) * self.distance)
    local ground = terrain.height(goal.x, goal.z)
    if ground and goal.y < ground + self.clearance then goal = vector.create(goal.x, ground + self.clearance, goal.z) end
    if not self.current then self.current = goal end
    local k = 1 - math.exp(-self.smoothing * dt)
    self.current = self.current + (goal - self.current) * k
    self.entity.position = self.current
    self.entity:look_at(focus)
end

return Camera
