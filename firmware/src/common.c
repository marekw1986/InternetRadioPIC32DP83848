#include <stdio.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "common.h"
#include "definitions.h"
#include "tcpip/tcpip.h"
#include "system/fs/sys_fs.h"
#include "system/debug/sys_debug.h"
//#include "wolfcrypt/hash.h"

#define NTP_TIMESTAMP_DIFF     (2208988800)    // 1900 to 1970 in seconds

// Set from config.json
int time_zone = 0;          // minutes west of Greenwich, without daylight saving time
bool daylight_saving = false;

static volatile uint32_t milliseconds = 0;
static volatile uint32_t upt = 0;

void AppDP83848ResetFunction(const struct DRV_ETHPHY_OBJECT_BASE_TYPE* pBaseObj, DRV_HANDLE handle) {
    SYS_CONSOLE_PRINT("Reseting PHY\r\n");
    DP_RST_Clear();
    CORETIMER_DelayUs(10);
    DP_RST_Set();
}

unsigned char BcdToByte(unsigned char bcd) {
    return ((bcd & 0xF0) >> 4) * 10 + (bcd & 0x0F);
}

unsigned char ByteToBcd(unsigned char i) {
    return ((i / 10) << 4) + (i % 10);
}

long map(long x, long in_min, long in_max, long out_min, long out_max) {
  return (x - in_min) * (out_max - out_min) / (in_max - in_min) + out_min;
}

time_t time(time_t *timer) {
    time_t timestamp = TCPIP_SNTP_UTCSecondsGet();
    if (timer) {
        *timer = timestamp;
    }
    return timestamp;
}

/* European Union rules: from the last Sunday of March to the last Sunday of October,
   changed at 1:00 UTC in all time zones */
bool is_summer_time(time_t utc) {
    struct tm t;
    gmtime_r(&utc, &t);
    if (t.tm_mon < 2 || t.tm_mon > 9) { return false; }
    if (t.tm_mon > 2 && t.tm_mon < 9) { return true; }
    /* Both months have 31 days, so their last Sunday is the 25th or later */
    bool changed = (t.tm_mday - t.tm_wday >= 25) && (t.tm_wday != 0 || t.tm_hour >= 1);
    return (t.tm_mon == 2) ? changed : !changed;
}

/* localtime() from the C library ignores time zones, use gmtime() etc. with this */
time_t local_time(void) {
    time_t utc = time(NULL);
    time_t local = utc - (time_t)time_zone * 60;
    if (daylight_saving && is_summer_time(utc)) { local += 3600; }
    return local;
}

/*
 * Reset info
 *
 * A crash and a hang end in the same way: the watchdog resets the device. What happened is
 * saved here first and printed after the restart.
 */

#define RESET_INFO_MAGIC        0x52535431
#define RESET_INFO_CALLS        12
#define RESET_INFO_SCAN_WORDS   400
/* The watchdog period is 4 s, but its oscillator isn't accurate. What the main task does is
   saved again and again until the reset, so the last one counts. */
#define HANG_TIME_MS            2500
#define HANG_SAVE_PERIOD_MS     100

#define RAM_SIZE                0x20000u
#define FLASH_BEGIN             0x9D000000u
#define FLASH_END               0x9D080000u

/* Words in the context saved by FreeRTOS, see portSAVE_CONTEXT */
#define CONTEXT_RA              30
#define CONTEXT_EPC             31

typedef enum {RESET_INFO_NONE = 0, RESET_INFO_HANG, RESET_INFO_EXCEPTION, RESET_INFO_STACK_OVERFLOW, RESET_INFO_NO_MEMORY} reset_info_kind_t;

typedef struct {
    uint32_t magic;
    uint32_t kind;
    uint32_t code;                      // exceptions only
    uint32_t bad_address;               // exceptions only
    uint32_t address;
    uint32_t in_interrupt;
    uint32_t uptime;
    uint32_t calls[RESET_INFO_CALLS];   // the most recent first, 0 if there are less of them
    char task[configMAX_TASK_NAME_LEN];
} reset_info_t;

static reset_info_t reset_info __attribute__((persistent));
static volatile uint32_t app_alive_time;
static volatile bool app_watched = false;

extern TaskHandle_t xAPP_Tasks;
extern volatile UBaseType_t uxInterruptNesting;
extern UBaseType_t uxSavedTaskStackPointer;

static bool is_ram_word(uint32_t address) {
    uint32_t segment = address & 0xE0000000u;
    return (segment == 0x80000000u || segment == 0xA0000000u) && (address & 0x1FFFFFFFu) < RAM_SIZE && (address & 3u) == 0;
}

