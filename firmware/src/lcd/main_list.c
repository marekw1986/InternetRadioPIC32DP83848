#include <stddef.h>
#include <stdbool.h>
#include "definitions.h"
#include "string.h"
#include "hd44780.h"
#include "main_list.h"
#include "dir_list.h"
#include "ui.h"
#include "scrollable_list.h"
#include "../vs1053/vs1053.h"
#include "../radio/si4735.h"
#include "../radio/si4735_hal.h"
#include "../vs1053/mediainfo.h"
#include <stdio.h>

/* FM band, in 10 kHz units (10000 = 100.00 MHz) */
#define RADIO_FM_MIN_FREQ      8750u
#define RADIO_FM_MAX_FREQ      10800u
#define RADIO_FM_STEP          10u      /* 100 kHz channel spacing */
/* Si4735 output at full scale; the listening level is set by the VS1053 */
#define RADIO_SI4735_VOLUME    63u
/* Whole-band seek takes a few seconds; give up after this */
#define RADIO_SEEK_TIMEOUT_MS  15000u
#define RADIO_SEEK_POLL_MS     50u

static bool radio_powered = false;
static char radio_info[24];     /* kept alive: the LCD may scroll from it */

#define RADIO_MAX_BAD_POLLS    10u      /* consecutive failed status reads */
/* 32.768 kHz crystal start-up after POWER_UP, before the first tune */
#define RADIO_XTAL_STARTUP_MS  500u
/* A tune completes in well under this */
#define RADIO_TUNE_TIMEOUT_MS  300u
/* Seek stops on a channel with at least this RSSI (dBuV) and SNR (dB).
   Chip defaults are 20 / 3; lowered a little for weak indoor reception. */
#define RADIO_SEEK_RSSI_MIN    15u
#define RADIO_SEEK_SNR_MIN     3u

static bool radio_freq_in_band(uint16_t freq) {
    return (freq >= RADIO_FM_MIN_FREQ) && (freq <= RADIO_FM_MAX_FREQ);
}

static void radio_format_freq(char* buf, size_t len, const char* prefix, uint16_t freq) {
    if (radio_freq_in_band(freq)) {
        snprintf(buf, len, "%sFM %u.%u MHz", prefix,
                 (unsigned)(freq / 100u), (unsigned)((freq % 100u) / 10u));
    } else {
        snprintf(buf, len, "%sFM ---.- MHz", prefix);
    }
}

/* Read the tuned frequency (CANCEL set: only call when no seek runs).
   Returns 0 if no complete reply arrived. */
