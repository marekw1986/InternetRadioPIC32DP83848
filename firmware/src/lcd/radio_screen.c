#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "definitions.h"
#include "hd44780.h"
#include "radio_screen.h"
#include "ui.h"
#include "../radio/rds.h"
#include "../radio/si4735.h"
#include "../radio/si4735_hal.h"
#include "../vs1053/mediainfo.h"
#include "../vs1053/vs1053.h"
#include "system/fs/sys_fs.h"

/* FM, in 10 kHz units (10000 = 100.00 MHz). The chip can't receive anything
   outside of 64..108 MHz in FM mode. */
#define RADIO_FM_TUNE_MIN      6400u
#define RADIO_FM_MIN_FREQ      8750u    /* broadcast band */
#define RADIO_FM_MAX_FREQ      10800u
#define RADIO_FM_STEP          10u      /* 100 kHz channel spacing */
/* AM, in kHz */
#define RADIO_LW_MIN_FREQ      153u
#define RADIO_LW_MAX_FREQ      279u
#define RADIO_MW_TUNE_MAX      1710u
#define RADIO_AM_TUNE_MAX      30000u
#define RADIO_SW_ANTENNA_MIN   1800u    /* wire antenna above, ferrite or loop below */
#define RADIO_SW_STEP          5u
#define RADIO_MW_MIN_FREQ      522u     /* 9 kHz channels (Europe, Africa, Asia) */
#define RADIO_MW_MAX_FREQ      1620u
#define RADIO_AM_STEP          9u
#define RADIO_AM_MAX_GAIN      36u      /* the driver's default */
/* Si4735 output at full scale; the listening level is set by the VS1053 */
#define RADIO_SI4735_VOLUME    63u
/* Whole-band seek takes a few seconds; give up after this */
#define RADIO_SEEK_TIMEOUT_MS  15000u
#define RADIO_AM_SEEK_TIMEOUT_MS 30000u /* tuning takes longer than in FM */
#define RADIO_SEEK_POLL_MS     50u
/* Signal quality refresh while listening */
#define RADIO_SIGNAL_POLL_MS   1000u
/* RSSI and SNR are 0..127; a short I2C read is padded with 0xFF */
#define RADIO_SIGNAL_MAX       127u
/* RDS delivers about 11 groups/s into a small FIFO in the chip */
#define RADIO_RDS_POLL_MS      200u
#define RADIO_RDS_MAX_GROUPS   25u      /* more means a failed read */
#define RADIO_SCROLL_STEP_MS   500u
#define RADIO_SCROLL_WAIT_MS   3000u    /* at both ends of the text */

#define RADIO_MAX_BAD_POLLS    10u      /* consecutive failed status reads */
/* 32.768 kHz crystal start-up after POWER_UP, before the first tune */
#define RADIO_XTAL_STARTUP_MS  500u
/* A tune completes in well under this */
#define RADIO_TUNE_TIMEOUT_MS  300u
/* Seek stops on a channel with at least this RSSI (dBuV) and SNR (dB).
   Chip defaults are 20 / 3; lowered a little for weak indoor reception. */
#define RADIO_SEEK_RSSI_MIN    15u
#define RADIO_SEEK_SNR_MIN     3u
#define RADIO_AM_SEEK_RSSI_MIN 25u      /* chip defaults */
#define RADIO_AM_SEEK_SNR_MIN  5u

/* SSB, frequencies in 10 Hz units */
#define RADIO_LSB_START_FREQ   710000u  /* the first time, when nothing was tuned yet */
#define RADIO_USB_START_FREQ   1420000u
#define RADIO_SSB_STEP         10u
#define RADIO_SSB_BANDWIDTH    2u       /* 3 kHz */
#define RADIO_PATCH_LINE       8u       /* the patch consists of 8 byte commands */
#define RADIO_PATCH_MAX_SIZE   32768

#define RADIO_ROW_FREQ         1
#define RADIO_ROW_SIGNAL       2        /* RadioText once received */
#define RADIO_ROW_VOLUME       3        /* its left part belongs to ui.c */
#define RADIO_COL_NAME         (LCD_COLS-RDS_NAME_LEN)
#define RADIO_COL_SIGNAL       11       /* short signal info, volume row */

typedef enum {RADIO_OFF, RADIO_SEEKING, RADIO_LISTENING} radio_state_t;

/* Range of a seek, it wraps around at the ends */
typedef struct {
    uint16_t min;
    uint16_t max;
    uint16_t step;
} radio_range_t;

