#include <stdlib.h>
#include "lcd/hd44780.h"
#include "stream_list.h"
#include "definitions.h"
#include "http_header_parser.h"
#include "flash/flash_cmd.h"

#define LINE_SIZE   512     // the same everywhere, longer lines would shift ids
#define BLOCK_SIZE  256

/* Only for stream_list_import() */
typedef union {
    struct {
        char line[LINE_SIZE];
        uri_t uri;
    } check;
    uint8_t blocks[2][BLOCK_SIZE];
} import_buffer_t;

static uint16_t max_stream_id = 0;

static char* find_station_in_file(SYS_FS_HANDLE file, uint16_t number, char* workbuf, size_t workbuf_len, char* stream_name, size_t stream_name_len);

/****************************************************************************
  Import from the SD card
 ****************************************************************************/
static bool wrong_line(uint16_t number, const char* reason) {
    SYS_CONSOLE_PRINT("Stations: line %u: %s\r\n", number, reason);
    return false;
}

static bool check_line(char* line, uri_t* uri, uint16_t number) {
    char name[2] = "";
    char* url = line;

    if (!parse_stream_data_line(line, strlen(line), name, sizeof(name)-1, url, LINE_SIZE)) {
        return wrong_line(number, "should be \"name : http://address/path\"");
    }
    if (name[0] == '\0') { return wrong_line(number, "there is no name"); }
    memset(uri, 0x00, sizeof(*uri));
    if (!parse_url(url, strlen(url), uri) || uri->server[0] == '\0' || uri->port == 0) {
        return wrong_line(number, "wrong address");
    }
    /* It can't be played, but others can */
    if (uri->https) { (void)wrong_line(number, "https:// isn't supported"); }
    return true;
}

/* Every line has to be a station. Empty lines are allowed only at the end, because
   "next" doesn't go past them. */
static bool is_list_correct(SYS_FS_HANDLE list, import_buffer_t* buffer) {
    char* line = buffer->check.line;
    uint16_t number = 0;
    uint16_t empty = 0;
    bool found = false;

    while (SYS_FS_FileStringGet(list, line, LINE_SIZE) == SYS_FS_RES_SUCCESS) {
        size_t len = strlen(line);
        number++;
        WDT_Clear();        // called by the task that normally does it
        if (len > 0 && line[len-1] == '\n') { line[--len] = '\0'; }
        else if (!SYS_FS_FileEOF(list)) { return wrong_line(number, "too long or not a text"); }
        if (strspn(line, " \t\r") == len) {
            if (empty == 0) { empty = number; }
            continue;
        }
        if (empty != 0) { return wrong_line(empty, "empty"); }
        if (!check_line(line, &buffer->check.uri, number)) { return false; }
        found = true;
    }
    if (!SYS_FS_FileEOF(list)) {
        SYS_CONSOLE_PRINT("Stations: can't read %s\r\n", STREAM_LIST_IMPORT_PATH);
        return false;
    }
    if (!found) { SYS_CONSOLE_PRINT("Stations: the list is empty\r\n"); }
    return found;
}

/* The list from the card has to be open, the other one is opened here */
static bool is_on_flash(SYS_FS_HANDLE list, import_buffer_t* buffer) {
    size_t card_len = 0;
    size_t flash_len = 0;
    bool same = false;

    SYS_FS_HANDLE file = SYS_FS_FileOpen(STREAM_LIST_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) { return false; }
    if (SYS_FS_FileSize(list) == SYS_FS_FileSize(file) && SYS_FS_FileSeek(list, 0, SYS_FS_SEEK_SET) == 0) {
        do {
            WDT_Clear();
            card_len = SYS_FS_FileRead(list, buffer->blocks[0], BLOCK_SIZE);
            flash_len = SYS_FS_FileRead(file, buffer->blocks[1], BLOCK_SIZE);
            same = card_len != (size_t)-1 && card_len == flash_len &&
                memcmp(buffer->blocks[0], buffer->blocks[1], card_len) == 0;
        } while (same && card_len == BLOCK_SIZE);
    }
    SYS_FS_FileClose(file);
    return same;
}

static bool import_list(SYS_FS_HANDLE list, import_buffer_t* buffer) {
    uint32_t total = 0;

    if (is_on_flash(list, buffer)) { return false; }
    if (SYS_FS_FileSeek(list, 0, SYS_FS_SEEK_SET) != 0 || !is_list_correct(list, buffer)) {
        SYS_CONSOLE_PRINT("Stations: %s is ignored\r\n", STREAM_LIST_IMPORT_PATH);
        return false;
    }
    if (SYS_FS_FileSeek(list, 0, SYS_FS_SEEK_SET) != 0 || !flash_copy_file(list, STREAM_LIST_PATH, &total) ||
        !is_on_flash(list, buffer)) {
        SYS_CONSOLE_PRINT("Stations: can't write to the SPI flash\r\n");
        return false;
    }
    SYS_CONSOLE_PRINT("Stations: copied from the SD card to the SPI flash\r\n");
    return true;
}

bool stream_list_import(void) {
    bool imported = false;
    SYS_FS_HANDLE list = SYS_FS_FileOpen(STREAM_LIST_IMPORT_PATH, SYS_FS_FILE_OPEN_READ);
    if (list == SYS_FS_HANDLE_INVALID) {
        SYS_FS_ERROR error = SYS_FS_Error();
        if (error != SYS_FS_ERROR_NO_FILE) {
            SYS_CONSOLE_PRINT("Stations: can't read %s, error %d\r\n", STREAM_LIST_IMPORT_PATH, error);
        }
        return false;
    }
    /* Too large for the stack */
    import_buffer_t* buffer = (import_buffer_t*)safe_malloc(sizeof(import_buffer_t));
    if (buffer != NULL) { imported = import_list(list, buffer); }
    else { SYS_CONSOLE_PRINT("Stations: not enough memory\r\n"); }
    safe_free(buffer);
    SYS_FS_FileClose(list);
    return imported;
}

