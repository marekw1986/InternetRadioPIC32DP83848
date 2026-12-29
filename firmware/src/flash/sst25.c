#include <string.h>
#include "definitions.h"
#include "FreeRTOS.h"
#include "task.h"
#include "osal/osal.h"
#include "sst25.h"

#define SST25_SPI_SPEED_HZ      10000000    // 0x03 (read) works up to 25 MHz

#define CMD_WRITE_STATUS        0x01
#define CMD_READ                0x03
#define CMD_WRITE_DISABLE       0x04
#define CMD_READ_STATUS         0x05
#define CMD_WRITE_ENABLE        0x06
#define CMD_ERASE_4K            0x20
#define CMD_JEDEC_ID            0x9F
#define CMD_AAI_PROGRAM         0xAD        // 2 bytes at a time, address is incremented by the chip

#define STATUS_BUSY             0x01
#define STATUS_PROTECTION       0x3C        // BP0-BP3

#define BUS_TIMEOUT_MS          3000        // the SD card can occupy the bus for over a second
#define TRANSFER_TIMEOUT_MS     100
#define PROGRAM_TIMEOUT_MS      10          // 10 us according to the datasheet
#define ERASE_TIMEOUT_MS        500         // 25 ms according to the datasheet
#define DETECTION_ATTEMPTS      3

#define COMMAND_HANDLE          1           // operations are finished before their handle is returned

static DRV_HANDLE spi = DRV_HANDLE_INVALID;
static OSAL_MUTEX_DECLARE(mutex);           // DRV_SPI_Lock() doesn't distinguish tasks, only drivers
static volatile bool transfer_done;
static uint8_t attempts_left = DETECTION_ATTEMPTS;
static bool detected = false;
static uint32_t chip_size = 0;              // bytes, known when detected

static SYS_MEDIA_EVENT_HANDLER event_handler = NULL;
static uintptr_t event_context;

/* Check it before the condition it guards: the task can be preempted for longer
   than the timeout, so the condition has to be checked once more after it. */
static bool timeout(TickType_t start, uint32_t ms) {
    return (xTaskGetTickCount() - start) > pdMS_TO_TICKS(ms);
}

/* SPI bus */

static void spi_event_handler(DRV_SPI_TRANSFER_EVENT event, DRV_SPI_TRANSFER_HANDLE handle, uintptr_t context) {
    transfer_done = true;
}

static bool transfer(const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len) {
    DRV_SPI_TRANSFER_HANDLE handle;
    TickType_t start = xTaskGetTickCount();

    transfer_done = false;
    DRV_SPI_WriteReadTransferAdd(spi, (void*)tx, tx_len, rx, rx_len, &handle);
    if (handle == DRV_SPI_TRANSFER_HANDLE_INVALID) { return false; }
    bool expired;
    do {
        expired = timeout(start, TRANSFER_TIMEOUT_MS);
        if (transfer_done) { return true; }
    } while (!expired);
    return false;
}

static void bus_unlock(void) {
    DRV_SPI_Lock(spi, false);
}

/* The SD card driver keeps the bus for the whole command, including the check if
   the card is inserted, and it is slow when only its own task (every 10 ms) runs
   it. Run it from here, as the file system does when it waits for the card. */
static bool bus_lock(void) {
    static const uint8_t dummy = 0xFF;
    TickType_t start = xTaskGetTickCount();
    uint8_t i = 0;

    while (!DRV_SPI_Lock(spi, true)) {
        if (timeout(start, BUS_TIMEOUT_MS)) { return false; }
        DRV_SDSPI_Tasks(sysObj.drvSDSPI0);
        if (++i == 0) { vTaskDelay(1); }
    }
    /* The SD card driver doesn't lock the bus for some transfers. Send a byte with
       no chip selected, it is sent after everything that is already queued. */
    if (!transfer(&dummy, 1, NULL, 0)) {
        bus_unlock();
        return false;
    }
    return true;
}

/* Commands. The bus must be locked. */

static bool command(const uint8_t* cmd, size_t cmd_len, uint8_t* rx, size_t rx_len) {
    bool ret;
    FLASH_CS_Clear();
    ret = transfer(cmd, cmd_len, NULL, 0);
    if (ret && rx_len) { ret = transfer(NULL, 0, rx, rx_len); }
    FLASH_CS_Set();
    return ret;
}

