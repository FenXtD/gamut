# Dialogue

If you can write a screenplay, you can write a Gamut conversation. No node graph spaghetti required
(though you can still make some if you miss it).

Gamut conversations are written as screenplays in `.vdlg` text files. The format is
close to Yarn Spinner and Ink, so a writer can type a whole scene without a node editor.

```text
// The gate at night
# start
Guard (angry): Halt! Who goes there?
Guard: State your business, {player_name}.
* I'm a traveller. -> friendly
* [if has_pass] Show the pass. -> pass  <<set showed_pass = true>>
* None of yours! -> angry
    <<set rudeness += 1>>
    <<event guard_insulted>>

# friendly
Guard (smile): Welcome, then. #voice=vo/guard_welcome.ogg
<<set met_guard = true>>
<<event gate_open>>
-> END

# pass
Guard (surprise): The king's seal!
-> friendly

# angry
<<if rudeness >= 2>>
Guard (angry): That's it. Guards!
<<event combat>>
<<else>>
Guard (frown): Watch your tongue.
<<endif>>
```

## Syntax

| Write | Meaning |
| --- | --- |
| `Speaker: text` | A spoken line. `Speaker (emotion): text` adds an emotion (for example `smile`, `frown`, `angry`, `surprise`). |
| plain text, or `: text` | Narration (no speaker). Start with `:` when the text itself contains a colon. |
| `#key=value` at the end of a line | Tags: voice clip, duration, camera, anything the game reads. |
| `{expr}` | Replaced by the value of an expression. |
| `#id=key` at the end of a line or choice | The line's string id: with a translation for `key` in the active locale, that text is shown instead (see Localization). A key has at most 16 dot-separated parts. |
| `# name` | Starts a section. Lines before the first section form `start`. A section ends the conversation unless it jumps. |
| `-> name`, `-> END` | Jump to a section, or end. |
| `* text -> name` | A choice. Consecutive `*` lines form one choice group. Without `->` the conversation continues after the group. |
| `* [if cond] text` | A choice offered only when `cond` is true. |
| `* [once] text` | A choice offered until it has been picked once; combine as `* [once if cond] text`. When every choice of a group is used up the conversation continues after it. |
| `* [fallback] -> name` | Never shown; taken at once when no other choice of the group can be offered. May have `[if]`, `[once]`, commands and content. |
| lines indented under `* text` | The choice's content: lines, branches, jumps and further (more indented) choices that play when it is picked. Afterwards the conversation follows the choice's `-> name`, or continues after the whole group. |
| `<<set x = expr>>` | Set a variable; also `+=`, `-=`, `*=`, `/=`. After a choice (same line or indented below) it runs when that choice is picked. |
| `<<event name>>` | Fire a game event. |
| `<<if c>>`, `<<elseif c>>`, `<<else>>`, `<<endif>>` | Branches. |
| `<<wait 1.5>>` | Pause. |
| `<<stop>>` | End the conversation. |
| `// comment` | Ignored. |

### Nested choices

Indent lines under a choice to make them its content. Choices inside the content form
a nested group; when it ends, the outer content carries on:

```text
Guard: What do you want?
* Ask about the town
    Guard: It's quiet.
    * Quiet?
        Guard: Too quiet.
    * Good.
    Guard: Anything else?
* Ask for a job -> work
    Guard: Let me think.
* Leave
Guard: Farewell.
```

- `<<set>>` and `<<event>>` lines directly under a choice still run the moment it is picked; the
  content starts at the first other line.
- A choice with content and `-> name` plays the content, then jumps. Without `->` it continues
  after the group (here at "Farewell."), skipping the other choices' content.
- An `<<if>>` opened inside content must end inside it. Tabs count as four spaces.
- Before ADR-0481 an indented line under a choice (other than `<<set>>`/`<<event>>`) was ordinary
  text after the group that every choice reached. It now belongs to the choice above it; unindent
  it to keep the old meaning.

### Once-only choices

Hub conversations loop back to a menu of questions; mark the questions `[once]` so each disappears
after it has been asked, as Ink's `*` choices and Yarn Spinner's `<<once>>` do:

```text
# hub
Guard: What now?
* [once] Ask about the town
    Guard: It's quiet.
    -> hub
* [once if has_pass] Show the pass #id=gate.pass -> pass
* Leave
```

- Picking a `[once]` choice sets a hidden variable, `$once.` followed by the choice's `#id`, or by
  `<section>.<n>` for the section's n-th `[once]` choice without an id. It is saved and restored
  with the dialogue's other variables, so a loaded game remembers what was asked. Give `[once]`
  choices an `#id` if you may reorder them: without one, adding a `[once]` choice above another in
  the same section renumbers it.
- `[once]` and `[if cond]` can come in either order; a choice takes one condition (join two with
  `&&`).

When every question has been asked, a `[fallback]` choice says what happens instead of showing an
empty menu, like Ink's choices without text:

```text
# hub
Guard: What now?
* [once] Ask about the town -> hub
* [once] Ask about the king -> hub
* [fallback]
    Guard: That's all I know.
Guard: Move along.
```

- A fallback has no text and no `#id`; `gamut strings --assign-ids` skips it. It can take `[if]`
  and `[once]`, `<<set>>`/`<<event>>` lines, indented content and `-> name`.
- The first fallback whose condition holds is taken; with none the conversation continues after
  the group, as before.

 `true`/`false`, `"strings"`, variables, `! && || == != < <= > >= + - * / %`,
parentheses and the functions `visited("section")`, `round`, `floor` and `abs`. A variable that was
never set reads as `false`, `0` or `""`. Games can supply outside values (inventory counts, quest
state) through a resolver.

## Localization

Give a line or a choice a string id with `#id=key`, and add the key to the project's string tables
(`assets/localization/<locale>.vstrings`, see Localization in [USER_GUIDE.md](USER_GUIDE.md)):

```text
Guard (angry): Halt! Who goes there? #id=gate.halt
Guard: Welcome, {name}. #id=gate.welcome
* I'm a traveller. #id=gate.traveller -> friendly
* [if item.pass > 0] Show the pass. -> pass #id=gate.pass
```

```json
{"name": "Français", "strings": {
    "gate": {"halt": "Halte ! Qui va là ?", "welcome": "Bienvenue, {name}.", "traveller": "Je suis voyageur."},
    "speaker": {"Guard": "Garde"}
}}
```

- The screenplay is the source language: in the default locale (`default_locale` in
  `gamut.project`) lines are always shown as written, so editing a line needs no table change. In
  other locales a line whose key has no (or an empty) translation is shown as written too.
- `{expr}` works inside translations, so word order can change per language.
- A choice's `#id` may come before or after `-> target`. On choices only `#name` tags count, so a
  choice like `* Room #2` keeps its text.
- Speaker names are translated through `speaker.<Name>` (for example `speaker.Guard`). The name in the
  screenplay still picks the speaking entity for lip sync and gaze.
- `gamut check` warns about ids that are missing from the default locale's table, and the usual
  per-locale check lists keys a language has not translated yet. Using one id on two different texts
  is a compile warning; `#id=` without a key is an error.
- `gamut strings <project>` lists the ids (and `speaker.<Name>` keys) missing from the default
  locale's table; `--write` adds them with the screenplay text, so `localization/en.vstrings` holds
  every line for translators and each other locale's check lists what is left to translate. It
  never changes an existing entry; `--no-speakers` skips speaker names.
- `gamut strings <project> --assign-ids` gives every line and choice without an `#id` one, named
  after the file and section (`gate.halt.3` for the third untagged line of `# halt` in `gate.vdlg`),
  and with `--write` adds the tags to the `.vdlg` files and the lines to the table in one go. Only
  the tags are added: each goes at the end of a line (before a `//` comment) or before a choice's
  `->`, ids already in use are skipped, and running it again changes nothing.
- From C++, `DialogueRunner::set_translator` supplies translations, `line().speaker_label` is the
  name to show, and `dialogue_strings(dialogue)` lists every id with its text, speaker and line
  (for exporting a script to translators).