/* A return address points 8 bytes after an instruction that calls a function */
static bool is_return_address(uint32_t address) {
    if (address < FLASH_BEGIN + 8 || address >= FLASH_END || (address & 3u) != 0) { return false; }
    uint32_t instruction = *(const uint32_t*)(address - 8);
    uint32_t opcode = instruction >> 26;
    return opcode == 3                                                      // jal
        || (opcode == 0 && (instruction & 0x3Fu) == 9)                      // jalr
        || (opcode == 1 && ((instruction >> 16) & 0x1Eu) == 0x10);          // bltzal, bgezal (bal)
}

/* There are no frame pointers, so take everything on the stack that looks like a return
   address. Some of them may be left by functions that have already ended. */
static void save_calls(uint32_t sp) {
    int count = 0;
    for (int i = 0; i < RESET_INFO_SCAN_WORDS && count < RESET_INFO_CALLS; i++, sp += 4) {
        if (!is_ram_word(sp)) { break; }
        uint32_t value = *(const volatile uint32_t*)sp;
        if (is_return_address(value)) { reset_info.calls[count++] = value; }
    }
    while (count < RESET_INFO_CALLS) { reset_info.calls[count++] = 0; }
}

static void save_task_name(const char* name) {
    strncpy(reset_info.task, name, sizeof(reset_info.task) - 1);
    reset_info.task[sizeof(reset_info.task) - 1] = '\0';
}

/* Returns false if a crash has been saved already: only the first one matters, others may
   be caused by saving it */
static bool begin_crash_info(reset_info_kind_t kind, uint32_t address) {
    if (reset_info.magic == RESET_INFO_MAGIC && reset_info.kind > RESET_INFO_HANG) { return false; }
    memset(&reset_info, 0x00, sizeof(reset_info));
    reset_info.kind = kind;
    reset_info.address = address;
    reset_info.uptime = upt;
    reset_info.in_interrupt = (uxInterruptNesting != 0);
    reset_info.magic = RESET_INFO_MAGIC;
    return true;
}

void reset_info_save_exception(uint32_t code, uint32_t address) {
    if (!begin_crash_info(RESET_INFO_EXCEPTION, address)) { return; }
    reset_info.code = code;
    reset_info.bad_address = _CP0_GET_BADVADDR();
    if (xTaskGetCurrentTaskHandle() != NULL) { save_task_name(pcTaskGetName(NULL)); }
    save_calls((uint32_t)__builtin_frame_address(0));
}

void reset_info_save_stack_overflow(TaskHandle_t task, const char* name) {
    if (!begin_crash_info(RESET_INFO_STACK_OVERFLOW, 0)) { return; }
    save_task_name(name);
    save_calls(*(const uint32_t*)task);     // TCB begins with the stack pointer
}

void reset_info_save_no_memory(void) {
    if (!begin_crash_info(RESET_INFO_NO_MEMORY, 0)) { return; }
    if (xTaskGetCurrentTaskHandle() != NULL) { save_task_name(pcTaskGetName(NULL)); }
    save_calls((uint32_t)__builtin_frame_address(0));
}

/* Called from the timer interrupt, which has the lowest priority: it never interrupts others */
static void save_hang_info(void) {
    if (reset_info.magic == RESET_INFO_MAGIC && reset_info.kind > RESET_INFO_HANG) { return; }
    bool is_running = (xTaskGetCurrentTaskHandle() == xAPP_Tasks);
    /* A task that isn't running has its context saved where its TCB points */
    uint32_t context = is_running ? uxSavedTaskStackPointer : *(const uint32_t*)xAPP_Tasks;
    if (!is_ram_word(context)) { return; }

    reset_info.magic = 0;                   // not complete, the reset may come at any time
    reset_info.kind = RESET_INFO_HANG;
    reset_info.code = is_running;
    reset_info.bad_address = 0;
    reset_info.address = ((const uint32_t*)context)[CONTEXT_EPC];
    reset_info.in_interrupt = 0;
    reset_info.uptime = upt;
    save_task_name(pcTaskGetName(NULL));
    save_calls(context + CONTEXT_RA * 4);
    reset_info.magic = RESET_INFO_MAGIC;
}

void reset_info_app_alive(void) {
    app_alive_time = milliseconds;
    if (reset_info.kind == RESET_INFO_HANG) { reset_info.kind = RESET_INFO_NONE; }  // it was only slow
}