static bool simple_command(uint8_t cmd) {
    return command(&cmd, 1, NULL, 0);
}

static bool read_status(uint8_t* status) {
    static const uint8_t cmd = CMD_READ_STATUS;
    return command(&cmd, 1, status, 1);
}

static bool wait_programmed(void) {
    TickType_t start = xTaskGetTickCount();
    uint8_t status;
    bool expired;
    do {
        expired = timeout(start, PROGRAM_TIMEOUT_MS);
        if (!read_status(&status)) { return false; }
        if (!(status & STATUS_BUSY)) { return true; }
    } while (!expired);
    return false;
}

static void set_address(uint8_t* cmd, uint32_t address) {
    cmd[1] = (uint8_t)(address >> 16);
    cmd[2] = (uint8_t)(address >> 8);
    cmd[3] = (uint8_t)address;
}

/* Operations. The mutex must be taken, the bus must not be locked. */

static bool wait_erased(void) {
    TickType_t start = xTaskGetTickCount();
    uint8_t status;
    bool expired;
    bool ret;
    do {
        expired = timeout(start, ERASE_TIMEOUT_MS);
        vTaskDelay(1);
        /* The SD card can be used while the flash is erasing */
        if (!bus_lock()) { return false; }
        ret = read_status(&status);
        bus_unlock();
        if (!ret) { return false; }
        if (!(status & STATUS_BUSY)) { return true; }
    } while (!expired);
    return false;
}

static bool read_data(uint32_t address, uint8_t* data, uint32_t len) {
    uint8_t cmd[4] = {CMD_READ};
    bool ret;
    set_address(cmd, address);
    if (!bus_lock()) { return false; }
    ret = command(cmd, sizeof(cmd), data, len);
    bus_unlock();
    return ret;
}

static bool erase_block(uint32_t address) {
    uint8_t cmd[4] = {CMD_ERASE_4K};
    bool ret;
    set_address(cmd, address);
    if (!bus_lock()) { return false; }
    ret = simple_command(CMD_WRITE_ENABLE) && command(cmd, sizeof(cmd), NULL, 0);
    bus_unlock();
    return ret && wait_erased();
}

static bool is_erased(const uint8_t* data, uint32_t len) {
    while (len--) {
        if (*data++ != 0xFF) { return false; }
    }
    return true;
}

static bool equals(uint32_t address, const uint8_t* data, uint32_t len) {
    uint8_t buf[64];
    while (len) {
        uint32_t part = (len < sizeof(buf)) ? len : sizeof(buf);
        if (!read_data(address, buf, part) || memcmp(buf, data, part) != 0) { return false; }
        address += part;
        data += part;
        len -= part;
    }
    return true;
}

/* Program one erased sector */
static bool program_sector(uint32_t address, const uint8_t* data) {
    uint8_t cmd[6] = {CMD_AAI_PROGRAM};
    uint32_t i;
    bool ret;

    if (is_erased(data, SST25_SECTOR_SIZE)) { return true; }

    if (!bus_lock()) { return false; }
    set_address(cmd, address);
    cmd[4] = data[0];
    cmd[5] = data[1];
    ret = simple_command(CMD_WRITE_ENABLE) && command(cmd, 6, NULL, 0) && wait_programmed();
    for (i = 2; ret && i < SST25_SECTOR_SIZE; i += 2) {
        cmd[1] = data[i];
        cmd[2] = data[i+1];
        ret = command(cmd, 3, NULL, 0) && wait_programmed();
    }
    /* Leave the programming mode, also after an error */
    ret = simple_command(CMD_WRITE_DISABLE) && ret;
    bus_unlock();
    return ret;
}

/* Replace the whole erase block. It isn't touched if it already contains the data. */
static bool write_block(uint32_t address, const uint8_t* data) {
    uint32_t i;
    if (equals(address, data, SST25_ERASE_SIZE)) { return true; }
    if (!erase_block(address)) { return false; }
    for (i = 0; i < SST25_ERASE_SIZE; i += SST25_SECTOR_SIZE) {
        if (!program_sector(address + i, data + i)) { return false; }
    }
    return equals(address, data, SST25_ERASE_SIZE);
}

