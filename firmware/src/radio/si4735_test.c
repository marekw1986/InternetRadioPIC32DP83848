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
