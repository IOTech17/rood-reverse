/* Data assets the PS1 build carves out of overlay files on the user's disc.
 * The PC build reserves zeroed storage here; pc_assets_load() fills it at
 * startup from the user's extracted disc files. Game data is never in git. */
#include "pc_platform.h"

PC_ASSET(credits, 0x1B80); /* ENDING/ENDING.PRG +0x5BFC */
PC_ASSET(creditsBg, 0x8C40); /* ENDING/ENDING.PRG +0x66B3C */
PC_ASSET(creditsFont, 0x7040); /* ENDING/ENDING.PRG +0x785C */
PC_ASSET(debugFont, 0x4D00); /* TITLE/TITLE.PRG +0x54B68 */
PC_ASSET(devCopyright, 0x400); /* ENDING/ENDING.PRG +0x6F77C */
PC_ASSET(developer, 0x380); /* TITLE/TITLE.PRG +0xBF2C */
PC_ASSET(episodeLogo, 0x4C0); /* ENDING/ENDING.PRG +0x72A6C */
PC_ASSET(fin, 0x1D0); /* ENDING/ENDING.PRG +0x7289C */
PC_ASSET(glyphWidths, 0xE0); /* ENDING/ENDING.PRG +0x777C */
PC_ASSET(illustDragon, 0x11A20); /* ENDING/ENDING.PRG +0x31CDC */
PC_ASSET(illustDuane, 0x11A20); /* ENDING/ENDING.PRG +0x5511C */
PC_ASSET(illustMerlose, 0x11A20); /* ENDING/ENDING.PRG +0x202BC */
PC_ASSET(illustSamantha, 0x11A20); /* ENDING/ENDING.PRG +0x436FC */
PC_ASSET(illustSydney, 0x11A20); /* ENDING/ENDING.PRG +0xE89C */
PC_ASSET(menuCopyright, 0x21C0); /* TITLE/TITLE.PRG +0x449A8 */
PC_ASSET(shugeki, 0x1940); /* ENDING/ENDING.PRG +0x70F5C */
PC_ASSET(titleLogo, 0x13E0); /* ENDING/ENDING.PRG +0x6FB7C */
PC_ASSET(titleScreenBg, 0x366D4); /* TITLE/TITLE.PRG +0xE2D4 */
PC_ASSET(uiTable, 0xF200); /* TITLE/TITLE.PRG +0x59868 */
