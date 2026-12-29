#include <stdio.h>
#include <string.h>
#include "definitions.h"
#include "sst25.h"
#include "flash_cmd.h"

static void flash_cmd_format(SYS_CMD_DEVICE_NODE* pCmdIO, int argc, char** argv) {
    static const SYS_FS_FORMAT_PARAM opt = {
        .fmt = SYS_FS_FORMAT_FAT | SYS_FS_FORMAT_SFD,
        .n_fat = 1,
        .align = SST25_ERASE_SIZE / SST25_SECTOR_SIZE,
        .n_root = 128,
        .au_size = SST25_ERASE_SIZE,    // so that every cluster is one erase block
    };
    void* work = safe_malloc(SST25_ERASE_SIZE);
    if (work == NULL) {
        SYS_CONSOLE_PRINT("SPI flash: not enough memory\r\n");
        return;
    }
    SYS_CONSOLE_PRINT("SPI flash: formatting\r\n");
    SYS_FS_RESULT res = SYS_FS_DriveFormat(FLASH_MOUNT_NAME, &opt, work, SST25_ERASE_SIZE);
    safe_free(work);
    if (res == SYS_FS_RES_SUCCESS) {
        SYS_CONSOLE_PRINT("SPI flash: formatted\r\n");
        return;
    }
    SYS_FS_ERROR err = SYS_FS_Error();
    SYS_CONSOLE_PRINT("SPI flash: format error %d\r\n", err);
    /* Old content looks like a partition table without a partition. It is read
       only when the drive is mounted, so it has to be done again. */
    if (err == SYS_FS_ERROR_FORMAT_ABORTED && sst25_erase(0)) {
        SYS_CONSOLE_PRINT("SPI flash: invalid partition table erased, restart the radio and format again\r\n");
    }
}

static bool copy_data(SYS_FS_HANDLE src, SYS_FS_HANDLE dst, uint32_t* total) {
    /* Whole clusters are written at once, without reading and erasing blocks many times */
    uint8_t* buf = safe_malloc(SST25_ERASE_SIZE);
    bool ret = false;
    if (buf == NULL) {
        SYS_CONSOLE_PRINT("SPI flash: not enough memory\r\n");
        return false;
    }
    while (1) {
        WDT_Clear();        // the caller may be the task that normally does it
        size_t len = SYS_FS_FileRead(src, buf, SST25_ERASE_SIZE);
        if (len == (size_t)-1) { break; }
        if (len == 0) {
            ret = true;
            break;
        }
        if (SYS_FS_FileWrite(dst, buf, len) != len) { break; }
        *total += len;
    }
    safe_free(buf);
    return ret;
}

bool flash_copy_file(SYS_FS_HANDLE src, const char* path, uint32_t* total) {
    SYS_FS_HANDLE dst = SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_WRITE);
    if (dst == SYS_FS_HANDLE_INVALID) {
        SYS_CONSOLE_PRINT("Can't create %s, error %d\r\n", path, SYS_FS_Error());
        return false;
    }
    bool ret = copy_data(src, dst, total);
    if (SYS_FS_FileClose(dst) != SYS_FS_RES_SUCCESS) { ret = false; }
    if (!ret) {
        SYS_CONSOLE_PRINT("Copying failed after %u bytes, is the flash full?\r\n", (unsigned int)*total);
        SYS_FS_FileDirectoryRemove(path);
    }
    return ret;
}

static void flash_cmd_copy(SYS_CMD_DEVICE_NODE* pCmdIO, int argc, char** argv) {
    char path[SYS_CMD_READ_BUFFER_SIZE + sizeof(FLASH_MOUNT_NAME)];
    uint32_t total = 0;
    const char* name = (argc == 2) ? strrchr(argv[1], '/') : NULL;
    if (name == NULL || name[1] == '\0' || strncmp(argv[1], FLASH_MOUNT_NAME "/", sizeof(FLASH_MOUNT_NAME)) == 0) {
        SYS_CONSOLE_PRINT("Usage: flashcopy <path>, e.g. /mnt/myDrive1/music/file.mp3\r\n");
        return;
    }
    snprintf(path, sizeof(path), "%s%s", FLASH_MOUNT_NAME, name);

    SYS_FS_HANDLE src = SYS_FS_FileOpen(argv[1], SYS_FS_FILE_OPEN_READ);
    if (src == SYS_FS_HANDLE_INVALID) {
        SYS_CONSOLE_PRINT("Can't open %s, error %d\r\n", argv[1], SYS_FS_Error());
        return;
    }
    SYS_CONSOLE_PRINT("Copying to %s\r\n", path);
    if (flash_copy_file(src, path, &total)) {
        SYS_CONSOLE_PRINT("Copied %u bytes\r\n", (unsigned int)total);
    }
    SYS_FS_FileClose(src);
}

void flash_cmd_init(void) {
    static const SYS_CMD_DESCRIPTOR commands[] = {
        {"flashformat", (SYS_CMD_FNC)flash_cmd_format, ": format the SPI flash, erases all files"},
        {"flashcopy", (SYS_CMD_FNC)flash_cmd_copy, ": copy a file to the SPI flash"},
    };
    if (!SYS_CMD_ADDGRP(commands, sizeof(commands)/sizeof(commands[0]), "flash", ": SPI flash drive")) {
        SYS_CONSOLE_PRINT("SPI flash: can't add console commands\r\n");
    }
}
