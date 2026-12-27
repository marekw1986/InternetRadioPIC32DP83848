/**
 * @file si4735_test.h
 * @brief SI4735 communication self-test
 */

#ifndef SI4735_TEST_H
#define SI4735_TEST_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Test I2C communication with the SI4735.
 *
 * @details Performs three checks in sequence:
 *   1. I2C address probe — confirms something ACKs at 0x11 or 0x63.
 *   2. POWER_UP + GET_REV — reads the chip's identity bytes.
 *   3. Response validation — part number and revision bytes are sane.
 *
 * Prints detailed pass/fail output via printf(). Call once during init,
 * after I2C is up, before si4735_setup().
 *
 * @return true  Communication is working; chip identity looks valid.
 * @return false Something is wrong; check serial output for details.
 */
bool si4735_comms_test(void);

/**
 * @brief AM reception test, controlled from the serial console.
 *
 * @details Commands:
 *   amscan       - measure every 9 kHz channel of the long and medium wave,
 *                  list the stations found and tune to the best one
 *   amtune <kHz> - listen to a frequency, 153..279 or 520..1710
 *
 * The LCD shows signal strength of the tuned station, which helps to set the
 * antenna. The test ends when anything else is played or stopped.
 *
 * si4735_am_test_init() registers the commands. si4735_am_test_handle() has to
 * be called periodically from the task that runs the player and the UI.
 */
void si4735_am_test_init(void);
void si4735_am_test_handle(void);

#ifdef __cplusplus
}
#endif

#endif /* SI4735_TEST_H */
