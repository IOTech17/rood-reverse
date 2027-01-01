/* --smooth-text: the game's letters and lines at the picture's resolution.
 *
 * The font is 12 x 12 texel letters whose 16 levels say how much of a texel
 * the letter covers. Larger letters are worked out from them while the game
 * runs (letters.c), from the font the game loaded: a mod's or a
 * translation's as well. Lines (text boxes, the target sphere) are one PS1
 * pixel wide without its steps. */
#pragma once

extern int pc_letters_on;

enum { PC_FONT_X = 832, PC_FONT_W = 252, PC_FONT_H = 216, PC_LETTER = 12 };

/* The font's texture, 0 when it cannot be made: how much each point is
 * covered, for the font's PC_FONT_W x PC_FONT_H texels. */
unsigned pc_letters_texture(void);
void pc_letters_prepare(void); /* once a picture: begins on a new font */
/* A character or caption of the status display (HP, MP, RISK), w x h texels
 * at u, v of its texture page: a texture of its own, 0 when there is none. */
enum { PC_STATUS_X = 768 };
unsigned pc_letters_status(int u, int v, int w, int h);
/* The VRAM of [x0..x1] x [y0..y1] changed. */
void pc_letters_dirty(int x0, int y0, int x1, int y1);
