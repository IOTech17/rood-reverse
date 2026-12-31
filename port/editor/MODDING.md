# Making room mods

A mod is a folder holding a **recipe** (`mod.json`) and, if you want, your
own models (`.gltf` / `.glb`). It holds no game data. Whoever plays the
mod builds the game files from their own disc, so you can share the
folder without its `game` subfolder.

## In the editor

1. Start the game with `--editor`, or press F1 while playing. Load a save
   and walk into the room you want to change.
2. Open **Room builder** (bottom right; View menu if it is closed).
   Choose a mod folder and press Open. A new folder starts an empty mod.
3. Change the room with the tabs:
   - **Pieces**: the room's objects. Select one to see it outlined.
     *Remove from room* hides it. Tick *Clear its floor and walls* to
     also undo its collision. *Copy here* adds a copy at the place
     for new pieces: Ashley's feet, or a spot you click on the Game
     panel (*New pieces go: on a spot*, then *Pick*). *Add to this room* copies objects of another room (zone,
     room, a list like `3, 4-6`) or imports your own model. The
     *Collision* choice says how new pieces stop Ashley: walk on top,
     solid, or none.
   - **Enemies**: what the room creates when it loads (enemies, crates).
     Remove, or copy to Ashley's tile. Enemies the room's scenes use
     cannot be changed. *Add an enemy* puts any enemy of the game on
     Ashley's tile; Build says when the room is too full for it.
   - **Doors**: select a door, type a room (zone / room) and press
     *Lead there*. Ashley arrives where one of the game's own doors into
     that room puts him.
   - **Chests**: press *Change in this mod*, then set the lock (none,
     key, bound by magic, locked), the key item and up to three items
     (item number and count; the name shows next to it). Under
     *Weapons and armour*, each slot keeps its piece, is emptied, or takes
     a piece found in a chest of the game, with its stats and gems.
   - **Floor**: the walk map, drawn over the Game panel (green at
     Ashley's height, blue lower, orange higher, red walls; your paint
     has a white edge). Pause (F2), pick Floor, Wall or Erase and a brush
     size, then click or drag on the Game panel. Alt+click takes a
     cell's height. One sub-cell is 32 units; Ashley climbs about 64
     without jumping.
   - **Music**: the music number for the whole zone.
   While paused, the picture follows the free camera and the values you
   change (*View > Live view while paused*).
4. **Changes in this mod** lists everything. Take a change out with x.
   Open an added piece to move it (x, y, z of its bottom centre; a tile
   is 128 units, y is negative upwards), or press *Pick* and click the
   floor on the Game panel. Turn it or change its collision there too.
5. Press **Apply now**. The mod is saved and built, and the room reloads
   with it, with Ashley in the same place. *Play with this mod* restarts
   the game with the mod instead.

The **Scripts** window (under the Game panel) lists the room's triggers
and scripts: what starts each one, its conditions, and its commands.
Trigger tiles are drawn over the Game panel; the selected one is yellow.
You can change the settings of commands for actors, the camera, tests and
jumps, sounds, music, effects and animations, the size and place of text
boxes, and the texts:

- **Chart** tab: the script as a flow chart, from what starts it to its
  end, with a box for each run of commands and a line for each way it can
  go on (*yes* / *no* after a test, *part* for what runs at the same
  time). Click a command to change it, as in the Commands tab; the mod's
  changes are in yellow. Drag with the right or middle button to move the
  chart, Ctrl + wheel to zoom.
- **Commands** tab: pick a kind in the list (*Actors*, *Camera*, ...), click a
  command and change its settings. Orange means changed; *Undo* brings the
  game's own value back.
- **Texts** tab: write your own words. Keep the codes at the start, such as
  `|!0||f32|`: they set the speed and the place of the text. *Add ▼* makes
  the game wait for a button. A text does not make its box larger: raise
  the text box command's `width` and `height` too (the build says when a
  text does not fit).
- **Remove** takes the selected command out of the script; *Put back*
  returns it. Jumps, loops and the script's end have to stay. Later
  commands may count on a removed one: try the scene after it.
- **Add a command before this one** puts a command before the selected one.
  **Add a message** adds a box with a new text and all the commands it
  needs; write its words under *Texts*.
- **Actors**: *Move an actor to a point* walks an actor there (*relative* 1:
  so far from where the actor is); *Wait for an actor* lets the script go on
  when the move is done. The arrow next to *Actor* lists those in the room;
  *Take Ashley's place* fills in where he stands.
- **Camera**: the camera looks from its place at its *view point*. Turn on
  the *Free camera* (Display window), find a good view and press **Add this
  view**: the scene is seen from there. To glide to a second view, add *Next
  view point* and *Next camera place* there, then *View point: move
  straight* and *Camera: move straight*, then *Wait for the camera*. The
  camera goes back to Ashley when the script ends.
