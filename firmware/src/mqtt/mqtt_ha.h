/*
 * Home Assistant integration over MQTT (wolfMQTT client).
 *
 * Broker address and login are read from MQTT_CONFIG_PATH (user.h). Without
 * that file the integration stays disabled and doesn't use any heap.
 */

#ifndef MQTT_HA_H
#define	MQTT_HA_H

#ifdef	__cplusplus
extern "C" {
#endif

/* Read the configuration. Call once, when the USB drive is mounted and the
   TCP/IP stack is ready. */
void mqtt_ha_init(void);
/* Non-blocking. Must be called periodically from the same task as
   VS1053_handle(), because it reads the player state without any locking. */
void mqtt_ha_handle(void);

#ifdef	__cplusplus
}
#endif

#endif	/* MQTT_HA_H */
