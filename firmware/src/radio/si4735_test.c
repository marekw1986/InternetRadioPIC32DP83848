/**
 * @file si4735_test.c
 * @brief SI4735 communication self-test
 *
 * @details Call si4735_comms_test() once during your board init, after
 * the I2C peripheral is up but before normal radio operation. It prints
 * a clear pass/fail result plus the chip's identity bytes so you know
 * exactly what you're talking to.
 *
 * Output goes to whatever SYS_CONSOLE_PRINT() is routed to in your project
 * (UART, USB CDC, SYS_CONSOLE — doesn't matter, just needs SYS_CONSOLE_PRINT).
 *
 * Usage:
 *   #include "si4735_test.h"
 *
 *   // in your SYS_Initialize() or APP_Initialize(), after I2C is up:
 *   if (!si4735_comms_test()) {
 *       // halt, log error, light an LED — whatever suits your app
 *       while (1) {}
 *   }
 */

#include <stdio.h>
#include "si4735_test.h"
#include "si4735.h"
#include "si4735_hal.h"
#include "system/debug/sys_debug.h"
#include "app.h"
#include <stdlib.h>
#include "definitions.h"
#include "../common.h"
#include "../lcd/radio_screen.h"
#include "../vs1053/vs1053.h"

/* 1: scan once after start-up, for boards with no serial input connected */
#define AM_TEST_SCAN_AT_START   0

/* Known SI47XX part-number bytes returned in the GET_REV response.
 * The chip returns the last two decimal digits of the part number, e.g.
 * SI4735 -> 0x35, SI4732 -> 0x32, SI4734 -> 0x34.
 * Add more here if you have a different family member. */
#define SI4735_PN  0x35
#define SI4732_PN  0x32
#define SI4734_PN  0x34
#define SI4737_PN  0x37

/* -------------------------------------------------------------------------
 * Internal helpers
 * ------------------------------------------------------------------------- */

/**
 * @brief Check that a byte looks like a printable ASCII revision character.
 * @details The SI47XX returns firmware/component revisions as ASCII letters
 *          or digits. 0x00 and 0xFF both indicate a comms failure.
 */
