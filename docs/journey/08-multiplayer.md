# 8. Multiplayer

Networking has a reputation, and it earned it. Gamut takes the worst parts off your plate: the
server owns the game, your own character is predicted so it feels instant, and the same scripts run
offline unchanged. You still have to think about who decides what. That part is the whole job, and
no engine can do it for you.

You'll run the multiplayer template, learn the three questions every networked script asks, and
then turn the coin arena into a game of tag with lag-compensated freeze shots.

## Run the arena

```bash
$B/gamut new Tag --template multiplayer
$B/gamut serve Tag --port 27015                                  # a dedicated headless server
$B/gamut run Tag --connect 127.0.0.1:27015 --name ann            # player one
$B/gamut run Tag --connect 127.0.0.1:27015 --name ben            # player two
```

Or host and play in the same window with `$B/gamut run Tag --host --port 27015 --name host`.

In the Studio it's even quicker. Play > Play as Host runs Play mode as a session with you as player
0. Set In-editor clients to add up to three more players, each in its own world, and switch
between them with Ctrl+1 to 4:

```bash
$B/gamut_editor Tag --host --port 27960 --clients 2 --show network
```

Window > Network shows the server key, a join command you can copy, bandwidth graphs, the players
and every replicated entity.

## How a session works

1. The server runs the game: scripts, physics, AI and Behaviours.
2. Every entity with a `NetworkIdentity` is replicated: position and rotation, network variables and
   replicated components (Attributes, Inventory, Tags).
3. One entity has `player_template` ticked on its NetworkIdentity. The server spawns a copy for each
   client and feeds it that client's input.
4. Clients predict their own player and reconcile with the server. Everyone else is drawn 100 ms in
   the past so they move smoothly.
5. Snapshots go out 30 times a second as small deltas against what each client already confirmed.
6. Traffic is encrypted and authenticated by default. `gamut serve --password` adds a password,
   and `--server-key` lets players pin the server's key.

## The three questions

Every networked script asks one of these:

| Question | Call | Use it to |
|---|---|---|
| Am I the one who decides? | `net.authority()` or `entity:has_authority()` | Change score, health, spawns, anything that matters. True offline and on the server. |
| Is this my character? | `entity:is_local()` | Read input, move, aim. |
| Is this just a picture? | neither | Run cosmetics only: animation, facing, colours, sounds. |

The template's player is a good model. It moves when it has authority or is local, scores only
with authority, and does cosmetics everywhere:

```lua
function Player:update(dt)
    local e = self.entity
    if net.authority() or e:is_local() then
        local stick = input.vector("move_x", "move_y")
        e:move_character(vector.create(stick.x, 0, -stick.y) * self.speed)
        if input.action_pressed("jump") and e.grounded then e:jump(self.jump_speed) end
    end
    -- cosmetics on every machine...
end

function Player:on_trigger_enter(other)
    if not net.authority() then return end   -- only the server scores
    self.entity:set_net("score", (self.entity:get_net("score") or 0) + 1)
end
```

Network variables (`set_net` and `get_net`) are the easiest way to share state. Only the authority
sets them, and everyone can read them. For one-off things, send a message:

```lua
net.send("emote", "wave")                  -- client to server
net.send("round_over", { winner = id })    -- server to everyone; add a client id to target one

function Game:on_net_message(name, value, sender)
    if name == "emote" and net.is_server() then ... end
end
```

## Build it: freeze tag

The rules are simple. One player is It, and the It player's shot freezes someone for three seconds.
Running into a frozen player hands It over to them.

