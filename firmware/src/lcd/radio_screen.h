#ifndef RADIO_SCREEN_H
#define	RADIO_SCREEN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef	__cplusplus
extern "C" {
#endif

typedef enum {RADIO_BAND_FM, RADIO_BAND_AM} radio_band_t;      /* AM: long and medium wave */

/* Power up the Si4735 if needed, route it to the output, show the radio
   screen and start seeking the first station (FM). */
void radio_screen_start(void);
void radio_screen_start_band(radio_band_t band);
/* Redraw the frequency and signal rows. */
void radio_screen_draw(void);
/* Call periodically while the radio screen is shown. */
void radio_screen_handle(void);
void radio_screen_seek_next(void);
void radio_screen_seek_prev(void);

/* Remote control. Unlike the functions above they work in any state of the UI
   and start the radio when it is off. Call from the task that runs the UI. */
/* Seek in the band that is on. If the radio is off, start it in the given one. */
void radio_screen_remote_seek(radio_band_t band, bool up);
/* FM: in 10 kHz units, rounded to 100 kHz, 64..108 MHz. AM: in kHz, 153..279 and
   520..1710. False if it's out of the band. */
bool radio_screen_remote_tune(radio_band_t band, uint16_t freq);
/* Tuned frequency in the units above, 0 if the radio is off or no station was found yet */
uint16_t radio_screen_get_frequency(void);
/* The current band, or the last one if the radio is off */
radio_band_t radio_screen_get_band(void);
bool radio_screen_is_on(radio_band_t band);
bool radio_screen_is_seeking(void);

/* For tests that use the Si4735 directly: the chip is left alone until the radio
   is started again, the screen shows the given texts. Line-in must be active.
   Call again to change the texts. */
void radio_screen_hold(const char* info, const char* signal);
bool radio_screen_is_held(void);

#ifdef	__cplusplus
}
#endif

#endif	/* RADIO_SCREEN_H */