static bool _is_valid_revision_char(uint8_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

/**
 * @brief Probe the I2C bus for the SI4735 address without touching the chip.
 * @details Sends just an address byte and checks for ACK. Does not send any
 *          command bytes, so it's safe to call before power-up.
 * @return true if the device acknowledged its address.
 */
static bool _probe_i2c_address(uint8_t address)
{
    hal_i2c_begin_transmission(address);
    return (hal_i2c_end_transmission() == 0);
}

/* -------------------------------------------------------------------------
 * Public test function
 * ------------------------------------------------------------------------- */

bool si4735_comms_test(void)
{
    uint8_t pn;
    uint8_t fw_major, fw_minor;
    uint8_t cmp_major, cmp_minor;
    uint8_t chip_rev;
    bool addr_low, addr_high;
    bool pn_ok, rev_ok;
    const char *chip_name;

    SYS_CONSOLE_PRINT("\r\n--- SI4735 communication test ---\r\n");

    /* ------------------------------------------------------------------
     * Step 1: Hardware reset (RF8), then I2C address probe
     * (does anything respond at all?). The chip does not ACK while RST
     * is low, so reset it first to release it.
     * ------------------------------------------------------------------ */
    SYS_CONSOLE_PRINT("Pulsing RST (RF8)...\r\n");
    si4735_reset();

    addr_low  = _probe_i2c_address(SI473X_ADDR_SEN_LOW);   /* 0x11 */
    addr_high = _probe_i2c_address(SI473X_ADDR_SEN_HIGH);  /* 0x63 */

    SYS_CONSOLE_PRINT("I2C probe 0x%02X (SEN=LOW):  %s\r\n",
           SI473X_ADDR_SEN_LOW,  addr_low  ? "ACK  <--" : "no response");
    SYS_CONSOLE_PRINT("I2C probe 0x%02X (SEN=HIGH): %s\r\n",
           SI473X_ADDR_SEN_HIGH, addr_high ? "ACK  <--" : "no response");

    if (!addr_low && !addr_high) {
        SYS_CONSOLE_PRINT("FAIL: no device responded on I2C. Check:\r\n");
        SYS_CONSOLE_PRINT("  - SDA/SCL wiring and pull-ups\r\n");
        SYS_CONSOLE_PRINT("  - SI4735 VDD and GND\r\n");
        SYS_CONSOLE_PRINT("  - RST line (RF8, pin 53) goes high after reset\r\n");
        SYS_CONSOLE_PRINT("  - I2C1 peripheral enabled and configured\r\n");
        return false;
    }

    /* Use whichever address responded (prefer LOW if both, which is unusual) */
    si4735_setDeviceI2CAddress(addr_low ? 0 : 1);
    SYS_CONSOLE_PRINT("Using address 0x%02X\r\n",
           addr_low ? SI473X_ADDR_SEN_LOW : SI473X_ADDR_SEN_HIGH);

    /* ------------------------------------------------------------------
     * Step 2: Power up the chip and read firmware info (GET_REV)
     *
     * We do a minimal power-up sequence just enough to make GET_REV work.
     * This is non-destructive — si4735_setup() will power up again
     * properly when your application calls it.
     * ------------------------------------------------------------------ */
    SYS_CONSOLE_PRINT("Sending POWER_UP (FM, analog audio)...\r\n");
    si4735_setPowerUp(0,                    /* CTSIEN: no interrupt */
                      0,                    /* GPO2OEN: disabled    */
                      0,                    /* PATCH: normal boot   */
                      XOSCEN_CRYSTAL,       /* use crystal          */
                      POWER_UP_FM,          /* FM mode              */
                      SI473X_ANALOG_AUDIO); /* analog audio output  */
    si4735_radioPowerUp();

    SYS_CONSOLE_PRINT("Reading firmware info (GET_REV)...\r\n");
    si4735_getFirmware();

    /* ------------------------------------------------------------------
     * Step 3: Validate the response
     * ------------------------------------------------------------------ */
    pn        = si4735_getFirmwarePN();
    fw_major  = si4735_getFirmwareFWMAJOR();
    fw_minor  = si4735_getFirmwareFWMINOR();
    cmp_major = si4735_getFirmwareCMPMAJOR();
    cmp_minor = si4735_getFirmwareCMPMINOR();
    chip_rev  = si4735_getFirmwareCHIPREV();

    /* All-0xFF means the bus returned nothing (floating / no ACK on read) */
    if (pn == 0xFF && fw_major == 0xFF && fw_minor == 0xFF) {
        SYS_CONSOLE_PRINT("FAIL: GET_REV returned all 0xFF — bus not driving data.\r\n");
        SYS_CONSOLE_PRINT("  Check SDA pull-up and that the chip is powered.\r\n");
        return false;
    }

    /* All-0x00 means we're reading back our own TX (SDA shorted to SCL?) */
    if (pn == 0x00 && fw_major == 0x00 && fw_minor == 0x00) {
        SYS_CONSOLE_PRINT("FAIL: GET_REV returned all 0x00 — possible SDA/SCL short.\r\n");
        return false;
    }

    /* Check part number */
    switch (pn) {
        case SI4735_PN: chip_name = "SI4735"; break;
        case SI4732_PN: chip_name = "SI4732"; break;
        case SI4734_PN: chip_name = "SI4734"; break;
        case SI4737_PN: chip_name = "SI4737"; break;
        default:        chip_name = "unknown"; break;
    }
    pn_ok = (pn == SI4735_PN || pn == SI4732_PN ||
             pn == SI4734_PN || pn == SI4737_PN);

    /* Revision bytes should all be printable ASCII */
    rev_ok = _is_valid_revision_char(fw_major)
          && _is_valid_revision_char(fw_minor)
          && _is_valid_revision_char(cmp_major)
          && _is_valid_revision_char(cmp_minor)
          && _is_valid_revision_char(chip_rev);

    /* ------------------------------------------------------------------
     * Step 4: Print result
     * ------------------------------------------------------------------ */
    SYS_CONSOLE_PRINT("\r\nGET_REV response:\r\n");
    SYS_CONSOLE_PRINT("  Part number   : 0x%02X (%s)\r\n", pn, chip_name);
    SYS_CONSOLE_PRINT("  FW revision   : %c.%c\r\n",        fw_major,  fw_minor);
    SYS_CONSOLE_PRINT("  Component rev : %c.%c\r\n",        cmp_major, cmp_minor);
    SYS_CONSOLE_PRINT("  Chip revision : %c\r\n",            chip_rev);

    if (!pn_ok) {
        /* Don't hard-fail on unknown PN — could be a newer variant.
         * Warn and continue so the caller can decide. */
        SYS_CONSOLE_PRINT("WARNING: unrecognised part number 0x%02X.\r\n", pn);
        SYS_CONSOLE_PRINT("  If this is a different SI47XX variant, add its PN above.\r\n");
    }

    if (!rev_ok) {
        SYS_CONSOLE_PRINT("FAIL: revision bytes are not printable ASCII — ");
        SYS_CONSOLE_PRINT("response looks corrupt.\r\n");
        SYS_CONSOLE_PRINT("  Raw: FW=%02X/%02X CMP=%02X/%02X CHIP=%02X\r\n",
               fw_major, fw_minor, cmp_major, cmp_minor, chip_rev);
        return false;
    }

    SYS_CONSOLE_PRINT("\r\nPASS: SI4735 communication OK");
    if (pn_ok) {
        SYS_CONSOLE_PRINT(" (%s detected)", chip_name);
    }
    SYS_CONSOLE_PRINT("\r\n");
    SYS_CONSOLE_PRINT("---------------------------------\r\n\r\n");

    /* Power down so si4735_setup() starts from a clean state */
    si4735_powerDown();

    return true;
}

/* -------------------------------------------------------------------------
 * AM reception test
 * ------------------------------------------------------------------------- */

#define AM_LW_MIN               153u    /* kHz */
#define AM_LW_MAX               279u
#define AM_MW_MIN               522u
#define AM_MW_MAX               1620u
#define AM_CHANNEL_STEP         9u      /* Europe, Africa and Asia */
#define AM_CHANNELS             ((AM_LW_MAX - AM_LW_MIN) / AM_CHANNEL_STEP + 1u + \
                                 (AM_MW_MAX - AM_MW_MIN) / AM_CHANNEL_STEP + 1u)
