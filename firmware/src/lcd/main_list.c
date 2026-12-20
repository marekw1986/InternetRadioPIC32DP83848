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

/* FM band and start frequency, in 10 kHz units (10000 = 100.00 MHz) */
#define RADIO_FM_MIN_FREQ      8750u
#define RADIO_FM_MAX_FREQ      10800u
#define RADIO_FM_DEFAULT_FREQ  10000u
#define RADIO_FM_STEP          10u
/* Si4735 output at full scale; the listening level is set by the VS1053 */
#define RADIO_SI4735_VOLUME    63u

static bool radio_powered = false;

/* Power up and tune the Si4735 once, then route its output (VS1053 LINE1/
   LINE2) to the headphones/line out. Leaving radio mode happens inside the
   VS1053 driver as soon as a stream or file is started. */
static void radio_start(void) {
    if (!radio_powered) {
        si4735_setup(0, POWER_UP_FM);
        si4735_setFM(RADIO_FM_MIN_FREQ, RADIO_FM_MAX_FREQ,
                     RADIO_FM_DEFAULT_FREQ, RADIO_FM_STEP);
        si4735_setVolume(RADIO_SI4735_VOLUME);
        radio_powered = si4735_isResponding();
        if (!radio_powered) {
            SYS_CONSOLE_PRINT("Radio: Si4735 not responding\r\n");
        }
    }
    VS1053_startLineInPassthrough();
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
        ui_switch_state(UI_HANDLE_PLAY_SCREEN);
		break;
		
		default:
		break;
	}
}

void main_list_perform_back(void) {
    ui_switch_state(UI_HANDLE_PLAY_SCREEN);
}