static const radio_range_t radio_range_fm = {RADIO_FM_MIN_FREQ, RADIO_FM_MAX_FREQ, RADIO_FM_STEP};
static const radio_range_t radio_range_fm_wide = {RADIO_FM_TUNE_MIN, RADIO_FM_MAX_FREQ, RADIO_FM_STEP};
static const radio_range_t radio_range_lw = {RADIO_LW_MIN_FREQ, RADIO_LW_MAX_FREQ, RADIO_AM_STEP};
static const radio_range_t radio_range_mw = {RADIO_MW_MIN_FREQ, RADIO_MW_MAX_FREQ, RADIO_AM_STEP};
/* Short wave broadcast bands. A seek stays in one of them. The chip can't seek
   above 23 MHz. */
static const radio_range_t radio_ranges_sw[] = {
    { 2300,  2495, RADIO_SW_STEP}, { 3200,  3400, RADIO_SW_STEP}, { 3900,  4000, RADIO_SW_STEP},
    { 4750,  5060, RADIO_SW_STEP}, { 5900,  6200, RADIO_SW_STEP}, { 7200,  7450, RADIO_SW_STEP},
    { 9400,  9900, RADIO_SW_STEP}, {11600, 12100, RADIO_SW_STEP}, {13570, 13870, RADIO_SW_STEP},
    {15100, 15830, RADIO_SW_STEP}, {17480, 17900, RADIO_SW_STEP}, {18900, 19020, RADIO_SW_STEP},
    {21450, 21850, RADIO_SW_STEP}
};
#define RADIO_SW_RANGES        (sizeof(radio_ranges_sw)/sizeof(radio_ranges_sw[0]))

static radio_state_t radio_state = RADIO_OFF;
static radio_band_t radio_band = RADIO_BAND_FM;             /* mode of the chip when powered */
static const radio_range_t* radio_seek_range = NULL;        /* set in the chip */
static radio_am_mode_t radio_am_mode = RADIO_MODE_AM;       /* selected */
static bool radio_ssb_loaded = false;                       /* the chip runs with the SSB patch */
static int8_t radio_wire_antenna = -1;                      /* antenna matching set in the chip, -1: none */
static int16_t radio_offset = 0;                            /* Hz, added to radio_freq in SSB */
static uint32_t radio_ssb_freq = 0;                         /* last one, in 10 Hz units */
static bool radio_powered = false;
static bool radio_held = false;             /* the chip is used by a test */
static bool radio_held_redraw = false;
static bool radio_station_found = false;    /* any station since radio start */
static uint8_t radio_bad_polls = 0;
static uint32_t radio_seek_start_time;
static uint32_t radio_poll_timer;
static char radio_info[LCD_COLS+1];         /* frequency row */
static char radio_signal[LCD_COLS+1];       /* signal row */
static char radio_signal_short[8];          /* the same, next to RadioText */
static uint16_t radio_freq;
static uint32_t radio_rds_timer;
static uint32_t radio_scroll_timer;
static uint8_t radio_scroll_pos;

static bool radio_freq_in_band(radio_band_t band, uint16_t freq) {
    if (band == RADIO_BAND_AM) {
        return (freq >= RADIO_LW_MIN_FREQ) && (freq <= RADIO_AM_TUNE_MAX);
    }
    return (freq >= RADIO_FM_TUNE_MIN) && (freq <= RADIO_FM_MAX_FREQ);
}

static const radio_range_t* radio_get_range(uint16_t freq) {
    /* 0: reading the frequency has failed */
    if (radio_band == RADIO_BAND_AM) {
        if (freq != 0 && freq <= RADIO_LW_MAX_FREQ) { return &radio_range_lw; }
        if (freq <= RADIO_MW_TUNE_MAX) { return &radio_range_mw; }
        for (size_t i = 0; i < RADIO_SW_RANGES; i++) {
            if (freq <= radio_ranges_sw[i].max) { return &radio_ranges_sw[i]; }
        }
        return &radio_ranges_sw[RADIO_SW_RANGES - 1];
    }
    return (freq != 0 && freq < RADIO_FM_MIN_FREQ) ? &radio_range_fm_wide : &radio_range_fm;
}

static bool radio_is_ssb(void) {
    return radio_band == RADIO_BAND_AM && radio_am_mode != RADIO_MODE_AM;
}

static const char* radio_band_name(void) {
    if (radio_band == RADIO_BAND_FM) { return "FM"; }
    if (radio_am_mode == RADIO_MODE_AM) { return "AM"; }
    return (radio_am_mode == RADIO_MODE_LSB) ? "LSB" : "USB";
}

