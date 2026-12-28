# 4. Your first scripts

Gamut scripts are Luau, the typed Lua dialect Roblox built and open-sourced. It's small, fast and
forgiving, and it reloads while the game runs. Save the file and the change is live before you've
taken your hand off the mouse. Fair warning: that feedback loop is addictive.

This chapter teaches the scripting model by building on the platformer from chapter 2. You'll add
a combo meter that rewards fast coin chains, a dash ability with a cooldown, and a boss that gets
angrier as it loses health and calls in minions. Keep the Behaviours. Scripts are for the parts that
make your game yours.

Open the Scripting layout so the code editor, Console and Script Debugger are docked:

```bash
$B/gamut_editor Hopper --layout scripting
```

## The shape of a script

A script is a `.luau` file under `assets/` that returns a table. Every entity whose Script
component names the file gets its own instance of that table.

```lua
-- assets/scripts/bob.luau
local Bob = {}
Bob.height = 0.25   -- public fields show up in the Inspector, editable per entity
Bob.speed = 2

function Bob:start()
    self.base = self.entity.position   -- self.entity is the entity this instance runs on
    self.t = 0
end

function Bob:update(dt)
    self.t += dt
    local y = math.sin(self.t * self.speed) * self.height
    self.entity.position = self.base + vector.create(0, y, 0)
end

return Bob
```

1. Assets > New Script (or right-click a folder in Assets > New Script Here), and name it `bob.luau`.
2. Select a coin. Add Component > Script and point it at `scripts/bob.luau`.
3. Press Play. The coin floats. Change `Bob.height` in the Inspector for that one coin and leave
   the others alone.
4. While the game is still running, change `math.sin` to `math.cos` and save. The change applies
   with no restart. If the module defines `reload`, it's called after the swap.

### Callbacks you can define

| Callback | When it runs |
|---|---|
| `start()` | Once, before the first update |
| `update(dt)` | Every frame |
| `fixed_update(dt)` | At the fixed physics rate; drive character controllers here |
| `on_collision_enter(other, info)` / `on_collision_exit(other)` | Physics contacts; `info.point`, `info.normal` |
| `on_trigger_enter(other)` / `on_trigger_exit(other)` | Trigger colliders |
| `on_event(name, payload, sender)` | Behaviour events, your own events, timers, attribute and inventory changes |
| `on_click(button, action)` | A UiButton on this entity or a child was clicked |
| `on_value_changed(widget, action, value)` / `on_submit(widget, action, text)` | Sliders, toggles, text fields |
| `on_link_clicked(text, link)` | A `<link=id>` span in rich text was clicked |
| `save_state()` / `load_state(state)` | Your part of a checkpoint save |
| `on_net_message(name, value, sender)` | Multiplayer messages, chapter 8 |
| `on_sequence_event(name, payload, player)` | Timeline events from the Sequencer |

Every call has a time budget (0.25 s by default), so an accidental `while true do end` reports an
error instead of freezing the Studio. Built-in tables are read-only and there's no `io`. Use `save`
for files and `require("scripts/util")` to share code between scripts.

## Input actions, not keys

You can read raw keys with `input.pressed("Space")`, and it's fine for debugging. For gameplay,
read named actions. Then keyboards, mice and up to four gamepads all work, and players can rebind
them.

Edit > Input Actions... lists the project's actions. The defaults are `move_x`, `move_y`, `look_x`,
`look_y`, `jump`, `fire`, `interact`, `sprint`, `pause` and `help`. Add one called `dash`, bound to
`K` and `Pad.East`. It's saved in `gamut.project`:

```json
{ "name": "dash", "bindings": ["K", "Pad.East"] }
```

| Call | Returns |
|---|---|
| `input.action("dash")` | Held right now |
| `input.action_pressed("dash")` / `input.action_released("dash")` | Changed this frame |
| `input.value("move_x")` | -1 to 1, partial on analog sticks |
| `input.vector("move_x", "move_y")` | A vector of length at most 1 |

## Project 1: a combo meter

Behaviours already announce what they do. A Collectible sends `collected` to whoever picked it up,
with a payload of `{kind, amount, item}`. So a script on the player can count fast pickups without
touching the coins at all.

