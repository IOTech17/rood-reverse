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
     cannot be changed.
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
You can change the settings of commands for sounds, music, effects and
animations, the size and place of text boxes, and the texts:

- **Commands** tab: pick a kind in the list (sound, music, ...), click a
  command and change its settings. Orange means changed; *Undo* brings the
  game's own value back.
- **Texts** tab: write your own words. Keep the codes at the start, such as
  `|!0||f32|`: they set the speed and the place of the text. *Add ▼* makes
  the game wait for a button. A text does not make its box larger: raise
  the text box command's `width` and `height` too (the build says when a
  text does not fit).
- **Apply now** saves, builds and reloads the room. The changes are part of
  the mod, next to the room's other changes.

`python3 port/tools/scripttool.py dump ZONE/ROOM` prints the same list.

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
  (`x`, `z`); `from` must be a room of the same zone.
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
  - `{"script": 0, "text": 0, "to": "|!0||f32|My words"}` replaces a text.
    The game's letters, digits and common signs can be used; `\n` starts a
    new line.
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
- Scripts: settings and texts can be changed, but commands and triggers
  cannot be added or removed yet.
- A room's entry script, texts included, can be at most 6144 bytes. The
  build stops with a message above that.
- A sound of group 3 comes from the sound file the script loaded: another
  number may be silent.