- **Tests and jumps**: *If a story flag...* runs what comes after it only if
  the test holds; *Else go on at* says where the script goes on otherwise.
  An added test skips what you add after it at the same place. For more, add
  *A mark* where the script has to go on and pick it in the test, or in a
  *Jump ahead*. A jump only goes ahead, and cannot leave or enter a part
  that runs beside the script or a scene Start can skip. The game's own
  tests and jumps can lead elsewhere too.
- **Earlier** and **Later** move an added command among those added at the
  same place.
- **New script** makes an empty script. **Make a trigger** says what starts
  it: Ashley steps on tiles, or presses Cross facing a tile. *Once per
  visit* lets it run again only after he left the room. A step trigger
  needs that or a story flag, or its script would start again for as long
  as he stands there.
- **Event files** are the longer scenes, each a file of its own with one
  script. The window lists those the room starts (**Open** next to a
  trigger does the same) and, under *All event files*, the 101 the game
  uses, with a search by number, room or words. An open one shows what
  starts it and what it goes on with; change it like any script. The change
  counts wherever the game starts that file. *Back to room* returns.
- Click a trigger of the game, then **Remove**, and the room no longer has
  it. What it started (a scene, a warp) no longer comes from it.
- **Apply now** saves, builds and reloads the room. The changes are part of
  the mod, next to the room's other changes.

`python3 port/tools/scripttool.py dump ZONE/ROOM` prints the same list
(`dump event/11` for an event file, `events` for a list of them).

To play a mod without the editor: `vagrantstory --mod FOLDER/game`.
To build a mod from a terminal:
`python3 port/tools/modbuild.py build FOLDER/mod.json FOLDER/game [--disc DISC.bin]`.
`modbuild.py objects ZONE/ROOM` lists a room's objects.

## The recipe

```json
{"name": "My mod",
 "rooms": [
  {"room": "50/2",
   "remove": [38],
   "add": [
     {"from": "9/0", "objects": [2, 3], "at": [960, 0, 1088], "turn": 90},
     {"gltf": "models/obelisk.gltf", "at": [1088, 0, 1216], "collision": "solid"}],
   "spawns": {"remove": [0], "copy": [{"index": 2, "from": "50/1", "x": 11, "z": 9}]},
   "doors": [{"index": 1, "to": "9/3"}]},
  {"room": "50/1",
   "chests": [{"index": 0, "lock": "none", "items": [[445, 2]]}]}
 ],
 "zones": [{"zone": 50, "music": 54}]}
```

- `remove`: object numbers to hide. They keep their collision.
- `clear`: as `remove`, and the floor and walls the object most likely
  made (heights equal to its top) take the height of the floor around
  it.
- `add`: copies (`from` and `objects`) or models (`gltf`). `at` is the
  bottom centre, `offset` moves the piece by that much instead, `turn` is
  90, 180 or 270. `collision` is `surface` (default), `solid` or `none`.
- `paint`: `walls` lists sub-cells `[x / 32, z / 32]` Ashley cannot
  enter; `floors` lists `[x / 32, z / 32, y]` with the floor's world
  height. It is applied after the pieces' own collision.
- `spawns`: `remove` takes spawn numbers. `copy` puts a spawn on a tile
  (`x`, `z`), also from another room (`from`): enemies from any room of
  the game, objects from rooms of the same zone. `modbuild.py enemies`
  lists every kind of enemy as zone, room, spawn number, HP and name; the
  Enemies tab has the same list.
  - The enemy brings its strength, weapons, drops and textures. One from
    another zone is there each time the room loads: the story conditions
    of its own room are dropped. Bosses may count on their own room's
    scenes, so try them.
  - A room holds 8 enemies and actors at once (large ones of two parts,
    such as the Ghost, take two places) and about five different kinds,
    and the game's memory is small. The build counts all of that, with
    the actors of the room's scenes, and refuses a room that is too full.
    More of the same kind costs less than another kind.
  - A zone takes 16 kinds from other zones.
- `doors`: door `index` leads into room `to`. `via` picks which of the
  game's entrances into that room gives the arrival place.
- `chests`: `lock` is `none`, `key`, `magic` or `locked`; `key` is the
  key item; `items` lists up to three `[item, count]`. `equipment` maps
  slots (`weapon`, `blade`, `grip`, `shield`, `armor1`, `armor2`,
  `accessory`, `gem`) to `"empty"` or `{"from": "Z/R", "chest": i,
  "slot": name}`, a piece from a chest of the game.
  `modbuild.py equipment` lists them.