First the label. In the Place panel (the searchable grid of everything you can add), the
Interface group has UI Canvas and Text tiles. Add a canvas, add a Text under it, name the text
Combo Text and anchor its `UiRect` to the top centre.

```lua
-- assets/scripts/combo.luau
local Combo = {}
Combo.window = 1.5           -- seconds you have to grab the next coin
Combo.label = "Combo Text"   -- the UiText that shows the multiplier

function Combo:start()
    self.count = 0
    self.text = scene.find(self.label)
    self:show()
end

function Combo:on_event(name, payload)
    if name == "collected" and payload.kind == "score" then
        self.count += 1
        -- Restarting the same named timer pushes the deadline back.
        self.entity:start_timer("combo_reset", self.window)
        if self.count >= 3 then
            game.add_score(self.count - 2)   -- the third coin in a chain is worth 2, the fourth 3...
        end
        self:show()
    elseif name == "combo_reset" then
        if self.count >= 5 then
            events.emit("big_combo", { count = self.count })
        end
        self.count = 0
        self:show()
    end
end

function Combo:show()
    if not self.text then return end
    self.text:set_visible(self.count >= 2)
    self.text:set_text("x" .. self.count)
end

return Combo
```

Attach it to the player. Timers arrive as events with the timer's name, so one handler covers
pickups and the reset. `events.emit` with no target broadcasts to every script. Anything else in
the level can react to `big_combo` without knowing who sent it.

## Project 2: a dash with a cooldown

The dash reuses the Platformer Movement component. Any component's fields can be read and written
as a table with `entity:get` and `entity:set`, using the same names as the scene file.

```lua
-- assets/scripts/dash.luau
local Dash = {}
Dash.speed = 22         -- m/s while dashing
Dash.duration = 0.16    -- seconds
Dash.cooldown = 0.8

function Dash:start()
    self.normal = self.entity:get("PlatformerMovement")
end

function Dash:update(dt)
    if not input.action_pressed("dash") or not self.normal then return end
    local ok, reason = self.entity:activate_ability{ name = "dash", cooldown = self.cooldown }
    if not ok then
        log.info("no dash:", reason)   -- "cooldown" while it recharges
        return
    end
    -- A burst: much faster, with acceleration high enough to get there at once.
    self.entity:set("PlatformerMovement", { speed = self.speed, acceleration = 1000 })
    self.entity:start_timer("dash_end", self.duration)
    self.entity:emit_particles(12)   -- if the player has a ParticleEmitter
    audio.play("audio/dash.ogg", { volume = 0.7 })
end

function Dash:on_event(name)
    if name == "dash_end" then
        self.entity:set("PlatformerMovement", {
            speed = self.normal.speed,
            acceleration = self.normal.acceleration,
        })
    end
end

return Dash
```

`activate_ability` does the bookkeeping for you. It refuses while the cooldown runs and tells you
why. It can also charge a cost from an attribute (`cost = { stamina = 20 }`) and check tags
(`requires = "Status.Grounded"`, `blocked_by = "Status.Stunned"`). While the dash recharges the
entity carries the tag `Cooldown.dash`, which other scripts can test with `has_tag`.
`entity:ability_cooldown("dash")` gives the seconds left, which is handy for a HUD icon.

Put a sound at `assets/audio/dash.ogg` or remove that line. `audio.play` returns false when it
can't play something; it doesn't stop the script.

## Project 3: a boss with phases

Make a big sprite, Make it an Enemy, then change its Health to Max 10 and On Death to Nothing, so
the script handles the death. Untick Hazard > Stompable, because a stomp deals the enemy's full
health in one go and this fight would be over in a second. Instead, give your player a Shooter.
It fires with the `fire` action (left mouse or the right trigger), and its default Target Tag,
Enemy, matches anything with a Hazard. Make a small enemy into a prefab at `prefabs/slime.vprefab` (right-click >
Create Prefab).