static void radio_format_freq(char* buf, size_t len, const char* prefix, uint16_t freq) {
    bool valid = radio_freq_in_band(radio_band, freq);
    if (radio_band == RADIO_BAND_AM) {
        if (valid && radio_is_ssb()) {
            uint32_t hz = freq * 1000u + (uint32_t)(int32_t)radio_offset;
            snprintf(buf, len, "%s%u.%02u kHz", prefix, (unsigned)(hz / 1000u), (unsigned)(hz % 1000u / 10u));
        }
        else if (valid) { snprintf(buf, len, "%s%u kHz", prefix, (unsigned)freq); }
        else { snprintf(buf, len, "%s--- kHz", prefix); }
    } else if (valid) {
        snprintf(buf, len, "%s%u.%u MHz", prefix,
                 (unsigned)(freq / 100u), (unsigned)((freq % 100u) / 10u));
    } else {
        snprintf(buf, len, "%s---.- MHz", prefix);
    }
}

/* Read the tuned frequency (CANCEL set: only call when no seek runs).
   Returns 0 if no complete reply arrived. */
static uint16_t radio_read_frequency(void) {
    for (int i = 0; i < 3; i++) {
        uint16_t freq = si4735_getFrequency();
        if (si4735_isStatusFresh() && radio_freq_in_band(radio_band, freq)) {
            return freq;
        }
        hal_delay_ms(RADIO_SEEK_POLL_MS);
    }
    return 0;
}

/*
 * Wait for the running tune to finish (STCINT), then acknowledge it so the
 * next seek does not see a stale "complete" flag. False on timeout.
 */
static bool radio_wait_tune_complete(void) {
    uint32_t start = hal_get_tick_ms();
    bool done = false;

    while (!done && (uint32_t)(hal_get_tick_ms() - start) < RADIO_TUNE_TIMEOUT_MS) {
        si4735_getStatus(0, 0);
        done = si4735_isStatusFresh() && si4735_getTuneCompleteTriggered();
        if (!done) {
            hal_delay_ms(10);
        }
    }
    si4735_getStatus(1, 0);             /* INTACK: clear STCINT */
    return done;
}

static void radio_draw_freq(void) {
    lcd_locate(RADIO_ROW_FREQ, 0);
    if (rds_get_name()[0] != '\0') {
        lcd_utf8str_padd_rest(radio_info, RADIO_COL_NAME, ' ');
        lcd_utf8str_padd_rest(rds_get_name(), RDS_NAME_LEN, ' ');
    } else {
        lcd_utf8str_padd_rest(radio_info, LCD_COLS, ' ');
    }
}

/* RadioText takes the signal row; the signal then moves to the volume row */
static void radio_draw_signal(void) {
    const char* text = rds_get_text();
    bool has_text = (text[0] != '\0');

    lcd_locate(RADIO_ROW_SIGNAL, 0);
    lcd_utf8str_padd_rest(has_text ? &text[radio_scroll_pos] : radio_signal, LCD_COLS, ' ');

    char buf[LCD_COLS-RADIO_COL_SIGNAL+1];
    snprintf(buf, sizeof(buf), "%9s", has_text ? radio_signal_short : "");
    lcd_locate(RADIO_ROW_VOLUME, RADIO_COL_SIGNAL);
    lcd_str(buf);
}

void radio_screen_draw(void) {
    radio_draw_freq();
    radio_draw_signal();
}

/* The web UI shows the title */
static void radio_update_title(void) {
    char title[31];
    const char* name = rds_get_name();

    if (name[0] != '\0') {
        snprintf(title, sizeof(title), "%s ", name);
    } else {
        snprintf(title, sizeof(title), "%s ", radio_band_name());
    }
    size_t len = strlen(title);
    radio_format_freq(&title[len], sizeof(title) - len, "", radio_freq);
    mediainfo_title_set(title);
}

static void radio_clear_reception(void) {
    rds_reset();
    radio_signal[0] = '\0';
    radio_signal_short[0] = '\0';
    radio_scroll_pos = 0;
}

/* The Si4735 stopped answering: power it up again on the next radio start */
static void radio_fail(void) {
    SYS_CONSOLE_PRINT("Radio: Si4735 not responding\r\n");
    radio_state = RADIO_OFF;
    radio_powered = false;
    snprintf(radio_info, sizeof(radio_info), "Si4735 error");
    radio_clear_reception();
    mediainfo_title_set(radio_info);
    radio_screen_draw();
}

/* Frequency in the units of the chip. False if tuning did not complete. */
static bool radio_tune(uint16_t freq) {
    if (radio_band == RADIO_BAND_AM) {
        /* 0: matched to a ferrite or loop antenna automatically, 1: the minimum,
           for a wire. Setting it tunes the chip to the old frequency. */
        int8_t wire = (freq > RADIO_SW_ANTENNA_MIN) ? 1 : 0;
        if (wire != radio_wire_antenna) {
            radio_wire_antenna = wire;
            si4735_setTuneFrequencyAntennaCapacitor((uint16_t)wire);
            radio_wait_tune_complete();
        }
    }
    si4735_setFrequency(freq);
    return radio_wait_tune_complete();
}