- `scripts`: changes to the room's scripts. `script` is the number of a
  triggered script, or `"entry"` for the one that runs when the room
  loads.
  - `{"script": 0, "at": 16, "command": "playSound", "set": {"sound": 5,
    "volume": 90}}` changes settings of one command. `at` is its place in
    the game's own script; `command` must be the command found there.
    `scripttool.py dump ZONE/ROOM` lists both, with the settings' names
    and values.
  - Tests and jumps have a setting `to`: the place where they go on (for a
    test, if it does not hold; for `ifSwitch`, if it does). It has to come
    after them.
  - `{"script": 0, "text": 0, "to": "|!0||f32|My words"}` replaces a text.
    The game's letters, digits and common signs can be used; `\n` starts a
    new line. The number after the script's last text adds one.
  - `{"script": 0, "at": 16, "command": "playSound", "remove": true}`
    removes a command. `command` can also be its number, such as `"0x65"`
    (for one without a name in the dump, the only way).
  - `{"script": 0, "before": 16, "add": "playSound", "set": {"sound": 5}}`
    adds a command before the one at that place. Several at the same place
    keep the recipe's order. Settings left out get a usual value.
  - An added `ifFlag`, `ifFlags` or `jump` without `to` skips the rest of
    what is added at its place. `"to": -1` leads to an added `mark` with
    number 1, `-2` to mark 2:

    ```json
    {"script": 3, "before": 16, "add": "ifFlag", "set": {"flag": 700, "test": 2, "value": 0, "to": -1}},
    {"script": 3, "before": 16, "add": "moveActor", "set": {"relative": 1, "x": 256, "frames": 40}},
    {"script": 3, "before": 16, "add": "waitActor"},
    {"script": 3, "before": 16, "add": "mark", "set": {"number": 1}}
    ```

    `test` is 0 `<=`, 1 `>=`, 2 `=`, 3 `!=`, 4 `<`, 5 `>`, 6 has a bit of.
  - `{"script": 3, "new": true}` makes an empty script with a free number
    (0 to 15). Its end is at 16, so commands go `"before": 16`.
  - Places are always those of the game's own script, whatever else the
    recipe adds or removes; jumps are corrected.
- `triggers`: what starts the scripts.
  - `{"remove": 0}` removes a trigger of the room (`dump` numbers them).
  - `{"when": "step", "run": 3, "once": true, "if": [{"tile": [13, 7]},
    {"stopped": true}]}` adds one that runs script 3. `when` is `step`, or
    `interact` (Cross), which needs `{"facing": [x, z]}`. Conditions, all
    of which must hold: `tile`, `area` (`[x, z, wide, deep]`), `facing`,
    `stopped`, `{"flag": 130, "is": ">=", "value": 21}` (`=`, `!=`, `<`,
    `<=`, `>`, `>=`), `{"item": 467}` (Ashley has it). `"not": true` in a
    condition turns it round. New triggers are asked before the game's own,
    and the first that fits wins.
- `events` (next to `rooms`): changes to event files, as in a room's
  `scripts` but without `script`:

  ```json
  "events": [{"event": 2, "scripts": [{"text": 0, "to": "Here I go."}]}]
  ```
- `zones`: `music` is a music number (0 is silence).

## Models

glTF 2.0, triangles, with one base colour texture (PNG) per material.
A material without a texture gets plain grey. Vertex colours (COLOR_0)
shade either one. One unit is one tile (128 game units), y up. Textures are
reduced to 16 colours and placed in the zone's free texture space. A
build stops with a message if the zone has no room left.

## Limits

- `clear` guesses which heights a piece made. Where it guesses wrong,
  paint the walk map by hand (Floor tab).
- Copies between zones take texture space in the target zone.
- Scripts: 76 kinds of command can be added. Loops, parts that run beside
  the script and scenes Start can skip cannot be added, nor new actors: a
  script moves those the room already has.
- Actors move in a straight line, through walls and over gaps.
- A room's entry script or an event file, texts included, can be at most
  6144 bytes. The build stops with a message above that. The disc's 411
  empty event files cannot be filled, and a new trigger cannot start an
  event file.
- A room holds up to 16 triggered scripts, 32767 bytes together, and 15
  triggers. The build stops above that. The game's own rooms have at most
  3880 bytes of triggered scripts; above that the build prints a note, as
  the memory left depends on the room. A 31 KB script ran in one room; it
  has not been tried in every room.
- *Once per visit* uses one of five flags the game's scripts leave free
  (53, 54, 56, 57, 59), so at most five scripts of a room can have it.
- A sound of group 3 comes from the sound file the script loaded: another
  number may be silent.
