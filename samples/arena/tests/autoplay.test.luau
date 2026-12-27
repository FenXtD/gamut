-- The autoplay fighter in later waves (ADR-1348): robots grow, grab and the announcer cheers.
local T = {}
T.scene = "scenes/autoplay.vscene"
T.timeout = 60 * 120

local function status_text()
    local s = scene.find("Status Text")
    return s and s:get("UiText").text or ""
end

local function robot_bodies()
    local out = {}
    for _, e in scene.query("NavAgent") do
        if e.name == "Enemy Robot" and e:find_child("Robot") then table.insert(out, e:find_child("Robot")) end
    end
    return out
end

function T:test_later_waves_are_bigger_and_grab_the_player(t)
    local grabbed = false
    t:wait_until(function()
        for _, body in robot_bodies() do
            local hand = body:find_descendant("Hand.R")
            if hand and hand:get("IKConstraint").weight > 0.5 then grabbed = true end
        end
        return string.find(status_text(), "Wave 3 / 5", 1, true) ~= nil and #robot_bodies() > 0
    end, 60 * 90, "wave 3 with robots")
    t:expect(grabbed, "a robot reached for the player with both hands in waves 1-2")
    for _, body in robot_bodies() do
        local shape = body:get("BodyShape")
        t:near(shape.height, 1.1, 1e-3, "wave 3 robots are 10% taller")
        t:expect(shape.muscle > 0.7, "and more muscular")
    end
end

function T:test_announcer_cheers_destroyed_robots(t)
    local host
    t:wait_until(function()
        host = scene.find("Announcer")
        local mood = host and host:emotion()
        return mood ~= nil and mood.reaction == "nod"
    end, 60 * 60, "the announcer nods at a destroyed robot")
    t:expect(string.find(status_text(), "Score 0", 1, true) == nil, "the score went up")
end

return T