## Running a dialogue from C++

```cpp
auto d = gamut::gameplay::parse_dialogue(text);      // Result<Dialogue>, errors name the line
gamut::gameplay::DialogueRunner run(std::make_shared<const gamut::gameplay::Dialogue>(*d));
run.start();
while (run.active()) {
    if (run.state() == DialogueState::Line) { show(run.line()); run.advance(); }
    else if (run.state() == DialogueState::Choice) run.choose(pick(run.choices()));
    else run.update(dt);
    for (auto& e : run.take_events()) fire(e);
}
```

Variables persist across `start()` calls; save them with `variables()` and restore them with
`set_variables()`.

## Conversations without code

Add a **Conversation** behaviour to a character and set **Dialogue** to a `.vdlg` file
(or type the screenplay into **Script**). When the player comes within **Range** and presses
Interact (E), the conversation plays in a dialogue box at the bottom of the screen: the speaker's
name, the line typed out at **Text Speed**, and the choices (W/S or the arrow keys pick, E selects;
E during typing shows the whole line). The box shows six choices at a time; a longer menu
scrolls with the selection and the hint shows where you are ("(8/9)"). A box you author in your
game's UI (the **Box** field) shows as many as it has `Choice 1`, `Choice 2`, ... parts (up to 32). While the box is open the player stands still: its
movement, looking, jumping, shooting and its own scripts' input are held (untick **Lock Player** to
let it walk during the conversation).

Set **Auto Advance** to a number of seconds and each line, once typed out, moves on by itself after
that long (E still skips ahead); a line with a `#voice=` recording also waits until the clip has finished, so spoken narration is never cut off. Choices always wait for the player. Narrators, barks
and briefings use it: the Dungeon Crawler demo's Keeper ([`dungeon_crawler`](https://github.com/FenXtD/gamut-demo-projects/tree/main/dungeon_crawler)) briefs the
hero on every floor with `keeper:talk()` and Auto Advance, so the headless autoplay never waits.

- Speakers are the objects with those names; use **Speakers** (`Guard=Gate Guard; You=Player`)
  when they differ. A speaker moves its mouth with the words (lip sync) and its Animator's
  `expression` parameter follows the emotion in parentheses: `smile`, `happy`, `laugh` (2),
  `frown`, `sad`, `angry` (3), `surprise`, `scared` (4), anything else neutral (0).
- `#voice=vo/line.ogg` plays a recorded line at the speaker and lip-syncs to it: the clip (WAV,
  Ogg Vorbis, MP3 or FLAC) is decoded once, its loudness envelope aligns the typed words phrase
  by phrase and closes the mouth in the pauses. A clip that cannot be read is reported once and
  the line lip-syncs from its text. Without a voice, `#duration=2.5` fits the lip sync to that
  length.
- `<<event open_gate>>` fires the gameplay event `open_gate` (listen for it in a script or a
  visual graph). Every conversation also fires `conversation_started`, `dialogue_line`,
  `dialogue_choice` and `conversation_ended`.
- Variables are shared by all conversations in the scene. Conditions can also read `score`,
  `health`, `item.Key` (how many Keys the player carries) and `talked.Guard` (how many
  conversations with the object named Guard have finished).

`gamut check` and export compile every `.vdlg` file and point at the line of any mistake.

## Scripts and visual graphs

```lua
local guard = scene.find("Guard")
dialogue.set("player_name", "Ada")   -- read in screenplays as {player_name} or in conditions
guard:talk("pass")                   -- start at # pass, wherever the player is
if guard:is_talking() then ... end
local who = dialogue.active()        -- the entity whose conversation is on screen, or nil
dialogue.stop()
local ok, err = dialogue.check(text) -- false, "line 3: ..." for a broken screenplay
```

Visual graphs have Start Conversation, End Conversation and Set Dialogue Variable nodes, and the
events On Conversation Started, On Conversation Ended, On Dialogue Line (speaker, text, emotion)
and On Dialogue Choice (choice number).