/* Limits of the chip, for amtune */
#define AM_TUNE_LW_MAX          279u
#define AM_TUNE_MW_MIN          520u
#define AM_TUNE_MW_MAX          1710u

#define AM_XTAL_STARTUP_MS      500u
#define AM_TUNE_TIMEOUT_MS      500u
#define AM_SETTLE_MS            60u     /* from the end of tuning to the measurement */
#define AM_SIGNAL_POLL_MS       500u
#define AM_STATION_SNR_MIN      5u      /* dB, weaker ones aren't worth listening */
#define AM_LIST_SIZE            20u
#define AM_VOLUME               63u

typedef struct {
    uint16_t freq;                      /* kHz */
    uint16_t capacitor;                 /* chosen by the chip, 95 fF units */
    uint8_t rssi;                       /* dBuV */
    uint8_t snr;                        /* dB */
    bool valid;
} am_channel_t;

typedef enum {AM_IDLE, AM_SCANNING, AM_LISTENING} am_state_t;

/* Written by the console task, taken by the task that runs the test */
#define AM_REQUEST_NONE         0u
#define AM_REQUEST_SCAN         1u      /* other values are frequencies */
static volatile uint32_t am_request = AM_TEST_SCAN_AT_START ? AM_REQUEST_SCAN : AM_REQUEST_NONE;

static am_state_t am_state = AM_IDLE;
static bool am_chip_ready = false;
static am_channel_t* am_channels = NULL;    /* allocated during the scan */
static uint16_t am_index;
static uint16_t am_freq;
static uint32_t am_timer;

static uint16_t am_channel_freq(uint16_t index) {
    const uint16_t lw_channels = (AM_LW_MAX - AM_LW_MIN) / AM_CHANNEL_STEP + 1u;
    if (index < lw_channels) { return AM_LW_MIN + index * AM_CHANNEL_STEP; }
    return AM_MW_MIN + (index - lw_channels) * AM_CHANNEL_STEP;
}

/* Take over the chip and start it in AM mode */
static bool am_start(uint8_t volume) {
    if (!radio_screen_is_held() || !am_chip_ready) {
        am_chip_ready = false;
        VS1053_startLineInPassthrough();
        radio_screen_hold("AM test", "");
        si4735_setMaxDelayPowerUp(AM_XTAL_STARTUP_MS);
        si4735_setup(0, POWER_UP_AM);
        WDT_Clear();
        si4735_setAM(AM_LW_MIN, AM_TUNE_MW_MAX, AM_MW_MIN, AM_CHANNEL_STEP);
        WDT_Clear();
        if (!si4735_isResponding()) {
            SYS_CONSOLE_PRINT("AM test: Si4735 not responding\r\n");
            radio_screen_hold("Si4735 error", "");
            return false;
        }
        /* Signal is not measured properly after a fast tune */
        si4735_setTuneFrequencyFast(0);
        /* 0: matched to the antenna automatically (the driver sets 1, the minimum) */
        si4735_setTuneFrequencyAntennaCapacitor(0);
        am_chip_ready = true;
    }
    si4735_setVolume(volume);
    return true;
}

