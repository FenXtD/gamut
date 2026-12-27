-- The autoplay hiker climbs all five hills (ADR-1354): the run ends with every beacon lit.
local T = {}
T.scene = "scenes/autoplay.vscene"
T.timeout = 60 * 120

function T:test_autopilot_lights_every_beacon(t)
    t:wait_until(function()
        local s = scene.find("Banner")
        return s and string.find(s:get("UiText").text, "All beacons lit", 1, true) ~= nil
    end, 60 * 100, "all beacons lit")
    for i = 1, 5 do
        t:expect(scene.find("Beacon " .. i):find_child("Flame"):particles().emitting, "Beacon " .. i .. " burns")
    end
end

return T