/*
 * Start ONE hardware seek with wrap-around. Its progress is followed by
 * radio_handle_seek(), so the UI stays responsive.
 */
static void radio_start_seek(uint8_t direction) {
    if (!si4735_waitToSend()) {         /* see radio_power_up() */
        radio_fail();
        return;
    }
    const radio_range_t* range = radio_get_range(radio_freq);

    if (range != radio_seek_range) {
        radio_seek_range = range;
        if (radio_band == RADIO_BAND_AM) {
            si4735_setSeekAmLimits(range->min, range->max);
            si4735_setSeekAmSpacing(range->step);
        } else {
            si4735_setSeekFmLimits(range->min, range->max);
        }
    }
    if (radio_band == RADIO_BAND_AM) {
        /* Any frequency can be tuned by hand, but a seek has to start on a channel */
        uint16_t freq = radio_freq;
        if (freq < range->min) { freq = range->min; }
        if (freq > range->max) { freq = range->max; }
        freq = range->min + (freq - range->min + range->step / 2u) / range->step * range->step;
        if (freq != radio_freq) { radio_tune(freq); }
    }
    si4735_seekStation(direction, 1);
    radio_state = RADIO_SEEKING;
    radio_bad_polls = 0;
    radio_seek_start_time = radio_poll_timer = hal_get_tick_ms();
    radio_clear_reception();
    radio_screen_draw();
}

static void radio_finish_seek(bool found) {
    si4735_getStatus(1, 0);             /* INTACK: clear STCINT */
    radio_freq = radio_read_frequency();
    if (radio_band == RADIO_BAND_FM) {
        si4735_rdsClearFifo();          /* groups of the previous station */
    }

    if (found) {
        radio_station_found = true;
    }
    if (radio_station_found) {
        /* After a failed seek the chip is still tuned to some frequency */
        const char* prefix = "";
        if (radio_is_ssb()) { prefix = (radio_am_mode == RADIO_MODE_LSB) ? "LSB " : "USB "; }
        radio_format_freq(radio_info, sizeof(radio_info), prefix, radio_freq);
        radio_update_title();
    } else {
        snprintf(radio_info, sizeof(radio_info), "%s: no station", radio_band_name());
        mediainfo_title_set(radio_info);
    }
    char freq_str[16];
    radio_format_freq(freq_str, sizeof(freq_str), "", radio_freq);
    SYS_CONSOLE_PRINT("Radio: %s, tuned to %s\r\n",
        found ? "station found" : "no station found", freq_str);

    radio_state = RADIO_LISTENING;
    radio_bad_polls = 0;
    /* Show the signal quality right away */
    radio_poll_timer = hal_get_tick_ms() - RADIO_SIGNAL_POLL_MS;
    radio_screen_draw();
}

/* The status is polled without CANCEL (si4735_getFrequency() would cancel
   the seek). Polls without a complete reply are skipped. */
static void radio_handle_seek(void) {
    uint32_t now = hal_get_tick_ms();

    if ((uint32_t)(now - radio_poll_timer) < RADIO_SEEK_POLL_MS) { return; }
    radio_poll_timer = now;

    si4735_getStatus(0, 0);
    if (!si4735_isStatusFresh()) {
        if (++radio_bad_polls >= RADIO_MAX_BAD_POLLS) { radio_fail(); }
        return;
    }
    radio_bad_polls = 0;

    if (si4735_getTuneCompleteTriggered()) {
        SYS_CONSOLE_PRINT("Radio: seek done after %u ms: VALID=%u BLTF=%u RSSI=%u SNR=%u\r\n",
            (unsigned)(now - radio_seek_start_time),
            (unsigned)si4735_getStatusValid(), (unsigned)si4735_getBandLimit(),
            (unsigned)si4735_getReceivedSignalStrengthIndicator(),
            (unsigned)si4735_getStatusSNR());
        radio_finish_seek(si4735_getStatusValid() && !si4735_getBandLimit());
        return;
    }
    if ((uint32_t)(now - radio_seek_start_time) >=
            (radio_band == RADIO_BAND_AM ? RADIO_AM_SEEK_TIMEOUT_MS : RADIO_SEEK_TIMEOUT_MS)) {
        SYS_CONSOLE_PRINT("Radio: seek timed out\r\n");
        si4735_getStatus(0, 1);         /* CANCEL the seek */
        radio_wait_tune_complete();
        radio_finish_seek(false);
        return;
    }

    radio_format_freq(radio_info, sizeof(radio_info),
                      radio_band == RADIO_BAND_AM ? "Seek AM " : "Seek FM ", si4735_getStatusFrequency());
    radio_screen_draw();
}