static bool am_tune(uint16_t freq) {
    uint32_t start;

    si4735_getStatus(1, 0);             /* clear the flag of the previous tune */
    si4735_setFrequency(freq);
    start = hal_get_tick_ms();
    do {
        si4735_getStatus(0, 0);
        if (si4735_isStatusFresh() && si4735_getTuneCompleteTriggered()) {
            am_freq = freq;
            return true;
        }
        hal_delay_ms(5);
    } while ((uint32_t)(hal_get_tick_ms() - start) < AM_TUNE_TIMEOUT_MS);
    return false;
}

static void am_listen(uint16_t freq) {
    am_state = AM_IDLE;
    if (!am_start(AM_VOLUME)) { return; }
    if (!am_tune(freq)) {
        SYS_CONSOLE_PRINT("AM test: can't tune to %u kHz\r\n", freq);
        radio_screen_hold("AM: tuning error", "");
        return;
    }
    SYS_CONSOLE_PRINT("AM test: listening to %u kHz\r\n", freq);
    am_state = AM_LISTENING;
    am_timer = hal_get_tick_ms();
}

static void am_show_signal(void) {
    char info[21];
    char signal[21];

    if ((uint32_t)(hal_get_tick_ms() - am_timer) < AM_SIGNAL_POLL_MS) { return; }
    am_timer = hal_get_tick_ms();
    si4735_getCurrentReceivedSignalQuality(0);
    snprintf(info, sizeof(info), "AM %u kHz", am_freq);
    snprintf(signal, sizeof(signal), "RSSI %u SNR %u", si4735_getCurrentRSSI(), si4735_getCurrentSNR());
    radio_screen_hold(info, signal);
}

static void am_scan_start(void) {
    am_state = AM_IDLE;
    if (am_channels == NULL) {
        am_channels = (am_channel_t*)safe_calloc(AM_CHANNELS, sizeof(am_channel_t));
        if (am_channels == NULL) {
            SYS_CONSOLE_PRINT("AM test: not enough memory\r\n");
            return;
        }
    }
    if (!am_start(0)) { return; }       /* silent */
    SYS_CONSOLE_PRINT("AM test: scanning %u channels\r\n  kHz  RSSI  SNR\r\n", (unsigned)AM_CHANNELS);
    am_index = 0;
    am_state = AM_SCANNING;
}

static bool am_is_station(uint16_t index) {
    const am_channel_t* channel = &am_channels[index];
    if (!channel->valid || channel->snr < AM_STATION_SNR_MIN) { return false; }
    /* A strong station is heard on the neighbouring channels too */
    for (int i = -1; i <= 1; i += 2) {
        int other = (int)index + i;
        if (other < 0 || other >= (int)AM_CHANNELS || !am_channels[other].valid) { continue; }
        int distance = (int)am_channels[other].freq - (int)channel->freq;
        if (distance != (int)AM_CHANNEL_STEP && distance != -(int)AM_CHANNEL_STEP) { continue; }    /* the other band */
        if (am_channels[other].rssi > channel->rssi) { return false; }
        if (am_channels[other].rssi == channel->rssi && am_channels[other].snr > channel->snr) { return false; }
    }
    return true;
}

static void am_scan_finish(void) {
    uint16_t best_freq = 0;
    uint16_t measured = 0;
    uint32_t rssi_sum = 0;

    for (uint16_t i = 0; i < AM_CHANNELS; i++) {
        if (am_channels[i].valid) { measured++; rssi_sum += am_channels[i].rssi; }
    }
    SYS_CONSOLE_PRINT("AM test: %u of %u channels measured, average RSSI %u dBuV\r\n",
        measured, (unsigned)AM_CHANNELS, (unsigned)(measured ? rssi_sum / measured : 0));

    /* 0xFFFF in capacitor: not a station or already printed */
    for (uint16_t i = 0; i < AM_CHANNELS; i++) {
        if (!am_is_station(i)) { am_channels[i].capacitor = 0xFFFF; }
    }
    for (uint16_t n = 0; n < AM_LIST_SIZE; n++) {
        am_channel_t* best = NULL;
        for (uint16_t i = 0; i < AM_CHANNELS; i++) {
            am_channel_t* channel = &am_channels[i];
            if (channel->capacitor == 0xFFFF) { continue; }
            if (best == NULL || channel->snr > best->snr ||
                (channel->snr == best->snr && channel->rssi > best->rssi)) { best = channel; }
        }
        if (best == NULL) { break; }
        if (n == 0) {
            best_freq = best->freq;
            SYS_CONSOLE_PRINT("Stations, the best first:\r\n");
        }
        SYS_CONSOLE_PRINT("%5u kHz  RSSI %2u dBuV  SNR %2u dB  capacitor %u\r\n",
            best->freq, best->rssi, best->snr, best->capacitor);
        best->capacitor = 0xFFFF;
        hal_delay_ms(10);               /* don't overflow the console buffer */
    }
    safe_free(am_channels);
    am_channels = NULL;
    am_state = AM_IDLE;

    if (best_freq == 0) {
        SYS_CONSOLE_PRINT("AM test: no stations found\r\n");
        radio_screen_hold("AM: no stations", "");
        return;
    }
    am_listen(best_freq);
}

