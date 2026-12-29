/*
 * Console commands for the SPI flash drive:
 *   flashformat     - create an empty file system, erases everything
 *   flashcopy <path> - copy a file, e.g. /mnt/myDrive1/music/a.mp3, to the root
 *                     directory of the flash
 */

#ifndef FLASH_CMD_H
#define FLASH_CMD_H

#include <stdint.h>
#include <stdbool.h>
#include "system/fs/sys_fs.h"

void flash_cmd_init(void);

/* Copy an open file from its current position to a path on the flash. Adds the number
   of copied bytes to total. If it fails, prints the reason and removes the copy. */
bool flash_copy_file(SYS_FS_HANDLE src, const char* path, uint32_t* total);

#endif /* FLASH_CMD_H */