void reset_info_print(uint32_t rcon) {
    static const char* const kinds[] = {"", "main task hung", "exception", "stack overflow", "no memory for FreeRTOS"};
    bool power_on = (rcon & (_RCON_POR_MASK | _RCON_BOR_MASK)) != 0;    // RAM content is random
    bool watchdog = (rcon & _RCON_WDTO_MASK) != 0;
    bool valid = !power_on && reset_info.magic == RESET_INFO_MAGIC
              && reset_info.kind > RESET_INFO_NONE && reset_info.kind <= RESET_INFO_NO_MEMORY;

    if (watchdog && valid) {
        reset_info.task[sizeof(reset_info.task) - 1] = '\0';
        SYS_CONSOLE_PRINT("Reset cause: %s after %u s, task %s%s\r\n", kinds[reset_info.kind], (unsigned int)reset_info.uptime,
                          reset_info.task, reset_info.in_interrupt ? ", in an interrupt" : "");
        if (reset_info.kind == RESET_INFO_EXCEPTION) {
            SYS_CONSOLE_PRINT("Exception code %u, bad address 0x%08x\r\n", (unsigned int)reset_info.code, (unsigned int)reset_info.bad_address);
        }
        if (reset_info.kind == RESET_INFO_HANG && !reset_info.code) {
            SYS_CONSOLE_PRINT("The main task was waiting, the task above was running\r\n");
        }
        char line[(RESET_INFO_CALLS + 1) * 11 + 1];
        int len = snprintf(line, sizeof(line), "0x%08x", (unsigned int)reset_info.address);
        for (int i = 0; i < RESET_INFO_CALLS && reset_info.calls[i] != 0; i++) {
            len += snprintf(&line[len], sizeof(line) - len, " 0x%08x", (unsigned int)reset_info.calls[i]);
        }
        SYS_CONSOLE_PRINT("Code addresses: %s\r\n", line);
    }
    else if (watchdog) {
        SYS_CONSOLE_PRINT("Reset cause: watchdog, no details (interrupts were probably disabled)\r\n");
    }

    memset(&reset_info, 0x00, sizeof(reset_info));
    app_alive_time = milliseconds;
    app_watched = true;
}

void timer_callback(uint32_t status, uintptr_t context) {
    milliseconds++;
    if (app_watched) {
        uint32_t silence = milliseconds - app_alive_time;
        if (silence >= HANG_TIME_MS && silence % HANG_SAVE_PERIOD_MS == 0) { save_hang_info(); }
    }
    if ( (milliseconds%1000) == 0 ) {
        upt++;
    }
}

uint32_t millis(void) {
    return milliseconds;
}

uint32_t uptime(void) {
    return upt;
}

uint32_t get_fattime (void) {
    time_t rawtime;
    struct tm* current_time;
    
    rawtime = local_time();
    current_time = localtime(&rawtime);
    return ((DWORD)(current_time->tm_year - 80) << 25)
         | ((DWORD)(current_time->tm_mon + 1) << 21)
         | ((DWORD)current_time->tm_mday << 16)
         | ((DWORD)current_time->tm_hour << 11)
         | ((DWORD)current_time->tm_min << 5)
         | ((DWORD)current_time->tm_sec >> 1);
//    return 0xFFFFFFFF;
}

// Convert string to lowercase for case-insensitive comparison
void to_lower(char *str) {
    while (*str) {
        *str = (char)tolower((unsigned char)*str);
        str++;
    }
}

uint8_t is_audio_file (char* name) {
    const char* ext = strrchr(name, '.');
    if (!ext) { return 0; }
    char ext_lower[5];
    strncpy(ext_lower, ext, sizeof(ext_lower));
    ext_lower[4] = '\0';
    to_lower(ext_lower);
    return (strstr(name, ".mp3") || strstr(name, ".aac") || strstr(name, ".flac") ||strstr(name, ".wma") || strstr(name, ".mid"));
 }

/*
 * Task-safe wrappers for the C library heap. They use the same lock as
 * pvPortMalloc()/vPortFree() from heap_3.c (scheduler suspended), so the TCP/IP
 * stack, HTTP server, FatFS and FreeRTOS never modify the heap concurrently.
 * Unlike pvPortMalloc(), failed allocation just returns NULL and doesn't call
 * vApplicationMallocFailedHook() - the TCP/IP stack handles it on its own.
 * Must not be called from an ISR.
 */
void* safe_malloc(size_t size) {
    vTaskSuspendAll();
    void* ptr = malloc(size);
    (void)xTaskResumeAll();
    return ptr;
}

void* safe_calloc(size_t nmemb, size_t size) {
    vTaskSuspendAll();
    void* ptr = calloc(nmemb, size);
    (void)xTaskResumeAll();
    return ptr;
}

void safe_free(void* ptr) {
    vTaskSuspendAll();
    free(ptr);
    (void)xTaskResumeAll();
}

size_t heap_largest_free_block(void) {
    size_t low = 0;                 // can be allocated
    size_t high = 128 * 1024;       // can't be allocated, exceeds RAM size
    while (high - low > 1024) {
        size_t size = low + (high - low) / 2;
        void* ptr = safe_malloc(size);
        if (ptr != NULL) {
            safe_free(ptr);
            low = size;
        }
        else {
            high = size;
        }
    }
    return low;
}
