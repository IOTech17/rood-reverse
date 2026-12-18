#pragma once

#ifdef PLATFORM_PC
/* Links a DR_TPAGE packet (tpage arg1) after OT slot `after`; same effect as the asm below. */
#define insertTPage(after, arg1)                                                        \
    do {                                                                                 \
        unsigned int* _scr = (unsigned int*)0x1F800000;                                  \
        unsigned int* _slot = (unsigned int*)_scr[1] + (after);                          \
        unsigned int* _pkt = (unsigned int*)_scr[0];                                     \
        unsigned int _link = *_slot;                                                     \
        _pkt[1] = 0xE1000200 | ((arg1) & 0x1FF);                                         \
        _pkt[2] = 0;                                                                     \
        _pkt[0] = 0x02000000 | (_link & 0xFFFFFF);                                       \
        *_slot = (_link & 0xFF000000) | ((unsigned int)_pkt & 0xFFFFFF);                 \
        _scr[0] = (unsigned int)(_pkt + 3);                                              \
    } while (0)
#else

#define insertTPage(after, arg1)                                                        \
    __asm__("scratch = $t3;"                                                             \
            "tpageOp = $t4;"                                                             \
            "li         scratch, 0x1F800000;"                                            \
            "sll        $t0, %0, 2;"                                                     \
            "lw         $t4, 4(scratch);"                                                \
            "lw         $t7, 0(scratch);"                                                \
            "addu       $t0, $t4;"                                                       \
            "lw         $t1, 0($t0);"                                                    \
            "li         tpageOp, 0xE1000000;"                                            \
            "and        $t6, %1, 0x1FF;"                                                 \
            "or         tpageOp, 0x200;"                                                 \
            "or         tpageOp, $t6;"                                                   \
            "sw         tpageOp, 4($t7);"                                                \
            "sw         $zero, 8($t7);"                                                  \
            "li         $t5, 0xFFFFFF;"                                                  \
            "li         $t4, 0x2000000;"                                                 \
            "li         $t6, 0xFF000000;"                                                \
            "and        $t2, $t1, $t5;"                                                  \
            "or         $t4, $t2;"                                                       \
            "sw         $t4, 0($t7);"                                                    \
            "and        $t2, $t1, $t6;"                                                  \
            "and        $t4, $t7, $t5;"                                                  \
            "or         $t4, $t2;"                                                       \
            "sw         $t4, 0($t0);"                                                    \
            "addu       $t2, $t7, 0xC;"                                                  \
            "sw         $t2, 0(scratch);"                                                \
            :                                                                            \
            : "r"(after), "r"(arg1)                                                      \
            : "t0", "t1", "t2", "t3", "t4", "t5", "t6", "t7")

#endif // PLATFORM_PC