static void radio_handle_signal(void) {
    uint32_t now = hal_get_tick_ms();

    if ((uint32_t)(now - radio_poll_timer) < RADIO_SIGNAL_POLL_MS) { return; }
    radio_poll_timer = now;

    si4735_getCurrentReceivedSignalQuality(0);
    uint8_t rssi = si4735_getCurrentRSSI();
    uint8_t snr = si4735_getCurrentSNR();
    if (!si4735_isResponding() || rssi > RADIO_SIGNAL_MAX || snr > RADIO_SIGNAL_MAX) {
        if (++radio_bad_polls >= RADIO_MAX_BAD_POLLS) { radio_fail(); }
        return;
    }
    radio_bad_polls = 0;

    /* Exactly LCD_COLS characters; [S] = stereo pilot detected */
    snprintf(radio_signal, sizeof(radio_signal), "RSSI:%-3u SNR:%-3u %s",
             (unsigned)rssi, (unsigned)snr,
             (radio_band == RADIO_BAND_FM && si4735_getCurrentPilot()) ? "[S]" : "   ");
    snprintf(radio_signal_short, sizeof(radio_signal_short), "%u/%u",
             (unsigned)rssi, (unsigned)snr);
    radio_draw_signal();
}

/* Empty the RDS FIFO of the chip into the decoder */
static void radio_handle_rds(void) {
    uint32_t now = hal_get_tick_ms();

    /* Without this check a silent chip would block the UI on every poll */
    if (radio_band != RADIO_BAND_FM || !radio_station_found || radio_bad_polls != 0) { return; }
    if ((uint32_t)(now - radio_rds_timer) < RADIO_RDS_POLL_MS) { return; }
    radio_rds_timer = now;

    char old_text[RDS_TEXT_LEN+1];
    strcpy(old_text, rds_get_text());
    bool changed = false;

    for (uint8_t i = 0; i < RADIO_RDS_MAX_GROUPS; i++) {
        si4735_getRdsStatus(0, 0, 0);
        uint8_t used = si4735_getNumRdsFifoUsed();
        if (!si4735_isResponding() || used == 0 || used > RADIO_RDS_MAX_GROUPS) { break; }

        rds_group_t group;
        group.type = si4735_getRdsGroupType();
        group.version = si4735_getRdsVersionCode();
        group.text_ab = si4735_getRdsFlagAB();
        group.segment = si4735_getRdsTextSegmentAddress();
        si4735_getNext4Block((char*)group.data);
        if (rds_process_group(&group)) { changed = true; }
        if (used == 1) { break; }       /* that was the last one */
    }
    if (!changed) { return; }

    if (strcmp(old_text, rds_get_text()) != 0) {
        radio_scroll_pos = 0;
        radio_scroll_timer = now;
    }
    radio_update_title();
    radio_screen_draw();
}

static void radio_handle_scroll(void) {
    uint32_t now = hal_get_tick_ms();
    size_t len = strlen(rds_get_text());

    if (len <= LCD_COLS) { return; }
    uint8_t last_pos = (uint8_t)(len - LCD_COLS);
    bool at_end = (radio_scroll_pos == 0 || radio_scroll_pos >= last_pos);
    if ((uint32_t)(now - radio_scroll_timer) < (at_end ? RADIO_SCROLL_WAIT_MS : RADIO_SCROLL_STEP_MS)) {
        return;
    }
    radio_scroll_timer = now;
    radio_scroll_pos = (radio_scroll_pos >= last_pos) ? 0 : radio_scroll_pos + 1;
    radio_draw_signal();
}

void radio_screen_handle(void) {
    /* A stream or file was started (e.g. from the web UI) */
    if (!VS1053_isLineInActive()) {
        ui_switch_state(UI_HANDLE_PLAY_SCREEN);
        return;
    }
    switch (radio_state) {
        case RADIO_SEEKING:
        radio_handle_seek();
        break;

        case RADIO_LISTENING:
        radio_handle_signal();
        /* The signal check may have found the chip dead */
        if (radio_state == RADIO_LISTENING) {
            radio_handle_rds();
            radio_handle_scroll();
        }
        break;

        case RADIO_OFF:
        default:
        if (radio_held && radio_held_redraw) {
            radio_held_redraw = false;
            radio_screen_draw();
        }
        break;
    }
}

static void radio_seek_or_step(bool up);

void radio_screen_seek_next(void) {
    if (radio_state == RADIO_LISTENING) { radio_seek_or_step(true); }
}

void radio_screen_seek_prev(void) {
    if (radio_state == RADIO_LISTENING) { radio_seek_or_step(false); }
}

