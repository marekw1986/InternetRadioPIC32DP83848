#ifndef RADIO_SCREEN_H
#define	RADIO_SCREEN_H

#include <stdbool.h>
#include <stdint.h>

#ifdef	__cplusplus
extern "C" {
#endif

/* Power up the Si4735 if needed, route it to the output, show the radio
   screen and start seeking the first station. */
void radio_screen_start(void);
/* Redraw the frequency and signal rows. */
void radio_screen_draw(void);
/* Call periodically while the radio screen is shown. */
void radio_screen_handle(void);
void radio_screen_seek_next(void);
void radio_screen_seek_prev(void);

/* Remote control. Unlike the functions above they work in any state of the UI
   and start the radio when it is off. Call from the task that runs the UI. */
void radio_screen_remote_seek(bool up);
/* Frequency in 10 kHz units, rounded to 100 kHz. False if it's out of the band. */
bool radio_screen_remote_tune(uint16_t freq);
/* Tuned frequency in 10 kHz units, 0 if the radio is off or no station was found yet */
uint16_t radio_screen_get_frequency(void);
bool radio_screen_is_seeking(void);

#ifdef	__cplusplus
}
#endif

#endif	/* RADIO_SCREEN_H */
