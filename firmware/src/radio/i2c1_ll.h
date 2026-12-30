/* Register-level replacements for the legacy plib.h I2C1 calls; plib.h is no
 * longer shipped since XC32 v5. Same register accesses as the old library. */
#ifndef I2C1_LL_H
#define I2C1_LL_H
#include <xc.h>
#include <stdbool.h>
#include <stdint.h>
static inline bool i2c1_bus_is_idle(void) { return !I2C1STATbits.S; }
static inline bool i2c1_start(void) { I2C1CONSET = _I2C1CON_SEN_MASK; return !(I2C1STAT & _I2C1STAT_BCL_MASK); }
static inline void i2c1_stop(void) { I2C1CONSET = _I2C1CON_PEN_MASK; }
static inline bool i2c1_send_byte(uint8_t d) { I2C1TRN = d; return !(I2C1STAT & (_I2C1STAT_BCL_MASK | _I2C1STAT_IWCOL_MASK)); }
static inline bool i2c1_acked(void) { return !I2C1STATbits.ACKSTAT; }
static inline bool i2c1_receiver_enable(void) { I2C1CONSET = _I2C1CON_RCEN_MASK; return !(I2C1STAT & _I2C1STAT_I2COV_MASK); }
static inline bool i2c1_rx_available(void) { return I2C1STATbits.RBF; }
static inline uint8_t i2c1_get_byte(void) { return (uint8_t)I2C1RCV; }
static inline void i2c1_ack_byte(bool ack)
{
    if (ack) I2C1CONCLR = _I2C1CON_ACKDT_MASK; else I2C1CONSET = _I2C1CON_ACKDT_MASK;
    I2C1CONSET = _I2C1CON_ACKEN_MASK;
}
static inline bool i2c1_ack_done(void) { return !I2C1CONbits.ACKEN; }
#endif
