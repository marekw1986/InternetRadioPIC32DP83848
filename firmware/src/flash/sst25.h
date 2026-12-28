/*
 * SST25VF016B driver: 2 MB SPI flash connected to the same SPI (SPI4) as the
 * SD card, chip select on RA1 (FLASH_CS).
 *
 * The flash is registered in the file system as /dev/mtda1, see the mount
 * table in initialization.c.
 */

#ifndef SST25_H
#define SST25_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SST25_SECTOR_SIZE       512                 // sector of the file system
#define SST25_ERASE_SIZE        4096                // smallest block that can be erased
#define SST25_SIZE              (2UL * 1024 * 1024)

/* Register the flash in the file system. Must be called before the scheduler
   is started. The chip is detected later, by the file system task. */
void sst25_init(void);

/* All of them block the calling task and can be called from any task */
bool sst25_read(uint32_t address, uint8_t* data, uint32_t len);
/* Address must be a multiple of SST25_ERASE_SIZE */
bool sst25_erase(uint32_t address);

#ifdef __cplusplus
}
#endif

#endif /* SST25_H */
