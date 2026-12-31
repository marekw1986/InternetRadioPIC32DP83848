/* 
 * File:   common.h
 * Author: Marek
 *
 * Created on 20 grudnia 2015, 22:10
 */

#ifndef COMMON_H
#define	COMMON_H

#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include "system/fs/sys_fs.h"
#include "FreeRTOS.h"
#include "task.h"

//#define millis() xTaskGetTickCount()

typedef struct {
	uint16_t year;	/* 2000..2099 */
	uint8_t month;	/* 1..12 */
	uint8_t	mday;	/* 1.. 31 */
	uint8_t	wday;	/* 1..7 */
	uint8_t	hour;	/* 0..23 */
	uint8_t	min;	/* 0..59 */
	uint8_t	sec;	/* 0..59 */
} RTC;

#ifdef	__cplusplus
extern "C" {
#endif

extern int time_zone;
extern bool daylight_saving;

unsigned char BcdToByte(unsigned char bcd);
unsigned char ByteToBcd(unsigned char i);
//unsigned char StringToMACAddress(BYTE* str, MAC_ADDR* MACAddress);
long map(long x, long in_min, long in_max, long out_min, long out_max);
uint32_t millis(void);
uint32_t uptime(void);
time_t local_time(void);
bool is_summer_time(time_t utc);

/* Why the device was reset by the watchdog. The details are kept in RAM that isn't cleared
   on reset. Addresses can be changed to lines of code with xc32-addr2line and the .elf file
   of the same build. */
void reset_info_print(uint32_t rcon);       // at startup, also starts watching the main task
void reset_info_app_alive(void);            // called by the main task when it clears the watchdog
void reset_info_save_exception(uint32_t code, uint32_t address);
void reset_info_save_stack_overflow(TaskHandle_t task, const char* name);
void reset_info_save_no_memory(void);

void to_lower(char *str);
uint8_t is_audio_file (char* name);
#ifdef	__cplusplus
}
#endif

#endif	/* COMMON_H */
