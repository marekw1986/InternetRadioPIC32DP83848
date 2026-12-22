#ifndef RADIO_SCREEN_H
#define	RADIO_SCREEN_H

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

#ifdef	__cplusplus
}
#endif

#endif	/* RADIO_SCREEN_H */