```lua
-- assets/scripts/tagger.luau, on the player template next to the template's player script
local Tagger = {}
Tagger.range = 30
Tagger.freeze_time = 3
Tagger.touch = 1.2   -- metres that count as running into someone

function Tagger:start()
    self.badge = self.entity:find_child("Badge")
    if net.authority() then
        local clients = net.clients()
        self.entity:set_net("it", #clients == 0 or self.entity:owner() == clients[1].id)
        self.entity:set_net("frozen", 0)
    end
end

function Tagger:update(dt)
    local e = self.entity
    if net.authority() then
        local f = e:get_net("frozen") or 0
        if f > 0 then e:set_net("frozen", math.max(0, f - dt)) end
        if e:get_net("it") then
            self:shoot()
            self:hand_over()
        end
    end
    -- Everyone: frozen players turn blue.
    if self.badge then
        local frozen = (e:get_net("frozen") or 0) > 0
        self.badge:set_color(if frozen then vector.create(0.4, 0.7, 1) else vector.create(1, 1, 1))
    end
end

-- Server only. Hits are judged against what the shooter saw on their screen.
function Tagger:shoot()
    local e = self.entity
    if not input.action_pressed("fire") then return end
    -- The template's player script turns its Robot child to face where it walks (the model looks
    -- along its +Z, the opposite of world_forward); the root itself never turns.
    local robot = e:find_child("Robot")
    local aim = if robot then -robot.world_forward else e.world_forward
    local hit = net.rewind_raycast(e.world_position + vector.create(0, 1.2, 0),
                                   aim, self.range, nil, e)
    local victim = hit and hit.root
    if victim and victim.valid and victim:get_net("frozen") ~= nil then
        victim:set_net("frozen", self.freeze_time)
        net.send("frozen", victim.id)   -- to every client
    end
end

-- Server only. Running into a frozen player makes them It.
function Tagger:hand_over()
    for _, c in net.clients() do
        local other = c.player
        if other and other.valid and other ~= self.entity and (other:get_net("frozen") or 0) > 0
            and vector.magnitude(other.position - self.entity.position) < self.touch then
            self.entity:set_net("it", false)
            other:set_net("it", true)
            other:set_net("frozen", 0)
            return
        end
    end
end

-- Every script with on_net_message receives every message, so each player's Tagger hears
-- "frozen"; only the one on this machine's own player plays the sound.
function Tagger:on_net_message(name)
    if name == "frozen" and self.entity:is_local() then audio.play("audio/freeze.ogg", { volume = 0.8 }) end
end

return Tagger
```

Input inside a script reads the client that owns the entity, so on the server
`input.action_pressed("fire")` means the owner of this player pressed fire. `rewind_raycast`
moves networked entities back to what that player's screen showed (up to 250 ms), so a shot that
looked like a hit is a hit. Freezing movement is left to you. Skip `move_character` in the player
script while `frozen` is above 0.

## Test it on a terrible connection

```bash
$B/gamut serve Tag --conditions profile=poor
$B/gamut simulate Tag --connect 127.0.0.1:27015 --name bot --hold D --frames 600
$B/gamut simulate Tag --connect 127.0.0.1:27015 --conditions latency=80,jitter=15,loss=0.05
```

The presets are `lan`, `good`, `average`, `poor` and `terrible`, and later keys override them
(`profile=poor,loss=0.1`). The same seed drops the same packets on every run, so a bug you saw
once is a bug you can see again. Headless `simulate` clients make cheap bots for load tests.

## Big sessions

Each NetworkIdentity has a Relevancy radius and a Priority. With a radius, a client only gets that
entity's state while its player is nearby. Project Settings > Multiplayer sets the snapshot rate
and size, a per-player bandwidth cap, and a priority distance that halves updates for far objects.
Window > Network and `net.stats()` show what's being deferred.

## Things to try

1. Add a round timer on the server that sends `round_over` and resets everyone's `it` and `frozen`.
2. Show a scoreboard from `net.clients()`, where each entry has `id`, `name`, `player` and `rtt_ms`.
3. Use the Shooter Behaviour on the It player instead of the raycast. Its projectiles are
   lag-compensated too.
4. Ship a dedicated server: `gamut serve` runs headless, so it runs on a cheap Linux box.

Next: [9. Testing and performance](09-testing-and-performance.md).
