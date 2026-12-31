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
3. **Start**: window or full screen, a texture pack, a mod.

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
| `ps1_colours` | `on`, `off` | `--ps1-colours` |
| `dither` | `on`, `off` (software only) | `--dither` |
| `aspect` | `4:3` to `4:1` | `--aspect` |
| `hud_4_3` | `on`, `off` | `--hud-4-3` |
| `fullscreen` | `on`, `off` | `--fullscreen` |
| `texture_pack` | folder | `--texture-pack` |
| `mod` | folder | `--mod` |

Options win over the file. `--set NAME=VALUE` changes any of them for one
run (also to turn one off), `--no-settings` ignores the file. Tests
(`--headless`, `--bot-state`) never use its picture settings or mod.

Saves and quick saves are in `~/.local/share/vagrantstory`
(`$XDG_DATA_HOME`).

Making mods: [editor/MODDING.md](editor/MODDING.md).