/****************************************************************************
  Reading
 ****************************************************************************/
void initialize_stream_list(void) {
    SYS_FS_HANDLE file;
    
    file = SYS_FS_FileOpen(STREAM_LIST_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) {
        SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "Get station url: Can't open file\r\n");
        return;
    }
    char working_buffer[LINE_SIZE];
    uint16_t number = 0;
    while (SYS_FS_FileStringGet(file, working_buffer, sizeof(working_buffer)) == SYS_FS_RES_SUCCESS) {
        number++;
    }
    if (number > 0) {
        max_stream_id = number;
    }
    SYS_CONSOLE_PRINT("%d streams found\r\n", max_stream_id);
    SYS_FS_FileClose(file);
}

uint16_t get_max_stream_id(void) {
    return max_stream_id;
}

char* get_station_url_from_file(uint16_t number, char* workbuf, size_t workbuf_len, char* stream_name, size_t stream_name_len) {
    SYS_FS_HANDLE file;
    char* result = NULL;
    
    file = SYS_FS_FileOpen(STREAM_LIST_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) {
        SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "Get station url: Can't open file\r\n");
        return NULL;
    }
    result = find_station_in_file(file, number, workbuf, workbuf_len, stream_name, stream_name_len);
    
    SYS_FS_FileClose(file);
    return result;
}

char* find_station_in_file(SYS_FS_HANDLE file, uint16_t number,  char* workbuf, size_t workbuf_len, char* stream_name, size_t stream_name_len) {
	char* result = NULL;
    uint16_t current_id = 0;
    while (SYS_FS_FileStringGet(file, workbuf, workbuf_len) == SYS_FS_RES_SUCCESS) {
        current_id++;
        if (current_id == number) {
            if (workbuf[strlen(workbuf)-1] == '\n') {
                workbuf[strlen(workbuf)-1] = '\0';
            }
            if (parse_stream_data_line(workbuf, strlen(workbuf), stream_name, stream_name_len, workbuf, workbuf_len)) {
                result = workbuf;
                break;
            }
            else { break; }
        }
    }
    return result;
}

bool parse_stream_data_line(char* line, size_t line_len, char* stream_name, size_t stream_name_len, char* stream_url, size_t stream_url_len) {
    char* url = strstr(line, " : ");
    if (url) {
        *url = '\0';
        url += 3;
        if (url >= line+line_len) { return 0; }
        if (stream_name) {
            strncpy(stream_name, line, stream_name_len);
        }
        if (stream_url) {
            // stream_url may be the buffer that holds the line, so memmove is necessary
            size_t url_size = strcspn(url, "\r\n");
            if (url_size >= stream_url_len) { url_size = stream_url_len - 1; }
            memmove(stream_url, url, url_size);
            stream_url[url_size] = '\0';
        }
        return true;
    }
    return false;    
}

bool stream_list_for_each(stream_list_callback_t callback, void* context) {
    char line[LINE_SIZE];
    char name[STREAM_NAME_LEN+1];
    uint16_t id = 0;

    SYS_FS_HANDLE file = SYS_FS_FileOpen(STREAM_LIST_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) { return false; }
    while (SYS_FS_FileStringGet(file, line, sizeof(line)) == SYS_FS_RES_SUCCESS) {
        id++;
        memset(name, 0x00, sizeof(name));
        if (!parse_stream_data_line(line, strlen(line), name, sizeof(name)-1, NULL, 0)) { continue; }
        if (!callback(id, name, context)) { break; }
    }
    SYS_FS_FileClose(file);
    return true;
}

void stream_list_draw_menu_page(uint16_t id) {
    char name[LINE_SIZE];
    uint16_t current_id = 0;
    char* result;
    SYS_FS_HANDLE file;
    
    if (id < 1) {
        id = 1;
    }

    id = ((id - 1) / LCD_ROWS) * LCD_ROWS + 1;
    
    file = SYS_FS_FileOpen(STREAM_LIST_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) {
        SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "Draw stream menu page: Can't open file\r\n");
        return;
    }
    
    while(SYS_FS_FileStringGet(file, name, sizeof(name)) == SYS_FS_RES_SUCCESS) {
        current_id++;
        if (current_id < id) { continue; }
        if (current_id >= id + LCD_ROWS) { break; }
        uint8_t lcd_row = current_id - id; // 0..LCD_ROWS-1
        lcd_locate(lcd_row, 0);
        lcd_char(' ');    
        result = strstr(name, " : ");
        if (result) {
            *result = '\0';
            lcd_utf8str_padd_rest(name, LCD_COLS-1, ' ');
        }
        else {
            lcd_utf8str_padd_rest(" ", LCD_COLS-1, ' ');
        }
    }
    SYS_FS_FileClose(file);
    
    /* Determine which LCD row to start clearing */
    int start_clear_row;
    if (current_id >= id + LCD_ROWS) {
        // Page completely filled, nothing to clear
        start_clear_row = LCD_ROWS;
    }
    else if (current_id >= id) {
        // Printed at least one line, start after the last printed row
        start_clear_row = (current_id - id) + 1;
    }
    else {
        // Printed nothing, clear all rows
        start_clear_row = 0;
    }

    /* Clear remaining rows */
    for (int lcd_row = start_clear_row; lcd_row < LCD_ROWS; lcd_row++) {
        lcd_locate(lcd_row, 0);
        lcd_utf8str_padd_rest(" ", LCD_COLS, ' ');
    }
}