/* A tune is not accepted reliably while a seek is running */
static void radio_cancel_seek(void) {
    if (radio_state == RADIO_SEEKING) {
        si4735_getStatus(0, 1);
        radio_wait_tune_complete();
    }
}

static void radio_setup_fm(void) {
    si4735_setFM(RADIO_FM_TUNE_MIN, RADIO_FM_MAX_FREQ,
                 RADIO_FM_MIN_FREQ, RADIO_FM_STEP);
    si4735_setSeekFmSpacing(RADIO_FM_STEP);
    si4735_setSeekFmRssiThreshold(RADIO_SEEK_RSSI_MIN);
    si4735_setSeekFmSNRThreshold(RADIO_SEEK_SNR_MIN);
    /* RDS on; drop groups with more than 1-2 corrected errors in B..D */
    si4735_setFifoCount(1);
    si4735_setRdsConfig(1, 2, 1, 1, 1);
}

static void radio_setup_am(void) {
    si4735_setAM(RADIO_LW_MIN_FREQ, RADIO_AM_TUNE_MAX,
                 RADIO_MW_MIN_FREQ, RADIO_AM_STEP);
    si4735_setAvcAmMaxGain(RADIO_AM_MAX_GAIN);
    si4735_setTuneFrequencyFast(0);     /* a fast tune doesn't measure the signal */
    si4735_setSeekAmRssiThreshold(RADIO_AM_SEEK_RSSI_MIN);
    si4735_setSeekAmSNRThreshold(RADIO_AM_SEEK_SNR_MIN);
}

/* Read the patch file. Without download only check it, so a wrong file doesn't
   stop the radio that is playing. */
static bool radio_read_patch(bool download) {
    uint8_t data[16 * RADIO_PATCH_LINE];
    int32_t total = 0;
    bool ok = false;

    SYS_FS_HANDLE file = SYS_FS_FileOpen(SSB_PATCH_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) {
        SYS_CONSOLE_PRINT("Radio: no SSB patch, can't open %s\r\n", SSB_PATCH_PATH);
        return false;
    }
    while (true) {
        size_t len = SYS_FS_FileRead(file, data, sizeof(data));
        if (len == 0) {
            ok = (total > 0);
            break;
        }
        if (len > sizeof(data) || len % RADIO_PATCH_LINE != 0) { break; }   /* error or wrong length */
        total += len;
        if (total > RADIO_PATCH_MAX_SIZE) { break; }

        size_t line = 0;
        while (line < len && (data[line] == 0x15 || data[line] == 0x16)) { line += RADIO_PATCH_LINE; }
        if (line < len) { break; }
        if (download && !si4735_downloadPatch(data, (uint16_t)len)) { break; }
        WDT_Clear();
    }
    SYS_FS_FileClose(file);
    if (!ok) { SYS_CONSOLE_PRINT("Radio: SSB patch is damaged or can't be loaded\r\n"); }
    return ok;
}

/* The order is the same as in the original library. The patch is lost when the
   chip is powered down. */
static bool radio_setup_ssb(void) {
    si4735_queryLibraryId();
    si4735_patchPowerUp();
    WDT_Clear();
    hal_delay_ms(50);
    if (!radio_read_patch(true)) { return false; }

    si4735_setSSB(RADIO_LW_MIN_FREQ, RADIO_AM_TUNE_MAX, RADIO_LSB_START_FREQ / 100u, 1,
                  radio_am_mode == RADIO_MODE_LSB ? LSB_MODE : USB_MODE);
    WDT_Clear();
    /* After setSSB(), because the driver ignores it if FM was used before.
       Low pass filter, AVC on, no soft mute by RSSI, AFC off. */
    si4735_setSSBConfig(RADIO_SSB_BANDWIDTH, 1, 0, 1, 0, 1);
    hal_delay_ms(25);
    si4735_setAvcAmMaxGain(RADIO_AM_MAX_GAIN);
    si4735_setSsbSoftMuteMaxAttenuation(0);
    si4735_getFirmware();
    SYS_CONSOLE_PRINT("Radio: SSB patch loaded, id %02X%02X\r\n",
        (unsigned)si4735_getFirmwarePATCHH(), (unsigned)si4735_getFirmwarePATCHL());
    return si4735_isResponding();
}

