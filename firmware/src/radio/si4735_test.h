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

#ifdef __cplusplus
}
#endif

#endif /* SI4735_TEST_H */
