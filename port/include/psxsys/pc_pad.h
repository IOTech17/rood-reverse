/* Controller emulation (port/src/pad.c). */
#pragma once
#include <stdint.h>

/* PS1 digital pad buttons, as the game sees them after inverting the
 * active-low reply: bits 8-15 = reply byte 2, bits 0-7 = reply byte 3. */
enum {
    PC_BTN_L2       = 1 << 0,
    PC_BTN_R2       = 1 << 1,
    PC_BTN_L1       = 1 << 2,
    PC_BTN_R1       = 1 << 3,
    PC_BTN_TRIANGLE = 1 << 4,
    PC_BTN_CIRCLE   = 1 << 5,
    PC_BTN_CROSS    = 1 << 6,
    PC_BTN_SQUARE   = 1 << 7,
    PC_BTN_SELECT   = 1 << 8,
    PC_BTN_L3       = 1 << 9,
    PC_BTN_R3       = 1 << 10,
    PC_BTN_START    = 1 << 11,
    PC_BTN_UP       = 1 << 12,
    PC_BTN_RIGHT    = 1 << 13,
    PC_BTN_DOWN     = 1 << 14,
    PC_BTN_LEFT     = 1 << 15,
};

/* Sets the buttons currently held (PC_BTN_* bits, 1 = pressed). */
void pc_pad_set_buttons(uint16_t pressed);

/* The "sticks" setting: what a controller with two sticks is to the game. */
enum {
    PC_STICKS_OFF,    /* a pad without sticks */
    PC_STICKS_PS1,    /* a DualShock */
    PC_STICKS_CAMERA, /* the same, but the right stick turns the camera */
};
#define PC_DEAD_ZONE_PS1 50 /* the game's own, in percent of a stick's way */
extern int pc_pad_sticks, pc_pad_dead_zone, pc_pad_camera_speed; /* percent */
extern int pc_pad_invert_x, pc_pad_invert_y;

/* The sticks of the controller in use (SDL's axes, -32768 to 32767), or
 * present = 0. Before pc_pad_set_buttons, which passes them on. */
void pc_pad_set_sticks(int present, int leftX, int leftY, int rightX, int rightY);

/* For the game's camera code: 1 if the right stick turns the camera, and by
 * how much this picture (4096 = a full turn). */
int pc_pad_camera(int* yaw, int* pitch);

/* Writes the controller replies into the game's buffers (once per vblank). */
void pc_pad_poll(void);

/* Buttons held by the --press test script, combined with the host input. */
void pc_pad_set_script_buttons(uint16_t pressed);

/* Buttons held on the host (keyboard and gamepad), for the bot state's
 * "keys" field: a recorder can log what a person pressed. */
uint16_t pc_pad_host_buttons(void);
