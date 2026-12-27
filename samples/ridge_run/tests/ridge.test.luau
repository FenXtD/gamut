-- Ridge Run rules and terrain (ADR-1354): beacons stand on the ground, lighting one updates the HUD,
-- and checkpoints carry lit beacons.
local T = {}
T.scene = "scenes/main.vscene"
T.timeout = 60 * 20

local function status_text()
    local s = scene.find("Status Text")
    return s and s:get("UiText").text or ""
end

function T:test_beacons_stand_on_the_terrain(t)
    t:wait(2)
    for i = 1, 5 do
        local b = scene.find("Beacon " .. i)
        t:expect(b ~= nil, "Beacon " .. i .. " exists")
        local p = b.position
        t:near(p.y, terrain.height(p.x, p.z) + 0.4, 0.01, "Beacon " .. i .. " sits on the ground")
        t:expect(p.y > 12, "Beacon " .. i .. " is on a hilltop above the valley floor")
    end
    t:expect(string.find(status_text(), "Beacons 0 / 5", 1, true) ~= nil, "the HUD starts at zero")
end

function T:test_walking_up_to_a_beacon_lights_it(t)
    t:wait(2)
    local b = scene.find("Beacon 1")
    local glow = b:find_child("Glow")
    t:near(glow:get("Light").intensity, 0, 1e-4, "an unlit beacon gives no light")
    t:equal(b:find_child("Flame"):particles().alive, 0, "an unlit beacon has no fire particles")
    t:expect(not b:find_child("Flame"):particles().emitting, "and has no fire")
    local player = scene.find("Player")
    player.position = b.position + vector.create(1, 0.5, 0)
    t:wait_until(function() return string.find(status_text(), "Beacons 1 / 5", 1, true) ~= nil end, 60 * 2, "beacon 1 lit")
    t:expect(glow:get("Light").intensity > 1, "a lit beacon glows")
    t:expect(b:find_child("Flame"):particles().emitting, "and burns")
    t:wait(30)
    local fire = b:find_child("Flame"):particles()
    t:expect(fire.emitted > 0 and fire.alive > 0, "the fire has emitted live particles: " .. fire.emitted .. " emitted, " .. fire.alive .. " alive")
end

function T:test_checkpoints_keep_lit_beacons(t)
    t:wait(2)
    local player = scene.find("Player")
    player.position = scene.find("Beacon 3").position + vector.create(0, 0.5, 1)
    t:wait_until(function() return string.find(status_text(), "Beacons 1 / 5", 1, true) ~= nil end, 60 * 2, "beacon 3 lit")
    player.position = vector.create(0, terrain.height(0, 0) + 0.5, 0)
    t:wait(2)
    local ok, err = save.checkpoint("ridge_test")
    t:expect(ok, "checkpoint written: " .. tostring(err))
    ok, err = save.restore("ridge_test")
    t:expect(ok, "checkpoint restored: " .. tostring(err))
    t:wait(3)
    t:expect(string.find(status_text(), "Beacons 1 / 5", 1, true) ~= nil, "the restored run still has one beacon: " .. status_text())
    t:expect(scene.find("Beacon 3"):find_child("Glow"):get("Light").intensity > 1, "beacon 3 is lit again")
    t:near(scene.find("Beacon 1"):find_child("Glow"):get("Light").intensity, 0, 1e-4, "beacon 1 is still dark")
    save.delete("ridge_test")
end

return T
