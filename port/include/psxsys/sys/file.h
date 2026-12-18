/* PC build: use the PsyQ <sys/file.h> flags without pulling in the host's <fcntl.h>. */
#pragma once
#include "../../../../include/psx/sys/fcntl.h"
#define O_RDONLY FREAD
#define O_WRONLY FWRITE
#define O_RDWR   FREAD | FWRITE
#define O_CREAT  FCREAT
#define O_NOBUF  FNBUF
#define O_NBLOCK FNBLOCK
#define O_NOWAIT FASYNC
#ifndef SEEK_SET
#define SEEK_SET 0
#endif
#ifndef SEEK_CUR
#define SEEK_CUR 1
#endif
#ifndef SEEK_END
#define SEEK_END 2
#endif