static uint16_t radio_read_frequency(void) {
    for (int i = 0; i < 3; i++) {
        uint16_t freq = si4735_getFrequency();
        if (si4735_isStatusFresh() && radio_freq_in_band(freq)) {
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

/*
 * Seek to the first station of the band. Tunes to the top of the band and
 * starts ONE hardware seek up with wrap-around, so the chip continues from
 * 87.5 MHz. The status is polled without CANCEL (si4735_getFrequency()
 * would cancel the seek). Polls without a complete reply are skipped.
 * Returns the station frequency, or 0 if none was found.
 */
static uint16_t radio_seek_first_station(void) {
    uint32_t start = hal_get_tick_ms();
    uint8_t bad_polls = 0;
    bool done = false;
    bool valid = false;
    uint8_t rssi = 0, snr = 0;

    si4735_setFrequency(RADIO_FM_MAX_FREQ);
    if (!radio_wait_tune_complete()) {
        SYS_CONSOLE_PRINT("Radio: tune to band top did not complete\r\n");
    }
    si4735_seekStation(SEEK_UP, 1);

    while (!done) {
        hal_delay_ms(RADIO_SEEK_POLL_MS);
        si4735_getStatus(0, 0);
        if (!si4735_isStatusFresh()) {
            if (++bad_polls >= RADIO_MAX_BAD_POLLS) {
                SYS_CONSOLE_PRINT("Radio: no valid status from Si4735, seek aborted\r\n");
                si4735_getStatus(0, 1);     /* try to CANCEL the seek */
                return 0;
            }
            continue;
        }
        bad_polls = 0;
        done = si4735_getTuneCompleteTriggered();
        if (done) {
            valid = si4735_getStatusValid() && !si4735_getBandLimit();
            rssi = si4735_getReceivedSignalStrengthIndicator();
            snr = si4735_getStatusSNR();
            SYS_CONSOLE_PRINT("Radio: seek done after %u ms: VALID=%u BLTF=%u RSSI=%u SNR=%u\r\n",
                (unsigned)(hal_get_tick_ms() - start),
                (unsigned)si4735_getStatusValid(), (unsigned)si4735_getBandLimit(),
                (unsigned)rssi, (unsigned)snr);
        }
        radio_format_freq(radio_info, sizeof(radio_info), "Seek ", si4735_getStatusFrequency());
        ui_update_content_info(radio_info);

        if (!done && (uint32_t)(hal_get_tick_ms() - start) >= RADIO_SEEK_TIMEOUT_MS) {
            si4735_getStatus(0, 1);     /* CANCEL the seek */
            SYS_CONSOLE_PRINT("Radio: seek timed out\r\n");
            break;
        }
    }

    si4735_getStatus(1, 0);             /* INTACK: clear STCINT */
    uint16_t freq = radio_read_frequency();

    if (valid && freq != 0) {
        SYS_CONSOLE_PRINT("Radio: station at %u.%u MHz (RSSI %u dBuV, SNR %u dB)\r\n",
            (unsigned)(freq / 100u), (unsigned)((freq % 100u) / 10u),
            (unsigned)rssi, (unsigned)snr);
        return freq;
    }
    if (freq != 0) {
        SYS_CONSOLE_PRINT("Radio: no station found, staying at %u.%u MHz\r\n",
            (unsigned)(freq / 100u), (unsigned)((freq % 100u) / 10u));
    } else {
        SYS_CONSOLE_PRINT("Radio: no station found, frequency unknown\r\n");
    }
    return 0;
}

/* Power up the Si4735 (first time only), route its output (VS1053 LINE1/
   LINE2) to the headphones/line out and seek to the first station.
   Leaving radio mode happens inside the VS1053 driver as soon as a stream
   or file is started. */
static void radio_start(void) {
    if (!radio_powered) {
        /* The driver default (10 ms) is too short for the crystal; this
           applies to both power-ups below (setup and setFM). */
        si4735_setMaxDelayPowerUp(RADIO_XTAL_STARTUP_MS);
        si4735_setup(0, POWER_UP_FM);
        si4735_setFM(RADIO_FM_MIN_FREQ, RADIO_FM_MAX_FREQ,
                     RADIO_FM_MIN_FREQ, RADIO_FM_STEP);
        si4735_setSeekFmLimits(RADIO_FM_MIN_FREQ, RADIO_FM_MAX_FREQ);
        si4735_setSeekFmSpacing(RADIO_FM_STEP);
        si4735_setSeekFmRssiThreshold(RADIO_SEEK_RSSI_MIN);
        si4735_setSeekFmSNRThreshold(RADIO_SEEK_SNR_MIN);
        si4735_setVolume(RADIO_SI4735_VOLUME);
        radio_powered = si4735_isResponding();
        if (!radio_powered) {
            SYS_CONSOLE_PRINT("Radio: Si4735 not responding\r\n");
        } else {
            si4735_getFirmware();
            SYS_CONSOLE_PRINT("Radio: GET_REV PN=0x%02X FW %c.%c rev %c\r\n",
                (unsigned)si4735_getFirmwarePN(),
                si4735_getFirmwareFWMAJOR(), si4735_getFirmwareFWMINOR(),
                si4735_getFirmwareCHIPREV());
        }
    }

    VS1053_startLineInPassthrough();
    ui_switch_state(UI_HANDLE_PLAY_SCREEN);

    if (!radio_powered) {
        ui_update_content_info("Si4735 error");
        return;
    }

    uint16_t freq = radio_seek_first_station();
    if (freq != 0) {
        radio_format_freq(radio_info, sizeof(radio_info), "", freq);
    } else {
        snprintf(radio_info, sizeof(radio_info), "FM: no station");
    }
    /* Keep it as the "title" so the play screen shows it after redraws */
    mediainfo_title_set(radio_info);
    ui_update_content_info(mediainfo_title_get());
}
#include "common.h"

char* main_list_get_content(uint16_t number, char* working_buffer, size_t working_buffer_len, char* name, size_t name_len) {
	switch(number) {
		case 1:
		strncpy(name, "USB", name_len);
		break;
		
		case 2:
		strncpy(name, "SD", name_len);
		break;
		
		case 3:
		strncpy(name, "Streams", name_len);
		break;
		
		case 4:
		strncpy(name, "Radio", name_len);
		break;
		
		default:
		strncpy(name, "", name_len);
		break;
	}
	return name;
}

uint16_t main_list_get_max_id(void) {
	return 4;
}

void main_list_draw_menu_page(uint16_t id) {
    lcd_locate(0, 0);
    lcd_utf8str_padd_rest(" USB", LCD_COLS, ' ');
    lcd_locate(1, 0);
    lcd_utf8str_padd_rest(" SD", LCD_COLS, ' ');
    lcd_locate(2, 0);
    lcd_utf8str_padd_rest(" Streams", LCD_COLS, ' ');
    lcd_locate(3, 0);
    lcd_utf8str_padd_rest(" Radio", LCD_COLS, ' ');
}

void main_list_perform_action(void) {
	switch (scrollable_list_get_selected_item_id()) {
		case 1:
        scrollable_list_set_selected_item_id(1);
        dir_list_set_path("/mnt/myDrive1/music");
		ui_switch_state(UI_HANDLE_DIR_LIST);
		break;
		
		case 2:
        scrollable_list_set_selected_item_id(1);
        dir_list_set_path("/mnt/myDrive0");
		ui_switch_state(UI_HANDLE_DIR_LIST);
		break;
		
		case 3:
		ui_switch_state(UI_HANDLE_STREAM_LIST);
		break;
		
		case 4:
        radio_start();
		break;
		
		default:
		break;
	}
}

void main_list_perform_back(void) {
    ui_switch_state(UI_HANDLE_PLAY_SCREEN);
}