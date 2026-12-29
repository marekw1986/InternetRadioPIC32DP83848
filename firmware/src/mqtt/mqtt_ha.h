/*
 * Home Assistant integration over MQTT (wolfMQTT client).
 *
 * Broker address and login come from config.json (see settings/settings.h).
 * Without them the integration stays disabled and doesn't use any heap.
 */

#ifndef MQTT_HA_H
#define	MQTT_HA_H

#ifdef	__cplusplus
extern "C" {
#endif

/* Call once, when settings and the list of stations are loaded and the TCP/IP
   stack is ready. */
void mqtt_ha_init(void);
/* Non-blocking. Must be called periodically from the same task as
   VS1053_handle(), because it reads the player state without any locking. */
void mqtt_ha_handle(void);

#ifdef	__cplusplus
}
#endif

#endif	/* MQTT_HA_H */
