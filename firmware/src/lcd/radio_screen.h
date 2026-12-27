#ifndef RADIO_SCREEN_H
#define	RADIO_SCREEN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef	__cplusplus
extern "C" {
#endif

typedef enum {RADIO_BAND_FM, RADIO_BAND_AM} radio_band_t;      /* AM: long, medium and short wave, also SSB */

typedef enum {RADIO_MODE_AM, RADIO_MODE_LSB, RADIO_MODE_USB} radio_am_mode_t;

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
/* Seek in the band that is on. If the radio is off, start it in the given one.
   There is no seek in SSB, the frequency is changed by 100 Hz instead. */
void radio_screen_remote_seek(radio_band_t band, bool up);
/* FM: in 10 kHz units, rounded to 100 kHz, 64..108 MHz. AM: in 10 Hz units,
   153..30000 kHz, rounded to 1 kHz if not SSB. False if it's out of the band. */
bool radio_screen_remote_tune(radio_band_t band, uint32_t freq);
/* Tuned frequency in the units above, 0 if the radio is off or no station was found yet */
uint32_t radio_screen_get_frequency(void);
/* Modulation in the AM band. SSB needs a patch for the chip, read from SSB_PATCH_PATH.
   False if there is no patch. If the AM band is off, the mode is used next time. */
bool radio_screen_set_am_mode(radio_am_mode_t mode);
radio_am_mode_t radio_screen_get_am_mode(void);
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
