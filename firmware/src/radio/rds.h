#ifndef RDS_H
#define	RDS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef	__cplusplus
extern "C" {
#endif

#define RDS_NAME_LEN    8
#define RDS_TEXT_LEN    64

typedef struct {
    uint8_t type;       /* group type, 0..15 */
    uint8_t version;    /* 0 = A, 1 = B */
    uint8_t text_ab;    /* RadioText A/B flag (group 2 only) */
    uint8_t segment;    /* low 4 bits of block B */
    uint8_t data[4];    /* blocks C and D, in transmission order */
} rds_group_t;

/* Forget everything received; call after every change of station. */
void rds_reset(void);
/* Feed one received group. Returns true if the name or text has changed. */
bool rds_process_group(const rds_group_t* group);
/* Station name and RadioText as plain ASCII without trailing spaces;
   empty until completely received. */
const char* rds_get_name(void);
const char* rds_get_text(void);

#ifdef	__cplusplus
}
#endif

#endif	/* RDS_H */
