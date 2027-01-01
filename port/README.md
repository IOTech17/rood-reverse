# Playing the PC port

The port holds no game files. You need your own copy of Vagrant Story, US
version (SLUS-01040), as a raw disc image: a `.bin` (or `.img`) of 2352 bytes
per sector, alone or with its `.cue`.

It does not read Japanese or European versions, `.iso`, `.chd`, `.pbp`,
`.ecm`, archives, or folders of files taken out of the disc: the sound and
movies need the disc's own sectors. Your image is only read, never changed or
copied.

## The setup window

It opens by itself when no usable disc image is known. To open it again:
`vagrantstory --setup`, or in the game F1 > Game > Settings... (the game
restarts at the title screen).

1. **Game files**: choose the image or its folder, drop it on the window, or
   type its path. The window says what is wrong with a file it refuses. The
   whole file is then compared with the copy the port was tested with; a
   difference is a warning, not a refusal.
2. **Picture**: each renderer is tried first, and only those that work on
   your computer can be chosen. Without a change the game looks as it always
   did: software, 4:3, PS1 resolution.
3. **Controls**: the key and the controller's button for each button of the
   pad, with a warning when one is used twice or missing, and what the sticks of a controller do. By default nothing, as
   with the PS1's first pads.
4. **Start**: window or full screen, a texture pack, a mod.

If the game stops while it starts with OpenGL or Vulkan, the setup window
opens at the next start with software drawing chosen.

## The settings file

`~/.config/vagrantstory/settings.ini` (`$XDG_CONFIG_HOME` if set), lines of
`name = value`:

| Name | Values | Option |
| --- | --- | --- |
| `disc` | path of the image | `--disc` |
| `renderer` | `software`, `opengl`, `vulkan` | `--gl`, `--vulkan` |
| `scale` | 1 to 8 | `--scale` |
| `antialias` | 0, 2, 4, 8 | `--antialias` |
| `texture_filter` | `off`, `bilinear`, `trilinear` | `--texture-filter [TYPE]` |
| `anisotropy` | 0, 2, 4, 8, 16 (with a texture filter) | `--anisotropy` |
| `steady_textures` | `on`, `off`: textures follow the 3D surfaces exactly, without bending or shaking | `--steady-textures` |
| `in_between` | `on`, `off`: 60 pictures a second; each second one is drawn halfway between two of the game's 30 (OpenGL and Vulkan) | `--in-between` |
| `smooth_text` | `on`, `off`: letters, text boxes, lines and the HP, MP and RISK display at the picture's resolution (above 1x, without PS1 colours) | `--smooth-text` |
| `clean_movies` | `on`, `off`: the movies without the blocks and ripples of their compression, enlarged smoothly | `--clean-movies` |
| `ps1_colours` | `on`, `off` | `--ps1-colours` |
| `dither` | `on`, `off` (software only) | `--dither` |
| `aspect` | `4:3` to `4:1` | `--aspect` |
| `hud_4_3` | `on`, `off`: with a wide `aspect`, HUD, menus, title and movies keep their 4:3 shape | `--hud-4-3` |
| `fullscreen` | `on`, `off` | `--fullscreen` |
| `fast_loading` | `on`, `off`: files load without waiting for the speed of the PS1's drive; movies and music play as before | `--fast-loading` |
| `sticks` | `off`: a controller is a pad without sticks; `ps1`: as a DualShock in the original (left stick walks in any direction, right stick pushed far = R3, the first-person view; it also turns the map); `camera`: the same, but the right stick turns and tilts the camera | `--set` |
| `stick_dead_zone` | 5 to 80: how far a stick moves before it counts, percent (50 = the game's own) | `--set` |
| `camera_speed` | 25 to 300: of the right stick, percent (100 = as fast as L1 and R1) | `--set` |
| `invert_camera_x`, `invert_camera_y` | `on`, `off`: of the right stick | `--set` |
| `key_cross`, `key_l1`, ... | the key of each button of the pad: `up`, `down`, `left`, `right`, `cross`, `circle`, `square`, `triangle`, `l1`, `r1`, `l2`, `r2`, `l3`, `r3`, `start`, `select`. SDL's names of the keys, by their place on a US keyboard; `none`. Not F1, F2, F3, F5, F9, F11 and Escape | `--set` |
| `pad_cross`, `pad_l1`, ... | the controller's button, by its place: `a` (bottom), `b` (right), `x` (left), `y` (top), `leftshoulder`, `lefttrigger`, `leftstick`, `back`, `start`, `dpup`, ...; `none` | `--set` |
| `texture_pack` | folder | `--texture-pack` |
| `mod` | folder | `--mod` |

Options win over the file. `--set NAME=VALUE` changes any of them for one
run (also to turn one off), `--no-settings` ignores the file. Tests
(`--headless`, `--bot-state`) never use its picture settings or mod.

Saves and quick saves are in `~/.local/share/vagrantstory`
(`$XDG_DATA_HOME`).

## The AppImage

`port/appimage/build.sh` builds one file with the game, the editor, SDL3 and
the Python that the editor's tools use. It is made against Ubuntu 22.04,
so it needs a system with glibc 2.35 or newer (Ubuntu 22.04, Debian 12, Fedora
36, SteamOS 3.5); graphics drivers, sound and window system are the
system's own. Run `make` first (the PS1 build writes some headers).

It holds no data of the disc: it is compiled from the committed files, the
texts in `assets/` and the list of the disc's file positions, and everything
else is read from your disc image at each start.
`port/appimage/check_contents.py APPDIR DISC.bin` lists its files and any run
of bytes shared with the disc.

- Without FUSE: `./Vagrant_Story_PC-….AppImage --appimage-extract-and-run`.
- The game options work as usual, e.g. `./Vagrant_Story_PC-….AppImage --setup`.
- The Room builder, Scripts window and "Check with the bot" work in it. Only
  the source checkout has the PS1 comparison (PCSX-Redux) and the
  command-line tools' defaults.

Making mods: [editor/MODDING.md](editor/MODDING.md).