```lua
-- assets/scripts/boss.luau
local Boss = {}
Boss.minion = "prefabs/slime.vprefab"
Boss.angry_speed = 4

function Boss:start()
    self.angry = false
end

function Boss:on_event(name, payload)
    if name == "damaged" then
        -- Health sends damaged {amount, health} to the entity that was hit.
        if not self.angry and payload.health <= 5 then
            self.angry = true
            self.entity:set("Patrol", { speed = self.angry_speed })
            self.entity:set_color(vector.create(1, 0.3, 0.3))
            for i = -1, 1, 2 do
                scene.instantiate(self.minion, {
                    position = self.entity.position + vector.create(i * 2, 1, 0),
                })
            end
            log.info("phase two")
        end
    elseif name == "died" then
        scene.effect("explosion", { position = self.entity.position })
        game.win()
        self.entity:destroy()
    end
end

return Boss
```

`scene.effect` makes one of twenty ready-made particle effects, `fire`, `torch`, `smoke`,
`sparks`, `explosion`, `impact_dust`, `blood`, `confetti`, `portal` and `healing` among them. In
a 2D scene it draws as sprites.

## Finding things

| You want | Call |
|---|---|
| One object by name | `scene.find("Gate")` |
| Everything with a component | `scene.query("Health")` |
| Everything with a tag | `scene.tagged("Enemy")` (a `Tags` component; `Enemy` matches `Enemy.Orc`) |
| A child | `self.entity:find_child("Gun")`, or `find_descendant` for any depth |
| What's in front of you | `physics.raycast(origin, direction, 20)` returns `{entity, point, normal, distance}` or nil |
| What's near you | `physics.overlap_sphere(center, 3)` (3D), `physics.overlap_circle(center, 3)` (2D) |
| A spawned copy | `scene.instantiate("prefabs/x.vprefab", { position = p, parent = e, name = "X" })` |

Entities you keep across frames can be destroyed by someone else. Check `e.valid` before using one.

## Moving things yourself

When you outgrow the movement Behaviours, give the entity a `CharacterController` (3D) or
`CharacterController2D` (2D) and drive it:

```lua
function Hero:fixed_update(dt)
    local stick = input.vector("move_x", "move_y")
    self.entity:move_character(vector.create(stick.x, 0, -stick.y) * self.speed)
    if input.action_pressed("jump") and self.entity.grounded then
        self.entity:jump(self.jump_speed)
    end
end
```

For rigid bodies use `entity.velocity`, `add_force`, `add_impulse` and `add_torque`. The Robot
Arena demo ([`arena/assets/scripts/player.luau`](https://github.com/FenXtD/gamut-demo-projects/blob/main/arena/assets/scripts/player.luau)) walks relative to the camera, uses the
navmesh for an autopilot and cross-fades animations, and the whole thing is about 150 lines.

## Visual scripts

Prefer boxes and wires? Assets > New Visual Script makes a `.vgraph`, which runs anywhere a Luau
script does. Point a Script component at it. Exposed variables become Inspector fields, On Event
receives the same events, and Delay, Cooldown, Gate and Do Once cover most game logic without
timers. F9 sets a breakpoint on a node and the pin values show live while paused. Mixing is fine:
some entities can run graphs and others Luau.

## Debugging

1. `log.info(...)`, `log.warn(...)` and `log.error(...)` print to the Console.
2. Window > Script Debugger lets you click a line number to break there. You get the call stack,
   locals, watches and an evaluate box, with F10, F11 and Shift+F11 to step. The Breakpoints tab adds
   conditions and log points.
3. In VS Code, install `tools/vscode-gamut` and add a launch configuration of type `gamut`. The same
   debugger then runs from your editor against a headless copy of the game.
4. The Problems panel and `$B/gamut check Hopper` compile every script, so a typo in a file you
   haven't opened yet still gets caught.

## Things to try

1. Show the dash cooldown as a `UiProgressBar` by setting `entity:set_ui_value(1 - left / cooldown)`
   every frame.
2. Give the boss a Shooter in phase two with `self.entity:set("Shooter", { automatic = true })`.
3. Listen for `big_combo` on the camera and shake it. You can nudge its position for a few frames.
4. Read every API in the [Luau reference](../SCRIPT_REFERENCE.md). It's long, and you'll find
   things like `entity:set_mesh_data` for procedural meshes that you didn't know you needed.

Next: [5. Game systems](05-game-systems.md).
