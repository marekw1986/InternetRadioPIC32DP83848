/**
 * @file si4735_hal.c
 * @brief Platform Abstraction Layer ? PIC32MX / legacy Microchip plib.h
 *
 * @details I2C is implemented with the legacy Microchip Peripheral Library
 * (plib.h: I2CStart, I2CSendByte, I2CGetByte, etc.) on channel I2C1.
 * I2C1 is assumed to already be configured and enabled by MHC-generated
 * code, so this file only performs transactions ? no module init/clock
 * setup is duplicated here. The SI4735 RST line is RF8; the optional mute
 * pin functions below are still TODO stubs.
 *
 * Every wait on the I2C hardware is bounded by HAL_I2C_TIMEOUT_US, so a
 * missing chip or a stuck bus returns an error instead of hanging.
 */

#include "si4735_hal.h"

#include "peripheral/coretimer/plib_coretimer.h"
#include "plib.h"

#if SI4735_HAL_USE_RTOS
#include "FreeRTOS.h"
#include "task.h"
#endif

/* -------------------------------------------------------------------------
 * Internal buffers
 * The SI4735 sends at most 13 bytes in a single response (RDS status).
 * 16 bytes gives comfortable headroom.
 * ------------------------------------------------------------------------- */
#define HAL_RX_BUF_SIZE 16
#define HAL_TX_BUF_SIZE 16

/**
 * Longest time to wait for any single I2C bus step (start, one byte, ack,
 * stop). One byte at 100 kHz takes ~90 us, so 2 ms only fires when the bus
 * or the slave is really stuck.
 */
#define HAL_I2C_TIMEOUT_US 2000u

#define CORE_TICKS_PER_US (CORE_TIMER_FREQUENCY / 1000000u)

static uint8_t _rx_buf[HAL_RX_BUF_SIZE];
static uint8_t _rx_count = 0;
static uint8_t _rx_index = 0;

static uint8_t _tx_buf[HAL_TX_BUF_SIZE];
static uint8_t _tx_count = 0;
static uint8_t _i2c_addr = 0;

/* =========================================================================
 * I2C low-level helpers (all bounded)
 * ========================================================================= */

#define HAL_I2C_TIMEOUT_TICKS (HAL_I2C_TIMEOUT_US * CORE_TICKS_PER_US)

/**
 * Spin until @p cond is true; jump to the function's `fail:` label on
 * timeout. The condition is checked once more after the deadline: under
 * FreeRTOS this task can be preempted for longer than the timeout between
 * two checks, and by then the hardware has normally finished. Without the
 * re-check such a preemption aborted good transfers half way.
 */
#define WAIT_OR_FAIL(cond)                                                  \
    do {                                                                    \
        uint32_t _t0 = _CP0_GET_COUNT();                                    \
        while (!(cond)) {                                                   \
            if ((_CP0_GET_COUNT() - _t0) >= HAL_I2C_TIMEOUT_TICKS) {        \
                if (cond) break;                                            \
                goto fail;                                                  \
            }                                                               \
        }                                                                   \
    } while (0)

/* SEN, RSEN, PEN, RCEN, ACKEN: a new bus event may only be started when
 * all five are clear (PIC32 FRM, I2C chapter). */
#define I2C_CON_BUSY_MASK 0x1Fu

/** Clear sticky error flags (write collision, bus collision, overflow). */
static void _i2c_clear_errors(void)
{
    I2C1STATCLR = _I2C1STAT_IWCOL_MASK | _I2C1STAT_BCL_MASK |
                  _I2C1STAT_I2COV_MASK;
}

/** Wait for the bus to be idle, then generate a START condition. */
static bool _i2c_start(void)
{
    _i2c_clear_errors();
    WAIT_OR_FAIL(I2CBusIsIdle(I2C1) && ((I2C1CON & I2C_CON_BUSY_MASK) == 0));
    if (I2CStart(I2C1) != I2C_SUCCESS)
        return false;
    /* The S bit is set as soon as SDA falls, but the START sequence only
     * ends when hardware clears SEN; writing TRN earlier is a write
     * collision (IWCOL) and the address byte is lost. */
    WAIT_OR_FAIL(!I2C1CONbits.SEN);
    return !I2C1STATbits.BCL;
fail:
    return false;
}