static bool write_sectors(uint32_t address, const uint8_t* data, uint32_t len) {
    uint8_t* block = NULL;
    bool ret = true;

    while (ret && len) {
        uint32_t offset = address % SST25_ERASE_SIZE;
        uint32_t part = SST25_ERASE_SIZE - offset;
        if (part > len) { part = len; }

        if (part == SST25_ERASE_SIZE) {
            ret = write_block(address, data);
        }
        else {
            /* The rest of the block has to be preserved. There is no room for a
               static buffer, writing is rare. */
            if (block == NULL) { block = safe_malloc(SST25_ERASE_SIZE); }
            if (block == NULL) {
                SYS_CONSOLE_PRINT("SPI flash: not enough memory to write\r\n");
                return false;
            }
            ret = read_data(address - offset, block, SST25_ERASE_SIZE);
            if (ret) {
                memcpy(block + offset, data, part);
                ret = write_block(address - offset, block);
            }
        }
        address += part;
        data += part;
        len -= part;
    }
    if (block != NULL) { safe_free(block); }
    return ret;
}

/* Both chips have the same commands. Returns 0 for any other one. */
static uint32_t get_size(const uint8_t* id) {
    if (id[0] != 0xBF || id[1] != 0x25) { return 0; }
    if (id[2] == 0x41) { return 2UL * 1024 * 1024; }    // SST25VF016B
    if (id[2] == 0x4A) { return 4UL * 1024 * 1024; }    // SST25VF032B
    return 0;
}

static bool detect(void) {
    static const uint8_t cmd_id = CMD_JEDEC_ID;
    static const uint8_t cmd_unprotect[2] = {CMD_WRITE_STATUS, 0x00};
    uint8_t id[3] = {0};
    uint8_t status = 0xFF;
    bool ret;

    /* If only the microcontroller was reset, the chip can still be erasing or in the
       programming mode, in which it ignores other commands. */
    if (!bus_lock()) { return false; }
    ret = simple_command(CMD_WRITE_DISABLE);
    bus_unlock();
    if (!ret) { return false; }
    (void)wait_erased();

    if (!bus_lock()) { return false; }
    ret = command(&cmd_id, 1, id, sizeof(id));
    chip_size = ret ? get_size(id) : 0;
    if (chip_size != 0) {
        /* All blocks are write protected after power up */
        ret = simple_command(CMD_WRITE_ENABLE) &&
              command(cmd_unprotect, sizeof(cmd_unprotect), NULL, 0) &&
              read_status(&status) && (status & STATUS_PROTECTION) == 0;
        if (!ret) { SYS_CONSOLE_PRINT("SPI flash: can't disable write protection\r\n"); }
        else { SYS_CONSOLE_PRINT("SPI flash: %u MB\r\n", (unsigned int)(chip_size / (1024 * 1024))); }
    }
    else {
        SYS_CONSOLE_PRINT("SPI flash: not found, id %02X %02X %02X\r\n", id[0], id[1], id[2]);
        ret = false;
    }
    bus_unlock();
    return ret;
}

static bool range_valid(uint32_t address, uint32_t len) {
    return detected && len <= chip_size && address <= chip_size - len;
}

static bool lock(void) {
    return OSAL_MUTEX_Lock(&mutex, OSAL_WAIT_FOREVER) == OSAL_RESULT_TRUE;
}

static void unlock(void) {
    OSAL_MUTEX_Unlock(&mutex);
}

bool sst25_read(uint32_t address, uint8_t* data, uint32_t len) {
    bool ret;
    if (!range_valid(address, len) || !lock()) { return false; }
    ret = read_data(address, data, len);
    unlock();
    return ret;
}

bool sst25_erase(uint32_t address) {
    bool ret;
    if (!range_valid(address, SST25_ERASE_SIZE) || (address % SST25_ERASE_SIZE) || !lock()) { return false; }
    ret = erase_block(address);
    unlock();
    return ret;
}

static bool sst25_write(uint32_t address, const uint8_t* data, uint32_t len) {
    bool ret;
    if (!range_valid(address, len) || !lock()) { return false; }
    ret = write_sectors(address, data, len);
    unlock();
    return ret;
}

/* File system interface */

