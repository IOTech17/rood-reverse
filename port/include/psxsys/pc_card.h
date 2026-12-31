/* Memory card emulation (port/src/card.c). */
#pragma once

/* Inserts the memory card images: each path is a raw 128 KiB .mcd file (a
 * missing file is created as a blank, formatted card); NULL or "" leaves the
 * slot empty. Call once at startup, before the game runs. */
void pc_card_init(const char* slot1, const char* slot2);

/* A trial run (pc_state.h pc_state_try) starts (1): the cards are copied, and
 * the image files are not written until it is undone (0). */
void pc_card_trial(int on);
