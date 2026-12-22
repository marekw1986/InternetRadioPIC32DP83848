#include <string.h>
#include "rds.h"

/*
 * Decoder for the RDS station name (PS, group 0) and RadioText (RT, group 2).
 * Text is published only when complete, so the screen never shows a mix of
 * two messages.
 */

#define NAME_SEGMENTS   4
#define NAME_ALL        ((1u << NAME_SEGMENTS) - 1u)
#define TEXT_SEGMENTS   16
#define TEXT_END        0x0D    /* ends a RadioText shorter than 64 characters */

static char name[RDS_NAME_LEN+1];
static uint8_t name_rx[RDS_NAME_LEN];       /* name being received */
static uint8_t name_prev[RDS_NAME_LEN];     /* previous complete name */
static uint8_t name_mask;
static bool name_prev_valid;

static char text[RDS_TEXT_LEN+1];
static uint8_t text_rx[RDS_TEXT_LEN];       /* text being received */
static uint16_t text_mask;
static uint8_t text_seg_len;                /* 4 in groups 2A, 2 in 2B */
static uint8_t text_ab;
static uint8_t text_last_segment;

/* RDS characters 0x80..0xFF (IEC 62106 table G0) without diacritics */
static const char rds_to_ascii[] =
    "aaeeiioouuNCSs!I" "aaeeiioouuncsgii" "aac%GenopEL$<^>v" "o123+Inuu?/o???S"
    "AAEEIIOOUURCSZDL" "AAEEIIOOUUrcszdl" "AAAOyYOOTNRCSZTd" "aaaowyootnrcszt ";

static char rds_char(uint8_t c) {
    if (c >= 0x80) { return rds_to_ascii[c - 0x80]; }
    if (c < 0x20 || c == 0x7F) { return ' '; }
    switch (c) {
        case '"':  return '\'';     /* the web UI puts the name in JSON */
        case '\\': return '/';
        case 0x5E:
        case 0x7E: return '-';      /* horizontal bar, overline */
        case 0x60: return '|';      /* double vertical line */
        default:   return (char)c;
    }
}

/* Convert to ASCII, trim trailing spaces, report if dst has changed */
static bool publish(char* dst, const uint8_t* src, uint8_t len) {
    char tmp[RDS_TEXT_LEN+1];

    for (uint8_t i = 0; i < len; i++) { tmp[i] = rds_char(src[i]); }
    while (len > 0 && tmp[len-1] == ' ') { len--; }
    tmp[len] = '\0';
    if (strcmp(dst, tmp) == 0) { return false; }
    strcpy(dst, tmp);
    return true;
}

void rds_reset(void) {
    name[0] = '\0';
    name_mask = 0;
    name_prev_valid = false;
    text[0] = '\0';
    text_mask = 0;
    text_last_segment = 0;
}

const char* rds_get_name(void) { return name; }
const char* rds_get_text(void) { return text; }

/* A name is accepted after it was received the same way twice in a row */
static bool process_name(uint8_t segment, const uint8_t* data) {
    uint8_t* dst = &name_rx[segment * 2];
    bool changed = false;

    if ((name_mask & (1u << segment)) && memcmp(dst, data, 2) != 0) {
        name_mask = 0;      /* the name has changed (or was damaged) */
    }
    memcpy(dst, data, 2);
    name_mask |= (uint8_t)(1u << segment);

    if (name_mask == NAME_ALL) {
        if (name_prev_valid && memcmp(name_rx, name_prev, RDS_NAME_LEN) == 0) {
            changed = publish(name, name_rx, RDS_NAME_LEN);
        }
        memcpy(name_prev, name_rx, RDS_NAME_LEN);
        name_prev_valid = true;
        name_mask = 0;
    }
    return changed;
}

static bool process_text(uint8_t segment, uint8_t ab, const uint8_t* data, uint8_t seg_len) {
    uint8_t* dst = &text_rx[segment * seg_len];
    bool repeated = (text_mask & (1u << segment)) != 0;

    /* A new message toggles the A/B flag, but not every station does it:
       different content in a known segment means a new message as well */
    if (ab != text_ab || seg_len != text_seg_len
            || (repeated && memcmp(dst, data, seg_len) != 0)) {
        text_mask = 0;
        repeated = false;
    }
    text_ab = ab;
    text_seg_len = seg_len;
    memcpy(dst, data, seg_len);
    text_mask |= (uint16_t)(1u << segment);

    /* Count the segments received without a gap from the beginning */
    uint8_t count = 0;
    while (count < TEXT_SEGMENTS && (text_mask & (1u << count))) { count++; }
    uint8_t len = (uint8_t)(count * seg_len);

    const uint8_t* end = memchr(text_rx, TEXT_END, len);
    bool complete = (end != NULL) || (count == TEXT_SEGMENTS);
    if (end != NULL) {
        len = (uint8_t)(end - text_rx);
    }
    else if (segment == 0 && repeated && text_last_segment != 0
            && (text_mask >> count) == 0) {
        /* Short message without the end marker: it has started again */
        complete = true;
    }
    text_last_segment = segment;

    return complete ? publish(text, text_rx, len) : false;
}

bool rds_process_group(const rds_group_t* group) {
    switch (group->type) {
        case 0:     /* 0A and 0B: name in block D */
        return process_name(group->segment & 0x03u, &group->data[2]);

        case 2:     /* 2A: text in blocks C and D, 2B: in block D */
        if (group->version == 0) {
            return process_text(group->segment & 0x0Fu, group->text_ab, group->data, 4);
        }
        return process_text(group->segment & 0x0Fu, group->text_ab, &group->data[2], 2);

        default:
        return false;
    }
}
