/* Controllers: PsyQ libpad on top of the host input (window.c).
 *
 * The game registers two receive buffers with PadInitDirect and reads them
 * every frame (vs_main_updatePadState). Each buffer holds the reply of one
 * controller port, as the PS1 controller protocol sends it:
 *   [0] 0x00 = data valid, 0xFF = no controller
 *   [1] (terminal ID << 4) | payload length in half-words: 0x41 = digital pad
 *   [2] [3] buttons, active low (0 = pressed); see PC_BTN_* in pc_pad.h
 * We emulate a digital pad on port 1 and nothing on port 2.
 *
 * TODO(input): analog (DualShock) mode and vibration.
 */
#include "pc_pad.h"
#include "pc_platform.h"

#include <stddef.h>
#include <string.h>

#define PORT1 0x00
#define PORT2 0x10

#define ID_DIGITAL      4    /* terminal ID reported by PadInfoMode */
#define REPLY_DIGITAL   0x41 /* ID 4, 1 half-word of payload */
#define PAD_STATE_DISCON 0
#define PAD_STATE_STABLE 6
#define INFO_CUR_ID     1

static unsigned char* rxBuf[2];
static int started;
static PC_HOST uint16_t heldButtons;   /* PC_BTN_* bits from the host, 1 = pressed */
static uint16_t scriptButtons; /* from --press (automated tests) */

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
        rxBuf[0][1] = REPLY_DIGITAL;
        rxBuf[0][2] = (unsigned char)(lines >> 8);
        rxBuf[0][3] = (unsigned char)(lines & 0xFF);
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

/* Only the current terminal ID is meaningful for a digital pad; it has no
 * extended (analog) modes, so every other query answers 0. */
int PadInfoMode(int port, int term, int offs)
{
    (void)offs;
    return (port == PORT1 && term == INFO_CUR_ID) ? ID_DIGITAL : 0;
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
