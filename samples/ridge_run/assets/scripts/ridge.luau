-- Ridge Run rules (on the "Ridge" entity). Five beacons stand on hilltops of the generated
-- highland terrain (`gamut terrain`, tools/terrain_ops.json). Walking up to one lights it: its
-- brazier fire starts, its glow comes up and the hiker hears it. Light all five to win; the HUD
-- shows the count and the time taken. Beacons are dropped onto the ground with terrain.height
-- when the run starts, so reshaping the terrain keeps them on top of it.
-- Checkpoints (F5/F9 through the HUD script) carry the lit beacons and the clock.
local State = require("scripts/ridge_state.luau")

local Ridge = {}
Ridge.reach = 2.6                  -- metres from a beacon that light it
Ridge.glow = 9                     -- light intensity of a lit beacon
Ridge.sound = "audio/impact.wav"

function Ridge:start()
    State.reset()
    self.player = scene.find("Player")
    assert(self.player, "Ridge Run needs a Player entity")
    self.beacons = {}
    for i = 1, 5 do
        local e = scene.find("Beacon " .. i)
        if e then
            local p = e.position
            local ground = terrain.height(p.x, p.z) or 0
            e.position = vector.create(p.x, ground + 0.4, p.z)
            table.insert(self.beacons, { entity = e, lit = false, flame = e:find_child("Flame"), glow = e:find_child("Glow") })
        end
    end
    -- Start the hiker on the ground of the flattened valley floor.
    local p = self.player.position
    self.player.position = vector.create(p.x, (terrain.height(p.x, p.z) or 0) + 0.1, p.z)
    self.time = 0
    self.lit = 0
    self.won = false
    self.banner_time = 2.5
    self:banner("Ridge Run: light the five beacons")
    self:refresh()
end

function Ridge:banner(text)
    local b = scene.find("Banner")
    if not b then return end
    if text then b:set_text(text) end
    b:set_visible(text ~= nil)
end

function Ridge:refresh()
    local s = scene.find("Status Text")
    if s then s:set_text(string.format("Beacons %d / %d    Time %d:%02d", self.lit, #self.beacons, self.time // 60, math.floor(self.time % 60))) end
end

function Ridge:light(b)
    b.lit = true
    self.lit += 1
    if b.flame then b.flame:set_emitting(true) end
    if b.glow then b.glow:set("Light", { intensity = self.glow }) end
    b.entity:set_emissive(vector.create(1, 0.45, 0.15), 2)
    audio.play(self.sound, { position = b.entity.position, volume = 0.8 })
    log.info(string.format("Beacon lit (%d / %d) at %.0f s", self.lit, #self.beacons, self.time))
    if self.lit == #self.beacons then
        self.won = true
        State.over = true
        log.info(string.format("All beacons lit in %.1f s", self.time))
        self:banner(string.format("All beacons lit in %d:%02d!", self.time // 60, math.floor(self.time % 60)))
        self.banner_time = nil
    else
        self:banner(string.format("Beacon %d lit", self.lit))
        self.banner_time = 1.5
    end
end

function Ridge:save_state()
    local lit = {}
    for i, b in self.beacons do lit[i] = b.lit end
    return { lit = lit, time = self.time }
end

function Ridge:load_state(state)
    self.time = state.time or 0
    self.lit = 0
    for i, b in self.beacons do
        if state.lit and state.lit[i] and not b.lit then self:light(b) end
    end
    self:refresh()
end

function Ridge:update(dt)
    if self.banner_time then
        self.banner_time -= dt
        if self.banner_time <= 0 then self.banner_time = nil; self:banner(nil) end
    end
    if self.won then return end
    self.time += dt
    local pos = self.player.position
    local nearest, best = nil, math.huge
    for _, b in self.beacons do
        if not b.lit then
            local d = vector.magnitude(vector.create(b.entity.position.x - pos.x, 0, b.entity.position.z - pos.z))
            if d < self.reach then self:light(b) elseif d < best then nearest, best = b, d end
        end
    end
    State.target = nearest and nearest.entity.position or nil
    self:refresh()
end

return Ridge