/* Set up the chip for the band. It has to be powered up again to change it. */
static void radio_power_up(radio_band_t band) {
    bool first_time = !radio_powered;

    radio_state = RADIO_OFF;            /* a seek ends together with the old mode */
    radio_band = band;
    radio_seek_range = NULL;
    radio_wire_antenna = -1;
    radio_ssb_loaded = false;
    radio_offset = 0;
    /* The driver default (10 ms) is too short for the crystal; this
       applies to all power-ups below (setup and setFM/setAM/setSSB). */
    si4735_setMaxDelayPowerUp(RADIO_XTAL_STARTUP_MS);
    if (first_time) {
        si4735_setup(0, (band == RADIO_BAND_AM) ? POWER_UP_AM : POWER_UP_FM);
        WDT_Clear();
        si4735_getFirmware();
        SYS_CONSOLE_PRINT("Radio: GET_REV PN=0x%02X FW %c.%c rev %c\r\n",
            (unsigned)si4735_getFirmwarePN(),
            si4735_getFirmwareFWMAJOR(), si4735_getFirmwareFWMINOR(),
            si4735_getFirmwareCHIPREV());
    }
    /* Every command to a dead chip takes a timeout, all of them together would
       be too long for the watchdog */
    radio_powered = !first_time || si4735_isResponding();
    if (!radio_powered) { return; }

    if (radio_is_ssb()) {
        radio_ssb_loaded = radio_setup_ssb();
        if (!radio_ssb_loaded) {
            /* The chip is in an unknown state: reset it and go back to AM */
            radio_am_mode = RADIO_MODE_AM;
            si4735_setup(0, POWER_UP_AM);
            WDT_Clear();
            radio_powered = si4735_isResponding();
            if (!radio_powered) { return; }
        }
    }
    if (band == RADIO_BAND_FM) { radio_setup_fm(); }
    else if (!radio_ssb_loaded) { radio_setup_am(); }
    si4735_setVolume(RADIO_SI4735_VOLUME);
    WDT_Clear();

    radio_powered = si4735_isResponding();
}

/* Power up, enter radio mode and show the screen. False if the chip is dead. */
static bool radio_prepare(radio_band_t band) {
    /* It may have stopped answering when it was not used: start from scratch */
    if (radio_powered && !si4735_waitToSend()) { radio_powered = false; }
    radio_held = false;
    if (!radio_powered || radio_band != band ||
        (band == RADIO_BAND_AM && radio_ssb_loaded != (radio_am_mode != RADIO_MODE_AM))) {
        radio_power_up(band);
    }

    /* Not needed when only the band is changed */
    if (!VS1053_isLineInActive()) { VS1053_startLineInPassthrough(); }
    radio_station_found = false;
    if (radio_is_ssb()) { snprintf(radio_info, sizeof(radio_info), "%s", radio_band_name()); }
    else { radio_format_freq(radio_info, sizeof(radio_info), band == RADIO_BAND_AM ? "Seek AM " : "Seek FM ", 0); }
    radio_clear_reception();
    ui_switch_state(UI_HANDLE_RADIO_SCREEN);

    if (!radio_powered) {
        radio_fail();
        return false;
    }

    radio_cancel_seek();                /* the radio was left during a seek */
    return true;
}

/* In 10 Hz units, 0 if reading it has failed */
static uint32_t radio_get_am_freq(void) {
    if (radio_freq == 0) { return 0; }
    return radio_freq * 100u + (radio_is_ssb() ? radio_offset / 10 : 0);
}

/* The radio must be on. FM in 10 kHz units, AM in 10 Hz units, already checked. */
static void radio_tune_manually(uint32_t freq) {
    if (!si4735_waitToSend()) {         /* see radio_power_up() */
        radio_fail();
        return;
    }
    if (radio_band == RADIO_BAND_AM) {
        uint32_t khz = (freq + 50u) / 100u;
        radio_offset = 0;
        if (radio_is_ssb()) {
            /* The chip tunes to whole kHz, the rest is up to its beat oscillator,
               which works in the opposite direction */
            radio_ssb_freq = freq;
            radio_offset = (int16_t)(((int32_t)freq - (int32_t)(khz * 100u)) * 10);
            si4735_setSSBSideband(radio_am_mode == RADIO_MODE_LSB ? LSB_MODE : USB_MODE);
            si4735_setSSBBfo(-radio_offset);
        }
        freq = khz;
    }
    if (!radio_tune((uint16_t)freq)) {
        SYS_CONSOLE_PRINT("Radio: tune did not complete\r\n");
    }
    radio_clear_reception();
    /* The user has chosen this frequency, whatever the reception is */
    radio_finish_seek(true);
}

static void radio_seek_or_step(bool up) {
    if (!radio_is_ssb()) {
        radio_start_seek(up ? SEEK_UP : SEEK_DOWN);
        return;
    }
    uint32_t freq = radio_ssb_freq + (up ? RADIO_SSB_STEP : -RADIO_SSB_STEP);
    if (freq >= RADIO_LW_MIN_FREQ * 100u && freq <= RADIO_AM_TUNE_MAX * 100u) { radio_tune_manually(freq); }
}

