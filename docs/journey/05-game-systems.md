# 5. Game systems

This is the chapter where a toy becomes a game. Stats, items, people who talk back, enemies who
think, and progress that survives a crash. Every system here is a component plus a few calls, so you
can bolt them on one at a time. You can also bolt all of them on at once at 2am, which I don't
recommend but completely understand.

Use the `3d` template for this chapter. It already has a scripted Mannequin player, a navmesh
companion and a behaviour-tree sentry to poke at.

```bash
$B/gamut new Keep --template 3d
$B/gamut_editor Keep --layout scripting
```

## Stats: attributes and effects

Add an `AttributeSet` to the player and type its attributes as one line:

```text
health = 100 [0..max_health]; max_health = 100; stamina = 50 [0..60]; armor = 0
```

Bounds can name other attributes, so raising `max_health` raises the ceiling. Then:

```lua
self.entity:attribute("stamina")              -- current value, base plus active effects
self.entity:modify_attribute("health", -15)   -- change the base, returns the new value
self.entity:set_attribute("armor", 5)

-- Poison: -3 health every second for 6 seconds. Stacks up to 3 times.
self.entity:apply_effect{
    name = "poison", attribute = "health", op = "add", magnitude = -3,
    duration = 6, period = 1, tag = "Status.Poisoned",
    stacking = "stack", max_stacks = 3,
}

-- A speed potion: x1.5 for 10 seconds, refreshed if you drink another.
-- (Attributes are numbers; your movement script decides what "speed" means.)
self.entity:apply_effect{ name = "haste", attribute = "speed", op = "multiply",
    magnitude = 1.5, duration = 10, stacking = "refresh" }
```

A duration of 0 applies the effect instantly to the base, and -1 lasts until
`remove_effect("poison")`. While an effect with a `tag` is active, the entity carries that tag, so
`has_tag("Status.Poisoned")` works and abilities can be `blocked_by` it. Scripts get
`attribute_changed` and `attribute_depleted` in `on_event`, and `attribute_depleted` is your death
check for a custom health system.

### Abilities that cost something

```lua
function Hero:update(dt)
    if input.action_pressed("fire") then
        local ok, why = self.entity:activate_ability{
            name = "fireball", cooldown = 1.2,
            cost = { stamina = 20 },
            blocked_by = "Status.Stunned",
        }
        if ok then self:cast_fireball()
        elseif why == "cannot_afford" then self:flash_stamina_bar() end
    end
end
```

The reasons are `"cooldown"`, `"blocked"`, `"missing_tags"` and `"cannot_afford"`. Regenerate
stamina with a permanent periodic effect from `start`:

```lua
self.entity:apply_effect{ name = "regen", attribute = "stamina", op = "add",
    magnitude = 2, duration = -1, period = 0.25 }
```

## Items: inventory, keys and doors

A Collectible of kind Item puts its item into the collector's `Inventory`. Scripts can do the rest:

```lua
self.entity:add_item("Potion", 3)
if self.entity:item_count("Potion") > 0 and input.action_pressed("interact") then
    self.entity:remove_item("Potion", 1)
    self.entity:heal(1)
end
for _, slot in self.entity:items() do log.info(slot.item, slot.count) end
self.entity:give_item(scene.find("Merchant"), "Gold", 10)
```

`inventory_changed` arrives in `on_event` with `{item, delta, count}`, so a HUD can redraw only
when something changes. You don't need code for locks at all. A Trigger with Required Item set to
Key won't fire until the player carries one, and it says "You need a Key" until then.

## People: dialogue

Conversations are screenplays in `.vdlg` files. Create `assets/dialogue/smith.vdlg`:

```text
# start
Smith (frown): Forge is cold. Bandits took my bellows.
* [if item.Bellows >= 1] Here, I found them. -> thanks
* Where did they go? -> where
* Not my problem. -> END

# where
Smith: The old mill, past the bridge. Mind the archers.
<<set quest_bellows = true>>
<<event quest_started>>
-> END

# thanks
Smith (smile): You're a legend. Take this, it's the best blade I've made.
<<set quest_done = true>>
<<event give_sword>>
-> END
```

1. Give the smith character a Conversation behaviour and set Dialogue to `dialogue/smith.vdlg`.
2. Walk up and press E. The box types the lines out. W and S pick a choice and E confirms.
3. The smith's mouth moves with the words (Lip Sync), its Animator's `expression` follows the
   emotion in brackets, and characters with Eyes look at whoever is speaking.

Conditions can read `score`, `health`, `item.<Name>` and `talked.<Object>` (how many conversations
with that object have finished). `<<event give_sword>>` fires a normal game event, so any script
can answer it:

```lua
-- on the smith
function Smith:on_event(name)
    if name == "give_sword" then
        scene.find("Player"):add_item("Sword", 1)
        scene.effect("sparks", { position = self.entity.position + vector.create(0, 1, 0) })
    end
end
```

From code, `dialogue.set("player_name", "Ada")` feeds `{player_name}` in lines,
`scene.find("Smith"):talk("thanks")` starts at a section from anywhere, and
`dialogue.check(text)` validates a screenplay. `gamut check` compiles every `.vdlg` and points at
the line of any mistake. `#voice=vo/smith_01.ogg` at the end of a line plays a recorded take and
lip-syncs to it. The full syntax is in [Dialogue](../DIALOGUE.md).

## Enemies that think: navigation and AI

### Walking somewhere

