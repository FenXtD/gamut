-- Ridge Run rules (on the "Ridge" entity). Five beacons stand on hilltops of the generated
-- highland terrain (`gamut terrain`, tools/terrain_ops.json). Walking up to one lights it: its
-- brazier fire starts, its glow comes up and the hiker hears it. Light all five to win; the HUD
-- shows the count and the time taken. Beacons are dropped onto the ground with terrain.height
-- when the run starts, so reshaping the terrain keeps them on top of it.
--
-- Multiplayer (co-op): the authority (offline play or the server) decides. Any hiker in reach
-- lights a beacon by setting its "lit" network variable; the Ridge entity carries the "lit"
-- count and the clock ("time", whole seconds, then the final time when all are lit). Every
-- machine turns replicated state into fire, light, sound and HUD text, so clients show what the
-- server decided. Checkpoints (F5/F9 through the HUD script, offline only) keep the lit beacons
-- and the clock.
local State = require("scripts/ridge_state.luau")

local Ridge = {}
Ridge.reach = 2.6                  -- metres from a beacon that light it
Ridge.glow = 9                     -- light intensity of a lit beacon
Ridge.sound = "audio/impact.wav"

function Ridge:start()
    self.beacons = {}
    for i = 1, State.count do
        local e = State.beacon(i)
        if e then
            local p = e.position
            local ground = terrain.height(p.x, p.z) or 0
            e.position = vector.create(p.x, ground + 0.4, p.z)
            table.insert(self.beacons, { entity = e, shown = false, flame = e:find_child("Flame"), glow = e:find_child("Glow") })
        end
    end
    self.time = 0
    self.shown = 0
    if net.authority() then
        self.entity:set_net("lit", 0)
        self.entity:set_net("time", 0)
        for _, b in self.beacons do b.entity:set_net("lit", false) end
    end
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

local function clock(seconds)
    seconds = math.floor(seconds)
    return string.format("%d:%02d", seconds // 60, seconds % 60)
end

function Ridge:lit_count() return self.entity:get_net("lit") or 0 end
function Ridge:won() return self:lit_count() >= #self.beacons end

function Ridge:refresh()
    local s = scene.find("Status Text")
    if s then s:set_text(string.format("Beacons %d / %d    Time %s", self:lit_count(), #self.beacons, clock(self.entity:get_net("time") or 0))) end
end

-- Authority: light a beacon (the change replicates; `show` does the rest everywhere).
function Ridge:light(b)
    if State.is_lit(b.entity) then return end
    b.entity:set_net("lit", true)
    local n = self:lit_count() + 1
    self.entity:set_net("lit", n)
    log.info(string.format("Beacon lit (%d / %d) at %.0f s", n, #self.beacons, self.time))
    if n >= #self.beacons then
        self.entity:set_net("time", math.floor(self.time))
        log.info(string.format("All beacons lit in %.1f s", self.time))
    end
end

-- Every machine: fire, glow, sound and banner for a beacon whose "lit" just turned on.
function Ridge:show(b)
    b.shown = true
    self.shown += 1
    if b.flame then b.flame:set_emitting(true) end
    if b.glow then b.glow:set("Light", { intensity = self.glow }) end
    b.entity:set_emissive(vector.create(1, 0.45, 0.15), 2)
    audio.play(self.sound, { position = b.entity.position, volume = 0.8 })
    if self.shown >= #self.beacons then
        self:banner("All beacons lit in " .. clock(self.entity:get_net("time") or 0) .. "!")
        self.banner_time = nil
    else
        self:banner(string.format("Beacon %d lit", self.shown))
        self.banner_time = 1.5
    end
end

function Ridge:save_state()
    local lit = {}
    for i, b in self.beacons do lit[i] = State.is_lit(b.entity) end
    return { lit = lit, time = self.time }
end

function Ridge:load_state(state)
    self.time = state.time or 0
    self.entity:set_net("time", math.floor(self.time))
    for i, b in self.beacons do
        if state.lit and state.lit[i] then self:light(b) end
    end
end

function Ridge:update(dt)
    if self.banner_time then
        self.banner_time -= dt
        if self.banner_time <= 0 then self.banner_time = nil; self:banner(nil) end
    end
    if net.authority() and not self:won() then
        self.time += dt
        if math.floor(self.time) ~= (self.entity:get_net("time") or 0) then self.entity:set_net("time", math.floor(self.time)) end
        for _, hiker in State.hikers() do
            local pos = hiker.position
            for _, b in self.beacons do
                local p = b.entity.position
                if not State.is_lit(b.entity) and vector.magnitude(vector.create(p.x - pos.x, 0, p.z - pos.z)) < self.reach then
                    self:light(b)
                end
            end
        end
    end
    for _, b in self.beacons do
        if not b.shown and State.is_lit(b.entity) then self:show(b) end
    end
    self:refresh()
end

return Ridge