/** Send one byte; true only if it was sent and ACKed. */
static bool _i2c_send(uint8_t data)
{
    if (I2CSendByte(I2C1, data) != I2C_SUCCESS)
        return false;
    /* TBF clears after the 8 data bits, TRSTAT after the ACK bit. Waiting
     * on both avoids reading a stale TRSTAT before transmission starts. */
    WAIT_OR_FAIL(!I2C1STATbits.TBF && !I2C1STATbits.TRSTAT);
    return I2CByteWasAcknowledged(I2C1);
fail:
    return false;
}

/** Receive one byte and ACK it (@p ack true) or NACK it (last byte). */
static bool _i2c_receive(uint8_t *data, bool ack)
{
    WAIT_OR_FAIL((I2C1CON & I2C_CON_BUSY_MASK) == 0);
    if (I2CReceiverEnable(I2C1, TRUE) != I2C_SUCCESS)
        return false;
    WAIT_OR_FAIL(I2CReceivedDataIsAvailable(I2C1));
    *data = I2CGetByte(I2C1);
    I2CAcknowledgeByte(I2C1, ack ? TRUE : FALSE);
    WAIT_OR_FAIL(I2CAcknowledgeHasCompleted(I2C1));
    return true;
fail:
    return false;
}

/**
 * A read was aborted after the address was ACKed: the slave may still be
 * driving SDA. Let a running byte finish, then NACK it so the slave
 * releases the bus and the STOP can be generated. Otherwise the next
 * transfers read back zeros.
 */
static void _i2c_abort_read(void)
{
    WAIT_OR_FAIL(!I2C1CONbits.RCEN);
    if (I2CReceivedDataIsAvailable(I2C1))
        (void)I2CGetByte(I2C1);
    if (!I2C1CONbits.ACKEN) {
        I2CAcknowledgeByte(I2C1, FALSE);
        WAIT_OR_FAIL(I2CAcknowledgeHasCompleted(I2C1));
    }
    return;
fail:
    return;
}

/** Wait (bounded) for the module to go idle; false on timeout. */
static bool _i2c_wait_idle(void)
{
    WAIT_OR_FAIL((I2C1CON & I2C_CON_BUSY_MASK) == 0);
    return true;
fail:
    return false;
}

/** Generate STOP and wait (bounded) until it has completed. */
static void _i2c_stop(void)
{
    (void)_i2c_wait_idle();     /* try the STOP even if still busy */
    I2CStop(I2C1);
    WAIT_OR_FAIL(!I2C1CONbits.PEN);
    return;
fail:
    /* STOP did not complete; clear sticky error flags so the next
     * transaction gets a clean attempt. */
    _i2c_clear_errors();
}

/* =========================================================================
 * I2C public API
 * ========================================================================= */

void hal_i2c_begin_transmission(uint8_t address)
{
    _i2c_addr = address;
    _tx_count = 0;
}

uint8_t hal_i2c_write(uint8_t data)
{
    if (_tx_count < HAL_TX_BUF_SIZE) {
        _tx_buf[_tx_count++] = data;
        return 1;
    }
    return 0;
}

uint8_t hal_i2c_end_transmission(void)
{
    uint8_t i;

    if (!_i2c_start()) {
        _i2c_stop();
        return 4; /* bus error / timeout (same code as Arduino Wire "other error") */
    }

    if (!_i2c_send((uint8_t)((_i2c_addr << 1) | 0))) { /* address + W */
        _i2c_stop();
        return 2; /* NACK on address */
    }

    for (i = 0; i < _tx_count; i++) {
        if (!_i2c_send(_tx_buf[i])) {
            _i2c_stop();
            return 3; /* NACK on data byte */
        }
    }

    _i2c_stop();
    return 0;
}

uint8_t hal_i2c_request_from(uint8_t address, uint8_t count)
{
    uint8_t i;

    if (count > HAL_RX_BUF_SIZE) count = HAL_RX_BUF_SIZE;
    _rx_index = 0;
    _rx_count = 0;

    if (!_i2c_start()) {
        _i2c_stop();
        return 0;
    }

    if (!_i2c_send((uint8_t)((address << 1) | 1))) { /* address + R */
        _i2c_stop();
        return 0;
    }

    for (i = 0; i < count; i++) {
        /* ACK every byte except the last, per I2C protocol */
        if (!_i2c_receive(&_rx_buf[i], i < (uint8_t)(count - 1))) {
            _i2c_abort_read();
            break;
        }
        _rx_count++;
    }

    _i2c_stop();
    return _rx_count; /* < count means the read was cut short */
}

