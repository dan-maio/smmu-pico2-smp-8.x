/* The modules of the board test, as they are on the card. */
    .section .rodata.agy_modules, "a"
    .macro module name, file
    .balign 4
\name:
    .incbin "\file"
\name\()_end:
    .endm
#include "modules_list.h"
