-- Helpers shared by the Ridge Run scripts through `require`. Lit beacons are network variables
-- ("lit" on each beacon, "lit" and "time" on the Ridge entity), so the same code reads the run's
-- state offline, on the server and on every client.
local State = {}
State.count = 5

function State.beacon(i)
    return scene.find("Beacon " .. i)
end

function State.is_lit(beacon)
    return beacon ~= nil and beacon:get_net("lit") == true
end

-- The nearest unlit beacon to `pos` (horizontal distance), or nil when all are lit.
function State.nearest_unlit(pos)
    local best, best_d = nil, math.huge
    for i = 1, State.count do
        local b = State.beacon(i)
        if b and not State.is_lit(b) then
            local p = b.position
            local d = vector.magnitude(vector.create(p.x - pos.x, 0, p.z - pos.z))
            if d < best_d then best, best_d = b, d end
        end
    end
    return best, best_d
end

-- Every hiker in the scene: the one player offline, one per joined client on a server.
function State.hikers()
    local out = {}
    for _, e in scene.query("CharacterController") do table.insert(out, e) end
    return out
end

-- The hiker this machine's input drives (offline: the only one).
function State.local_hiker()
    return net.local_player() or scene.find("Player")
end

return State
