-- Robot Arena project tests (ADR-1348): run with `gamut test samples/arena`.
local T = {}
T.scene = "scenes/main.vscene"
T.timeout = 900

local function robots() return scene.query("BodyShape") end

local function status_text()
    local s = scene.find("Status Text")
    return s and s:get("UiText").text or ""
end

function T:test_first_wave_spawns_shaped_robots_with_hand_rigs(t)
    t:wait_until(function() return string.find(status_text(), "Wave 1 / 5", 1, true) ~= nil end, 300, "wave 1 starts")
    t:wait_until(function()
        local n = 0
        for _, e in scene.query("NavAgent") do if e.name == "Enemy Robot" then n += 1 end end
        return n == 3
    end, 300, "three robots in wave 1")
    for _, e in scene.query("NavAgent") do
        if e.name == "Enemy Robot" then
            local body = e:find_child("Robot")
            t:expect(body ~= nil, "robot model")
            local shape = body:get("BodyShape")
            t:expect(shape.enabled, "BodyShape is on")
            t:near(shape.height, 1, 1e-4, "wave 1 robots are not grown")
            local hand = body:find_descendant("Hand.R")
            t:expect(hand:has("IKConstraint"), "right hand has an IK constraint")
            t:expect(body:find_descendant("IK Target Hand.L") ~= nil, "left hand target")
        end
    end
end

function T:test_player_reach_starts_relaxed(t)
    t:wait(2)
    local player = scene.find("Player")
    local hand = player:find_descendant("Hand.R")
    t:expect(hand and hand:has("IKConstraint"), "the player's right hand is rigged")
    t:near(hand:get("IKConstraint").weight, 0, 1e-4, "no orb, no reach")
    t:expect(player:find_descendant("IK Target Foot.L") == nil, "feet are not rigged")
end

function T:test_player_walks(t)
    t:wait(2)
    local player = scene.find("Player")
    local start = player.position
    t:hold("D")
    t:wait(45)
    t:release("D")
    local moved = vector.magnitude(vector.create(player.position.x - start.x, 0, player.position.z - start.z))
    t:expect(moved > 1, "moved " .. moved .. " m in 0.75 s")
end

function T:test_announcer_watches_and_reacts_to_the_first_wave(t)
    t:wait(2)
    local host = scene.find("Announcer")
    t:expect(host ~= nil, "the announcer is spawned")
    t:near(host.position.y, 2, 1e-3, "she stands on the wall")
    t:expect(host:has("Eyes") and host:has("Expression"), "eyes and expressions")
    t:wait_until(function() return string.find(status_text(), "Wave 1 / 5", 1, true) ~= nil end, 300, "wave 1 starts")
    t:wait(30)
    local mood = host:emotion()
    t:expect(mood ~= nil, "emotion state")
    t:log("announcer emotion", mood.emotion, mood.dominant)
    t:expect(string.find(mood.emotion, "surprised", 1, true) ~= nil, "she is surprised by the first wave: " .. mood.emotion)
end

function T:test_quick_load_restores_the_player(t)
    t:wait_until(function() return string.find(status_text(), "Wave 1 / 5", 1, true) ~= nil end, 300, "wave 1 starts")
    local player = scene.find("Player")
    t:press("F5")
    t:wait(2)
    local saved = player.position
    t:hold("W")
    t:wait(40)
    t:release("W")
    t:expect(vector.magnitude(player.position - saved) > 0.5, "the player moved after saving")
    t:press("F9")
    t:wait(2)
    player = scene.find("Player")
    t:near(vector.create(player.position.x, 0, player.position.z), vector.create(saved.x, 0, saved.z), 0.1,
        "quick load puts the player back")
    t:expect(string.find(status_text(), "Wave 1 / 5", 1, true) ~= nil, "still wave 1")
end

function T:test_intro_flies_from_the_announcer_to_the_player(t)
    t:wait(2)
    local cam = scene.find("Main Camera")
    local st = cam:sequence_state()
    t:expect(st and st.playing, "the intro sequence plays")
    t:expect(st.sequence == "sequences/arena_intro.vseq", "intro sequence " .. tostring(st.sequence))
    t:expect(cam.position.z < -5, "the intro opens on the announcer (camera z " .. cam.position.z .. ")")
    t:wait(200)
    st = cam:sequence_state()
    t:expect(not st.playing, "the intro has finished")
    t:expect(cam.position.z > 8 and cam.position.y > 4, "the orbit camera is behind the player")
end

function T:test_attack_skips_the_intro(t)
    t:wait(10)
    local cam = scene.find("Main Camera")
    t:press("J")
    t:wait(2)
    t:expect(not cam:sequence_state().playing, "attack skips the intro")
    t:wait(60)
    t:expect(cam.position.z > 5, "the orbit camera took over (camera z " .. cam.position.z .. ")")
end

return T