uint8_t hal_i2c_read(void)
{
    if (_rx_index < _rx_count) return _rx_buf[_rx_index++];
    return 0xFF;
}

void hal_i2c_set_clock(uint32_t hz)
{
    /* I2C1 is configured once by MHC-generated init code at the project's
     * chosen baud rate; this driver does not re-touch the peripheral's
     * clock setup. If you need to change speed at runtime, call
     * I2CSetFrequency(I2C1, <your PBCLK>, hz) here yourself. */
    (void)hz;
}


/* =========================================================================
 * GPIO
 * ========================================================================= */

/*
 * SI4735 RST (active low) is on RF8, pin 53 of the 100-pin package
 * (SCL3/SDO3/U1TX/RF8). I2C3, SPI3 and UART1 must stay disabled, or they
 * take the pin over. PORTF has no analog function, so no ANSEL setup.
 * SET/CLR registers are used so other PORTF pins are never touched.
 */
#define SI4735_RST_MASK (1u << 8)

void hal_gpio_reset_init(void)
{
    /* Latch LOW before enabling the output, so the pin goes straight from
     * input to "held in reset" without a glitch high. */
    ODCFCLR  = SI4735_RST_MASK; /* push-pull */
    LATFCLR  = SI4735_RST_MASK;
    TRISFCLR = SI4735_RST_MASK; /* output */
}

void hal_gpio_reset_set(bool high)
{
    if (high)
        LATFSET = SI4735_RST_MASK; /* released */
    else
        LATFCLR = SI4735_RST_MASK; /* held in reset */
}

static int8_t _mute_pin = -1;

void hal_gpio_mute_init(int8_t pin)
{
    _mute_pin = pin;
    if (pin < 0) return;

    /* TODO: configure the mute pin as digital output, start unmuted.
     *
     * Example ? store pin as port/bit packed value and use a lookup table,
     * or simply hard-code the pin if you only ever use one mute output.
     */
}

void hal_gpio_mute_set(bool mute)
{
    if (_mute_pin < 0) return;

    /* TODO: drive the mute pin.
     *
     * Convention used in the driver: true = muted.
     * Adjust polarity here if your hardware is active-low.
     */
    (void)mute;
}

/* =========================================================================
 * Timing
 * ========================================================================= */

void hal_delay_ms(uint32_t ms)
{
    if (ms == 0) return;
#if SI4735_HAL_USE_RTOS
    /* Block the calling task so other tasks (TCP/IP, audio) keep running.
     * vTaskDelay(n) may return up to one tick early, so add one tick to
     * guarantee at least @p ms. */
    vTaskDelay(pdMS_TO_TICKS(ms) + 1);
#else
    while (ms > 0) {
        CORETIMER_DelayUs(1000);
        ms--;
    }
#endif
}

void hal_delay_us(uint32_t us)
{
    CORETIMER_DelayUs(us);
}

uint32_t hal_get_tick_ms(void)
{
    /* Millisecond counter extended in software from the 32-bit core timer
     * (which wraps every ~107 s at 40 MHz). Works before and after the
     * scheduler starts. Harmony's SYS_TIME is not used because its headers
     * clash with plib.h (both define INT_SOURCE).
     *
     * A wrap between two calls more than ~107 s apart is lost, but that only
     * shifts the base: the driver uses this solely to time loops that call
     * it every few hundred ms. Not reentrant: call from one task only. */
    static uint32_t last_count = 0;
    static uint32_t sub_ms_ticks = 0;
    static uint32_t ms = 0;
    const uint32_t ticks_per_ms = CORE_TIMER_FREQUENCY / 1000u;
    uint32_t now = _CP0_GET_COUNT();

    sub_ms_ticks += now - last_count;
    last_count = now;
    ms += sub_ms_ticks / ticks_per_ms;
    sub_ms_ticks %= ticks_per_ms;
    return ms;
}
