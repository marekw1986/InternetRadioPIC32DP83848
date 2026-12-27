/*
 * Announcements: short audio files (e.g. text to speech) fetched over HTTP and
 * played once. This module fetches and feeds the audio. Interrupting and
 * resuming whatever was played before is up to vs1053.c.
 *
 * All functions must be called from the task that runs VS1053_handle().
 */

#ifndef ANNOUNCEMENT_H
#define	ANNOUNCEMENT_H

#include <stdbool.h>

#ifdef	__cplusplus
extern "C" {
#endif

typedef enum {
    ANNOUNCEMENT_IDLE = 0,  // nothing to do, or it has just finished or failed
    ANNOUNCEMENT_FETCHING,  // connecting, the ring buffer isn't used yet
    ANNOUNCEMENT_READY,     // audio is coming: free the ring buffer and call announcement_play()
    ANNOUNCEMENT_PLAYING
} announcement_status_t;

/* Start fetching. Only one announcement at a time. */
bool announcement_start(const char* url);
/* Call periodically */
announcement_status_t announcement_handle(void);
void announcement_play(void);
void announcement_abort(void);
bool announcement_is_active(void);
/* HTTP header parser is shared with the stream client */
bool announcement_uses_parser(void);

#ifdef	__cplusplus
}
#endif

#endif	/* ANNOUNCEMENT_H */
