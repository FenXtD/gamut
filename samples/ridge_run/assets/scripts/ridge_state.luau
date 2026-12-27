-- State shared between the Ridge Run scripts through `require`: the rules script publishes the
-- beacon the autopilot should walk to and whether the run is over.
local State = {}

function State.reset()
    State.target = nil -- vector: the nearest unlit beacon
    State.over = false
end

State.reset()
return State
