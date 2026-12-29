#ifndef _STREAM_LIST_H_
#define _STREAM_LIST_H_

#include <stdint.h>
#include <stdbool.h>
#include "common.h"

#ifdef	__cplusplus
extern "C" {
#endif
/* Copy the list from the SD card to the SPI flash if it is correct and different. Both
   must be mounted. Returns true if it was copied, the radio has to be restarted then. */
bool stream_list_import(void);
void initialize_stream_list(void);
uint16_t get_max_stream_id(void);
char* get_station_url_from_file(uint16_t number, char* workbuf, size_t workbuf_len, char* stream_name, size_t stream_name_len);
bool parse_stream_data_line(char* line, size_t line_len, char* stream_name, size_t stream_name_len, char* stream_url, size_t stream_url_len);
void stream_list_draw_menu_page(uint16_t id);
/* Call the callback with id and name of every station, until it returns false.
   Name is at most STREAM_NAME_LEN bytes long. Returns false if the list can't be read. */
#define STREAM_NAME_LEN 63
typedef bool (*stream_list_callback_t)(uint16_t id, const char* name, void* context);
bool stream_list_for_each(stream_list_callback_t callback, void* context);
#ifdef	__cplusplus
}
#endif

#endif // _STREAM_LIST_H_