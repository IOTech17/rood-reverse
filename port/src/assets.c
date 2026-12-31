/* Loads the data blocks listed in assets_list.h from the user's disc into
 * the storage the game code links against.
 *
 * Each block is one contiguous array, filled with the same bytes the PS1
 * build would link at that place. The game's symbols (e.g. publisher_clut)
 * are defined as aliases at their offset inside the block, so code that reads
 * past one symbol into the next (palette followed by pixels) keeps working.
 */
#include "pc_assets.h"
#include "pc_iso9660.h"
#include "pc_platform.h"

#include <string.h>

#include "assets_list.h"

/* One 4-byte aligned array per block. */
#define DEFINE_BLOCK(id, size, file, offset) PC_ASSET(id, size);
PC_ASSET_BLOCKS(DEFINE_BLOCK)

/* Each game symbol = block address + offset, as a global assembler alias. */
#define PC_STR_(x) #x
#define PC_STR(x) PC_STR_(x)
#define DEFINE_ALIAS(sym, id, offset)                                                    \
    __asm__(".globl " #sym "\n.set " #sym ", " #id " + " PC_STR(offset) "\n");
PC_ASSET_SYMBOLS(DEFINE_ALIAS)

typedef struct {
    const char*    name;
    unsigned char* storage;
    uint32_t       size;
    const char*    file;
    uint32_t       offset;
} AssetBlock;

/* Tables the game's own sources define (without contents on the PC): they
 * stay in their overlay's data, which is reset with it (overlay_data.c). */
extern unsigned char vs_main_actions[], residentEffect[], vs_battle_keyStrings[];

#define DEFINE_ENTRY(id, size, file, offset) { #id, id, size, file, offset },
static const AssetBlock blocks[] = {
    PC_ASSET_BLOCKS(DEFINE_ENTRY)
    { "vs_main_actions", vs_main_actions, 0x3400, "SLUS_010.40", 0x3C1DC },
    { "residentEffect", residentEffect, 0x5200, "EFFECT/E000.P", 0 },
    { "vs_battle_keyStrings", vs_battle_keyStrings, 0x300, "BATTLE/BATTLE.PRG", 0x83758 },
};

int pc_assets_load(void)
{
    size_t i;
    int ok = 1;

    for (i = 0; i < sizeof blocks / sizeof blocks[0]; ++i) {
        const AssetBlock* b = &blocks[i];
        uint32_t lba, fileSize;

        if (!pc_iso_find(b->file, &lba, &fileSize)) {
            pc_log("assets: %s not found on the disc", b->file);
            ok = 0;
            continue;
        }
        if (!pc_iso_read(lba, fileSize, b->offset, b->storage, b->size)) {
            pc_log("assets: cannot read %s (+0x%X, %u bytes) from %s", b->name, b->offset,
                b->size, b->file);
            memset(b->storage, 0, b->size);
            ok = 0;
        }
    }
    if (ok) {
        pc_log("assets: %u data blocks loaded from the disc",
            (unsigned)(sizeof blocks / sizeof blocks[0]));
    }
    return ok;
}