Add a `NavAgent` (or `NavAgent2D`) and call `set_destination`. Gamut builds the navmesh from the
static colliders and terrain on its own, and rebuilds it when they change.

```lua
self.entity:set_destination(scene.find("Campfire").position)
local nav = self.entity:nav_state()
if nav.reached then self:sit_down() end
```

`nav.find_path(a, b)` returns the waypoints if you want to steer yourself, which is what the
arena sample's autopilot does.

### Seeing and hearing

Give the guard a `Perception` (sight range, field of view, eye height, hearing range, memory) and
the player a `Perceptible`. Perception writes the blackboard keys `target`, `target_position`,
`target_visible`, `heard` and `noise_position`. Throwing a bottle is one line:

```lua
ai.report_noise(bottle.position, 8)   -- guards within hearing_range + 8 metres hear it
```

### Deciding: behaviour trees

Create `assets/ai/guard.vbt` (Assets > New Behaviour Tree opens the visual editor, or write JSON):

```json
{
  "blackboard": { "alert": false },
  "root": { "type": "selector", "reactive": true, "children": [
    { "type": "sequence", "name": "Fight", "children": [
      { "type": "check", "key": "target_visible", "op": "true" },
      { "type": "set", "key": "alert", "value": true },
      { "type": "move_to", "key": "target", "acceptance": 1.8 },
      { "type": "action", "action": "swing" },
      { "type": "wait", "seconds": 1.0 }
    ]},
    { "type": "sequence", "name": "Investigate", "children": [
      { "type": "check", "key": "heard", "op": "true" },
      { "type": "move_to", "key": "noise_position" },
      { "type": "wait", "seconds": 2, "deviation": 1 },
      { "type": "clear", "key": "heard" }
    ]},
    { "type": "sequence", "name": "Patrol", "children": [
      { "type": "random_point", "key": "wander", "radius": 8 },
      { "type": "move_to", "key": "wander" },
      { "type": "wait", "seconds": 3, "deviation": 1.5 }
    ]}
  ]}
}
```

Add a `BehaviorTree` pointing at `ai/guard.vbt`, plus a NavAgent and a Script. The `swing` action
is a method on the guard's script:

```lua
local Guard = {}
Guard.damage = 1

function Guard:swing(dt, first)
    local target = self.entity:bb_get("target")
    if not target or not target.valid then return "failure" end
    self.entity:look_at(target.position)
    self.entity:anim_trigger("attack")
    target:hurt(self.damage, self.entity)
    return "success"
end

return Guard
```

`"reactive": true` means the guard drops its patrol the moment it sees you. Window > AI Debugger
draws sight cones and noises and shows the live tree with each node's last result. For smarter
picks, swap the selector for a `utility` node that scores options, and use a `query` node ("Find
Best Point") to look for cover that's hidden from the target. Both are in [AI](../AI.md). The
sentry in this template is a utility tree with two script actions, so you can read a working one.

## Progress: saves and checkpoints

Two kinds of saving, for two jobs:

```lua
-- Settings and profile data: plain tables in named slots.
save.write("profile", { volume = 0.8, unlocked = { "forest", "mill" } }, "Profile")
local data, info = save.read("profile")

-- The whole game, right now: every entity, plus each script's save_state().
save.checkpoint("quick", "Before the mill")
save.restore("quick")   -- reloads at the end of this frame
```

Your scripts take part in a checkpoint with two callbacks:

```lua
function Quest:save_state() return { stage = self.stage, found = self.found } end
function Quest:load_state(s) self.stage, self.found = s.stage, s.found end
```

Saves are checksummed and written atomically, and saves of 4 KB or more are compressed. When your
data shape changes between versions, raise `save_version` in `gamut.project` and register an
upgrade with `save.migrate(1, function(data) data.coins = data.gold; return data end)`. Old saves
then load. The Robot Arena demo's HUD ([`arena/assets/scripts/hud.luau`](https://github.com/FenXtD/gamut-demo-projects/blob/main/arena/assets/scripts/hud.luau)) is a complete
quick save and quick load with on-screen messages.

## Many levels: scene transitions

```lua
scene.load("scenes/mill.vscene", { from = "bridge", lives = 3 })
-- in the next scene
local p = scene.params()
if p and p.from == "bridge" then player.position = scene.find("BridgeSpawn").position end
```

The switch happens at the end of the update, and every script restarts. Module-level Luau variables
survive the switch, which makes them a good place for run-wide state like a seed or a difficulty.
`gamut check` catches `scene.load` calls that name scenes which don't exist.

For a big world, skip the loading screens. `gamut world` splits a scene into cells that stream in
around the player. That's in chapter 6.

## Tuning knobs: console variables

```lua
local gravity = cvar.add("game.gravity_scale", 1, "How heavy everything feels", { min = 0.1, max = 3 })
```

Declared variables show up in the Studio Console and accept `+set game.gravity_scale 0.5` on the
command line. You can tweak feel while playing without rebuilding a thing.

## Things to try

1. Give the smith a second conversation that's only offered when `quest_done` is true.
2. Make the guard's sight shorter at night by reading the time of day and setting `Perception`
   fields with `entity:set("Perception", { sight_range = 5 })`.
3. Add an `on_event("attribute_depleted")` that rag-dolls the player with `set_ragdoll("passive")`
   on a character with a Ragdoll.
4. Save on every Checkpoint behaviour by listening for the `checkpoint` event and calling
   `save.checkpoint("auto")`.

Next: [6. Worlds and content](06-worlds-and-content.md).
