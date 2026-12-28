/*
 * Console commands for the SPI flash drive:
 *   flashformat     - create an empty file system, erases everything
 *   flashcopy <path> - copy a file, e.g. /mnt/myDrive1/music/a.mp3, to the root
 *                     directory of the flash
 */

#ifndef FLASH_CMD_H
#define FLASH_CMD_H

void flash_cmd_init(void);

#endif /* FLASH_CMD_H */
