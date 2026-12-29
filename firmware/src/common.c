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

void timer_callback(uint32_t status, uintptr_t context) {
    milliseconds++;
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
