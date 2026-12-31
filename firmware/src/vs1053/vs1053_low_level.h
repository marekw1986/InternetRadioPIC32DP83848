#ifndef _VS1053_LOW_LEVEL_H_
#define _VS1053_LOW_LEVEL_H_

#include <stdint.h>
#include <stdbool.h>

#define VS_DREQ_TRIS    TRISCbits.TRISC1
#define VS_DREQ_PIN     PORTCbits.RC1       //It is input!
#define VS_CS_TRIS      TRISEbits.TRISE7
#define VS_CS_PIN		LATEbits.LATE7
#define VS_DCS_TRIS     TRISEbits.TRISE6
#define VS_DCS_PIN      LATEbits.LATE6
#define VS_RESET_TRIS   TRISCbits.TRISC2
#define VS_RESET_PIN	LATCbits.LATC2

// SCI Registers
#define SCI_MODE            0x0
#define SCI_STATUS          0x1
#define SCI_BASS            0x2
#define SCI_CLOCKF          0x3
#define SCI_DECODE_TIME     0x4
#define SCI_AUDATA          0x5
#define SCI_WRAM            0x6
#define SCI_WRAMADDR        0x7
#define SCI_HDAT0           0x8
#define SCI_HDAT1           0x9
#define SCI_AIADDR          0xa
#define SCI_VOL             0xb
#define SCI_AICTRL0         0xc
#define SCI_AICTRL1         0xd
#define SCI_AICTRL2         0xe
#define SCI_AICTRL3         0xf
#define SCI_num_registers   0xf

// SCI_MODE bits
#define SM_DIFF             0
#define SM_LAYER12          1
#define SM_RESET            2
#define SM_CANCEL           3       // SM_OUTOFWAV in older chips
#define SM_EARSPEAKER_LO    4
#define SM_TESTS            5
#define SM_STREAM           6
#define SM_EARSPEAKER_HI    7
#define SM_DACT             8
#define SM_SDIORD           9
#define SM_SDISHARE         10
#define SM_SDINEW           11
#define SM_ADPCM            12
#define SM_ADCPM_HP         13
#define SM_LINE_IN          14

typedef enum {
    FEED_RET_NO_DATA_NEEDED = 0,
    FEED_RET_OK,
    FEED_RET_BUFFER_EMPTY,
    FEED_RET_ERR_TMOUT
} feed_ret_t;

/* Also restarts the chip when it has stopped responding. Returns false if it doesn't work. */
bool VS1053_low_level_init(void);
/* Once the chip doesn't get ready in time, all other functions do nothing until it is
   restarted. Otherwise each of them would wait, long enough for the watchdog. */
bool VS1053_wait_ready(void);
bool VS1053_has_failed(void);
/* MIDI: a few bytes may be enough for seconds, so the chip is given much more time */
void VS1053_set_slow_data(bool slow);
void VS1053_soft_reset(void);
uint16_t VS1053_read_register(uint8_t _reg);
void VS1053_write_register(uint8_t _reg,uint16_t _value);
void VS1053_sdi_send_buffer(const uint8_t* data, int len);
void VS1053_sdi_send_chunk(const uint8_t* data, int len);
void VS1053_sdi_send_zeroes(int len);
void VS1053_sdi_send_fill(uint8_t value, int len);
feed_ret_t VS1053_feed_from_buffer (void);
//void VS1053_loadUserCode(const uint16_t* buf, size_t len);

#endif // _VS1053_LOW_LEVEL_H_