/* One channel per call, so the rest of the application keeps running */
static void am_scan_step(void) {
    am_channel_t* channel = &am_channels[am_index];
    char info[21];

    channel->freq = am_channel_freq(am_index);
    channel->valid = false;
    if (am_tune(channel->freq)) {
        channel->capacitor = si4735_getAntennaTuningCapacitor();
        hal_delay_ms(AM_SETTLE_MS);
        si4735_getCurrentReceivedSignalQuality(0);
        channel->rssi = si4735_getCurrentRSSI();
        channel->snr = si4735_getCurrentSNR();
        /* They are 0..127, a failed read gives 0xFF */
        channel->valid = (channel->rssi <= 127u) && (channel->snr <= 127u);
    }
    if (channel->valid) {
        SYS_CONSOLE_PRINT("%5u  %4u  %3u%s\r\n", channel->freq, channel->rssi, channel->snr,
            channel->snr >= AM_STATION_SNR_MIN ? "  *" : "");
    } else {
        SYS_CONSOLE_PRINT("%5u  failed\r\n", channel->freq);
    }
    snprintf(info, sizeof(info), "AM scan %u kHz", channel->freq);
    radio_screen_hold(info, "");

    am_index++;
    if (am_index >= AM_CHANNELS) { am_scan_finish(); }
}

void si4735_am_test_handle(void) {
    uint32_t request = am_request;

    /* Something else is played or the FM radio has taken the chip back */
    if (am_state != AM_IDLE && !radio_screen_is_held()) {
        SYS_CONSOLE_PRINT("AM test: finished\r\n");
        safe_free(am_channels);
        am_channels = NULL;
        am_state = AM_IDLE;
    }
    if (request != AM_REQUEST_NONE) {
        am_request = AM_REQUEST_NONE;
        if (request == AM_REQUEST_SCAN) {
            am_scan_start();
        } else {
            safe_free(am_channels);
            am_channels = NULL;
            am_listen((uint16_t)request);
        }
        return;
    }
    if (am_state == AM_SCANNING) { am_scan_step(); }
    else if (am_state == AM_LISTENING) { am_show_signal(); }
}

/* Console commands run in another task, so they only leave a request */
static void am_cmd_scan(SYS_CMD_DEVICE_NODE* pCmdIO, int argc, char** argv) {
    am_request = AM_REQUEST_SCAN;
}

static void am_cmd_tune(SYS_CMD_DEVICE_NODE* pCmdIO, int argc, char** argv) {
    long freq = (argc == 2) ? strtol(argv[1], NULL, 10) : 0;
    if ((freq >= (long)AM_LW_MIN && freq <= (long)AM_TUNE_LW_MAX) ||
        (freq >= (long)AM_TUNE_MW_MIN && freq <= (long)AM_TUNE_MW_MAX)) {
        am_request = (uint32_t)freq;
    } else {
        SYS_CONSOLE_PRINT("Usage: amtune <kHz>, 153..279 or 520..1710\r\n");
    }
}

void si4735_am_test_init(void) {
    static const SYS_CMD_DESCRIPTOR commands[] = {
        {"amscan", (SYS_CMD_FNC)am_cmd_scan, ": find AM stations"},
        {"amtune", (SYS_CMD_FNC)am_cmd_tune, ": listen to AM, frequency in kHz"},
    };
    if (!SYS_CMD_ADDGRP(commands, sizeof(commands)/sizeof(commands[0]), "am", ": AM reception test")) {
        SYS_CONSOLE_PRINT("AM test: can't add console commands\r\n");
    }
}