/* Power up the Si4735 (first time and after changing the band), route its
   output (VS1053 LINE1/LINE2) to the headphones/line out and seek to the first
   station. Leaving radio mode happens inside the VS1053 driver as soon as a
   stream or file is started. */
void radio_screen_start_band(radio_band_t band) {
    if (!radio_prepare(band)) { return; }

    /* No seek in SSB. If the patch couldn't be loaded, the mode is AM now. */
    if (radio_is_ssb()) {
        uint32_t freq = radio_ssb_freq;
        if (freq == 0) { freq = (radio_am_mode == RADIO_MODE_LSB) ? RADIO_LSB_START_FREQ : RADIO_USB_START_FREQ; }
        radio_tune_manually(freq);
        return;
    }

    /* Tune to the top of the band, so the seek up wraps to its beginning */
    radio_freq = (band == RADIO_BAND_AM) ? RADIO_MW_MAX_FREQ : RADIO_FM_MAX_FREQ;
    if (!radio_tune(radio_freq)) {
        SYS_CONSOLE_PRINT("Radio: tune to band top did not complete\r\n");
    }
    radio_start_seek(SEEK_UP);
}

void radio_screen_start(void) {
    radio_screen_start_band(RADIO_BAND_FM);
}

void radio_screen_remote_seek(radio_band_t band, bool up) {
    if (!VS1053_isLineInActive() || radio_state == RADIO_OFF) {
        radio_screen_start_band(band);
    } else if (radio_state == RADIO_LISTENING) {
        /* A menu may be open; the screen also has to be shown for the seek to be followed */
        ui_switch_state(UI_HANDLE_RADIO_SCREEN);
        radio_seek_or_step(up);
    }
}

bool radio_screen_remote_tune(radio_band_t band, uint32_t freq) {
    if (band == RADIO_BAND_FM) {
        freq = (freq + RADIO_FM_STEP / 2u) / RADIO_FM_STEP * RADIO_FM_STEP;
        if (freq > UINT16_MAX || !radio_freq_in_band(band, (uint16_t)freq)) { return false; }
    } else if (freq < RADIO_LW_MIN_FREQ * 100u || freq > RADIO_AM_TUNE_MAX * 100u) {
        return false;
    }

    if (!radio_screen_is_on(band) ||
        (band == RADIO_BAND_AM && radio_ssb_loaded != (radio_am_mode != RADIO_MODE_AM))) {
        if (!radio_prepare(band)) { return true; }
    } else {
        ui_switch_state(UI_HANDLE_RADIO_SCREEN);
        if (si4735_waitToSend()) { radio_cancel_seek(); }
    }
    radio_tune_manually(freq);
    return true;
}

bool radio_screen_set_am_mode(radio_am_mode_t mode) {
    if (mode == radio_am_mode) { return true; }
    /* Loading may still fail, the radio goes back to AM then */
    if (mode != RADIO_MODE_AM && !radio_ssb_loaded && !radio_read_patch(false)) { return false; }

    if (!radio_screen_is_on(RADIO_BAND_AM)) {
        radio_am_mode = mode;
        return true;
    }
    uint32_t freq = radio_get_am_freq();    /* depends on the mode */
    radio_am_mode = mode;
    if (freq != 0) { radio_screen_remote_tune(RADIO_BAND_AM, freq); }
    else { radio_screen_start_band(RADIO_BAND_AM); }
    return true;
}

radio_am_mode_t radio_screen_get_am_mode(void) {
    return radio_am_mode;
}

uint32_t radio_screen_get_frequency(void) {
    if (!VS1053_isLineInActive() || radio_state == RADIO_OFF || !radio_station_found) { return 0; }
    return (radio_band == RADIO_BAND_AM) ? radio_get_am_freq() : radio_freq;
}

void radio_screen_hold(const char* info, const char* signal) {
    if (!radio_held) {
        radio_held = true;
        radio_state = RADIO_OFF;
        radio_band = RADIO_BAND_AM;
        radio_powered = false;          /* set up from scratch on the next start */
        radio_station_found = false;
        radio_clear_reception();
        ui_switch_state(UI_HANDLE_RADIO_SCREEN);
    }
    snprintf(radio_info, sizeof(radio_info), "%s", info);
    snprintf(radio_signal, sizeof(radio_signal), "%s", signal);
    mediainfo_title_set(radio_info);
    radio_held_redraw = true;
}

bool radio_screen_is_held(void) {
    return radio_held && VS1053_isLineInActive();
}

bool radio_screen_is_seeking(void) {
    return VS1053_isLineInActive() && radio_state == RADIO_SEEKING;
}

radio_band_t radio_screen_get_band(void) {
    return radio_band;
}

bool radio_screen_is_on(radio_band_t band) {
    return VS1053_isLineInActive() && radio_state != RADIO_OFF && radio_band == band;
}
