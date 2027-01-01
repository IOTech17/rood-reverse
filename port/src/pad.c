/* Controllers: PsyQ libpad on top of the host input (window.c).
 *
 * The game registers two receive buffers with PadInitDirect and reads them
 * every frame (vs_main_updatePadState). Each buffer holds the reply of one
 * controller port, as the PS1 controller protocol sends it:
 *   [0] 0x00 = data valid, 0xFF = no controller
 *   [1] (terminal ID << 4) | payload length in half-words: 0x41 = digital pad
 *   [2] [3] buttons, active low (0 = pressed); see PC_BTN_* in pc_pad.h
 *   [4]-[7] 0x73 = DualShock only: right stick x, y, left stick x, y (0-255,
 *           128 = centre). The decomp's names of the two sticks are swapped.
 * We emulate a digital pad on port 1 and nothing on port 2; with the "sticks"
 * setting and a controller that has them, a DualShock in analog mode.
 *
 * TODO(input): vibration.
 */
#include "pc_pad.h"
#include "pc_platform.h"

#include <stddef.h>
#include <string.h>

#define PORT1 0x00
#define PORT2 0x10

#define ID_DIGITAL      4    /* terminal ID reported by PadInfoMode */
#define REPLY_DIGITAL   0x41 /* ID 4, 1 half-word of payload */
#define ID_DUALSHOCK    7
#define REPLY_DUALSHOCK 0x73 /* ID 7, 3 half-words */
#define PAD_STATE_DISCON 0
#define PAD_STATE_STABLE 6
#define INFO_CUR_ID     1

static unsigned char* rxBuf[2];
static int started;
static PC_HOST uint16_t heldButtons;   /* PC_BTN_* bits from the host, 1 = pressed */
static uint16_t scriptButtons; /* from --press (automated tests) */

PC_HOST int pc_pad_sticks, pc_pad_dead_zone = PC_DEAD_ZONE_PS1, pc_pad_camera_speed = 100;
PC_HOST int pc_pad_invert_x, pc_pad_invert_y;
static PC_HOST int hasSticks;
static PC_HOST unsigned char sticks[4] = { 128, 128, 128, 128 }; /* in the order of the reply */

/* The game ignores the inner half of a stick's way (64 of 128). Another dead
 * zone is stretched over that half, so its full tilt stays full tilt. */
static unsigned char stick_byte(int axis)
{
    int v = axis / 256, size = v < 0 ? -v : v;
    int dead = 128 * pc_pad_dead_zone / 100;
    if (pc_pad_dead_zone != PC_DEAD_ZONE_PS1) {
        size = size <= dead ? 0 : 64 + (size - dead) * 64 / (128 - dead);
    }
    v = 128 + (v < 0 ? -size : size);
    return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v);
}

void pc_pad_set_sticks(int present, int leftX, int leftY, int rightX, int rightY)
{
    hasSticks = present;
    sticks[0] = stick_byte(rightX);
    sticks[1] = stick_byte(rightY);
    sticks[2] = stick_byte(leftX);
    sticks[3] = stick_byte(leftY);
}

static int dualshock(void) { return pc_pad_sticks != PC_STICKS_OFF && hasSticks; }

/* A stick byte as a turn: 40 a picture at full tilt, the top speed of L1/R1. */
static int turn(int v, int invert)
{
    int past = v < 64 ? v - 64 : v > 192 ? v - 192 : 0;
    return past * 40 * pc_pad_camera_speed / (63 * 100) * (invert ? -1 : 1);
}

int pc_pad_camera(int* yaw, int* pitch)
{
    *yaw = *pitch = 0;
    if (pc_pad_sticks != PC_STICKS_CAMERA || !dualshock()) {
        return 0;
    }
    *yaw = turn(sticks[0], pc_pad_invert_x);
    *pitch = -turn(sticks[1], pc_pad_invert_y); /* up looks up */
    return 1;
}

/* Also refreshes the game's buffers right away: input is sampled when the
 * frame is presented, after this vblank's pc_pad_poll already ran, and the
 * game reads the buffers as soon as VSync returns. Without this the game
 * would see input one frame late. */
void pc_pad_set_buttons(uint16_t pressed)
{
    heldButtons = pressed;
    pc_pad_poll();
}

uint16_t pc_pad_host_buttons(void)
{
    return heldButtons;
}

void pc_pad_set_script_buttons(uint16_t pressed)
{
    scriptButtons = pressed;
    pc_pad_poll();
}

/* Fills the receive buffers like the controller interrupt does once per
 * vblank. */
void pc_pad_poll(void)
{
    uint16_t lines;
    if (!started) {
        return;
    }
    if (rxBuf[0] != NULL) {
        lines = (uint16_t)~(heldButtons | scriptButtons); /* active low */
        rxBuf[0][0] = 0x00;
        rxBuf[0][1] = dualshock() ? REPLY_DUALSHOCK : REPLY_DIGITAL;
        rxBuf[0][2] = (unsigned char)(lines >> 8);
        rxBuf[0][3] = (unsigned char)(lines & 0xFF);
        if (dualshock()) {
            memcpy(rxBuf[0] + 4, sticks, sizeof sticks);
        }
    }
    if (rxBuf[1] != NULL) {
        rxBuf[1][0] = 0xFF; /* no controller in port 2 */
    }
}

void PadInitDirect(unsigned char* port1, unsigned char* port2)
{
    rxBuf[0] = port1;
    rxBuf[1] = port2;
    if (port1 != NULL) memset(port1, 0xFF, 2);
    if (port2 != NULL) memset(port2, 0xFF, 2);
}

void PadStartCom(void)
{
    started = 1;
    pc_pad_poll();
}

int PadGetState(int port) { return port == PORT1 && started ? PAD_STATE_STABLE : PAD_STATE_DISCON; }

/* Only the current terminal ID is answered. The other queries are about
 * vibration and locking the analog mode: 0, as for a digital pad. */
int PadInfoMode(int port, int term, int offs)
{
    (void)offs;
    return (port == PORT1 && term == INFO_CUR_ID) ? (dualshock() ? ID_DUALSHOCK : ID_DIGITAL) : 0;
}

/* Actuators (vibration) are not emulated. PadSetActAlign reports success so
 * the game considers the controller configured. */
int PadSetActAlign(int port, unsigned char* data)
{
    (void)data;
    return port == PORT1;
}

void PadSetAct(int port, unsigned char* data, int len)
{
    (void)port;
    (void)data;
    (void)len;
}

int PadSetMainMode(int port, int offs, int lock)
{
    (void)port;
    (void)offs;
    (void)lock;
    return 0;
}