/* The file system calls it repeatedly until it succeeds */
static DRV_HANDLE media_open(const SYS_MODULE_INDEX index, const DRV_IO_INTENT intent) {
    if (detected) { return (DRV_HANDLE)1; }
    if (attempts_left == 0) { return DRV_HANDLE_INVALID; }
    attempts_left--;

    if (spi == DRV_HANDLE_INVALID) {
        DRV_SPI_TRANSFER_SETUP setup = {
            .baudRateInHz = SST25_SPI_SPEED_HZ,
            .clockPhase = DRV_SPI_CLOCK_PHASE_VALID_LEADING_EDGE,
            .clockPolarity = DRV_SPI_CLOCK_POLARITY_IDLE_LOW,
            .dataBits = DRV_SPI_DATA_BITS_8,
            .chipSelect = SYS_PORT_PIN_NONE,    // must stay low between transfers, see command()
            .csPolarity = DRV_SPI_CS_POLARITY_ACTIVE_LOW,
        };
        spi = DRV_SPI_Open(DRV_SPI_INDEX_0, DRV_IO_INTENT_READWRITE);
        if (spi == DRV_HANDLE_INVALID) { return DRV_HANDLE_INVALID; }
        DRV_SPI_TransferEventHandlerSet(spi, spi_event_handler, 0);
        DRV_SPI_TransferSetup(spi, &setup);
    }
    if (!lock()) { return DRV_HANDLE_INVALID; }
    detected = detect();
    unlock();
    return detected ? (DRV_HANDLE)1 : DRV_HANDLE_INVALID;
}

static void media_close(const DRV_HANDLE handle) {
}

static bool media_is_attached(const DRV_HANDLE handle) {
    return detected;
}

static SYS_MEDIA_GEOMETRY* media_geometry(const DRV_HANDLE handle) {
    static SYS_MEDIA_REGION_GEOMETRY regions[3] = {
        {.blockSize = SST25_SECTOR_SIZE},   // read
        {.blockSize = SST25_SECTOR_SIZE},   // write
        {.blockSize = SST25_ERASE_SIZE},    // erase
    };
    static SYS_MEDIA_GEOMETRY geometry = {
        .mediaProperty = (SYS_MEDIA_PROPERTY)(SYS_MEDIA_READ_IS_BLOCKING | SYS_MEDIA_WRITE_IS_BLOCKING),
        .numReadRegions = 1,
        .numWriteRegions = 1,
        .numEraseRegions = 1,
        .geometryTable = regions,
    };
    for (size_t i = 0; i < sizeof(regions)/sizeof(regions[0]); i++) {
        regions[i].numBlocks = chip_size / regions[i].blockSize;
    }
    return &geometry;
}

static void media_finish(SYS_MEDIA_BLOCK_COMMAND_HANDLE* handle, bool success) {
    *handle = COMMAND_HANDLE;
    if (event_handler) {
        event_handler(success ? SYS_MEDIA_EVENT_BLOCK_COMMAND_COMPLETE : SYS_MEDIA_EVENT_BLOCK_COMMAND_ERROR,
                      COMMAND_HANDLE, event_context);
    }
}

static void media_read(const DRV_HANDLE drv, SYS_MEDIA_BLOCK_COMMAND_HANDLE* handle, void* data, uint32_t sector, uint32_t count) {
    media_finish(handle, sst25_read(sector * SST25_SECTOR_SIZE, data, count * SST25_SECTOR_SIZE));
}

static void media_write(const DRV_HANDLE drv, SYS_MEDIA_BLOCK_COMMAND_HANDLE* handle, void* data, uint32_t sector, uint32_t count) {
    media_finish(handle, sst25_write(sector * SST25_SECTOR_SIZE, data, count * SST25_SECTOR_SIZE));
}

static void media_set_event_handler(const DRV_HANDLE handle, const void* handler, const uintptr_t context) {
    event_context = context;
    event_handler = (SYS_MEDIA_EVENT_HANDLER)handler;
}

static uintptr_t media_address(const DRV_HANDLE handle) {
    return 0;
}

static const SYS_FS_MEDIA_FUNCTIONS media_functions = {
    .mediaStatusGet = media_is_attached,
    .mediaGeometryGet = media_geometry,
    .sectorRead = media_read,
    .sectorWrite = media_write,
    .eventHandlerset = media_set_event_handler,
    .addressGet = media_address,
    .open = media_open,
    .close = media_close,
};

void sst25_init(void) {
    FLASH_CS_Set();
    if (OSAL_MUTEX_Create(&mutex) != OSAL_RESULT_TRUE) { return; }
    SYS_FS_MEDIA_MANAGER_Register(0, 0, &media_functions, SYS_FS_MEDIA_TYPE_SPIFLASH);
}
