/*
 * Settings of the radio, read from config.json at startup.
 *
 * The file is kept on the SPI flash. If there is a different, correct config.json on
 * the SD card at startup, it is copied to the flash and the radio is restarted.
 * Everything that isn't set in the file has its default value. See README.md for the
 * description of the file.
 */

#ifndef SETTINGS_H
#define SETTINGS_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Longest prefix of MQTT topics. Buffers in mqtt_ha.c depend on it. */
#define SETTINGS_MQTT_PREFIX_LEN    48

typedef struct {
    char host[64];              // empty if MQTT is disabled
    char user[33];              // empty if login isn't required
    char password[65];
    char prefix[SETTINGS_MQTT_PREFIX_LEN+1];    // of topics, without a slash at the beginning and end
    uint16_t port;
} settings_mqtt_t;

typedef struct {
    bool dhcp;
    uint8_t ip[4];              // addresses are used only without DHCP
    uint8_t netmask[4];
    uint8_t gateway[4];
    uint8_t dns[2][4];          // 0.0.0.0 if not used
    char ntp[64];
    int16_t timezone;           // minutes east of Greenwich, without daylight saving time
    bool dst;                   // change to daylight saving time automatically
    settings_mqtt_t mqtt;
} settings_t;

/* Set default values and add console commands */
void settings_init(void);

/* Read the settings from the SPI flash, or use default ones if it isn't available */
void settings_load(bool flash_available);

/* Copy config.json from the SD card to the SPI flash if it is correct and different.
   Both must be mounted. Returns true if it was copied, the radio has to be restarted then. */
bool settings_import(void);

/* Has to be called regularly after settings_load(). Passes the settings to the TCP/IP
   stack, which starts before any drive is available. */
void settings_handle(void);

const settings_t* settings_get(void);

#ifdef __cplusplus
}
#endif

#endif /* SETTINGS_H */
