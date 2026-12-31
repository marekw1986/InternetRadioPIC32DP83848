/*
 Copyright (C) 2023 Marek Wiecek
 High level driver for VS1053 chip, designed to operate with
 low level written by Andy Karpov.
 This program is free software; you can redistribute it and/or
 modify it under the terms of the GNU General Public License
 version 2 as published by the Free Software Foundation.
 */
 
#include <xc.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <math.h>
#include <tcpip/tcpip.h>
#include <tcpip/dns.h>

#include "app.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"
#include "system/debug/sys_debug.h"
#include "system/fs/sys_fs.h"
#include "vs1053.h"
#include "vs1053_low_level.h"
#include "mediainfo.h"
#include "ringbuffer.h"
#include "http_header_parser.h"
#include "announcement.h"
#include "../common.h"
#include "../stream_list.h"
#ifdef USE_LCD_UI
#include "../lcd/ui.h"
#include "../lcd/radio_screen.h"
#include "peripheral/gpio/plib_gpio.h"
#endif

#define RECONNECT_LIMIT 3
#define CMD_QUEUE_TIMEOUT_MS 10
#define CHIP_RESTART_PERIOD_MS 5000     // if it still doesn't work
// Ending a file (datasheet 10.5.1, 10.5.2). FLAC decoder has a larger buffer (patches document 1.7).
#define HDAT1_FLAC 0x664C
#define END_FILL_BYTE_ADDRESS 0x1E06
#define END_FILL_LENGTH 2052
#define END_FILL_LENGTH_FLAC 12288
#define CANCEL_TIMEOUT_MS 1000
// With less data in the ring buffer it is refilled even if the decoder is waiting.
// One read per call isn't enough for high bitrates (FLAC).
#define REFILL_LEVEL 2048
#define FILE_SECTOR_SIZE 512
// A USB drive needs a few ms for each read, so many sectors are read at once
#define FILE_READ_MAX 4096
#define FILE_READ_MIN_SPACE 2048
// A drive that was lost needs about 2 s to be mounted again
#define FILE_RETRY_PERIOD_MS 500
#define FILE_RETRY_LIMIT 13

QueueHandle_t vsQueueHandle;

static uri_t uri;
static bool loop_flag = false;
static uint16_t dir_index = 0;
static uint16_t dir_count = 0;

static SYS_FS_HANDLE fsrc = SYS_FS_HANDLE_INVALID;
static uint8_t ReconnectLimit = RECONNECT_LIMIT;
static int current_stream_ind = 1;

static TCP_SOCKET VS_Socket = INVALID_SOCKET;
static uint8_t last_volume = 0;
static bool line_in_active = false;     /* VS1053 in PCM record/monitor mode */

static StreamState_t StreamState = STREAM_HOME;
static uint8_t consecutiveReadErrors = 0;
static char file_path[SYS_FS_FILE_NAME_LEN + 1];    /* to open the file again after an error */
static int32_t file_error_position;
static bool is_midi = false;            /* the current file or stream */
static bool end_fill_queued = false;    /* only MIDI */
static uint32_t file_error_time;

/* Playback interrupted by an announcement. An opened file stays opened, a
   stream is closed and played again from the list. */
typedef enum {RESUME_NOTHING = 0, RESUME_STREAM, RESUME_FILE, RESUME_RADIO} resume_t;
static bool interrupted = false;
static resume_t resume_what = RESUME_NOTHING;
static uint16_t resume_stream_id;
static uint32_t resume_frequency;               /* 0: seek the first station */
#ifdef USE_LCD_UI
static radio_band_t resume_band;
#endif
static int32_t resume_position;
static bool file_can_be_resumed = false;        /* decoder can start in the middle of the current file */
static uint8_t announcement_volume = 0;         /* 0: don't change */
static char* next_announcement = NULL;          /* waits for the end of the current one */
static uint8_t next_announcement_volume = 0;
    
typedef enum {
    DO_NOT_RECONNECT = 0,
    RECONNECT_IMMEDIATELY,
    RECONNECT_WAIT_LONG,
    RECONNECT_WAIT_SHORT
} ReconnectStrategy_t;

static ReconnectStrategy_t ReconnectStrategy = DO_NOT_RECONNECT;

static void VS1053_startPlaying(void);
static void VS1053_stopPlaying(void);
static void VS1053_handle_end_of_file (void);
static void get_uri_from_stream_id(uint16_t id, uri_t* uri);
static char* get_path_of_next_audio_file_in_currently_played_dir(void);
static uint16_t count_audio_files_in_dir(const char* path);
static void VS1053_handle_player(void);
static void handle_announcement(void);
static void announce(char* url, uint8_t volume);
static void set_vol_register(uint8_t vol);
static uint8_t VS1053_volume_to_att(uint8_t vol);
static void cancel_announcement(void);
static void configure_line_in(void);
static bool init_chip(void);
static void end_decoding(bool whole_file);
static void set_midi(const char* name);
static void queue_end_fill_bytes(void);

void VS1053_init(void) {
    VS1053_low_level_init();
    VS1053B_apply_patch();
    VS1053_wait_ready();    // if it doesn't work, VS1053_handle() tries again
    vsQueueHandle = xQueueCreate(16, sizeof(vs1053cmd_t));
    if (vsQueueHandle == NULL) {
        SYS_CONSOLE_PRINT("ERROR: Can't create VS queue\r\n");
        while(1);
    }
}

/* FatFs doesn't read from a file any more after one error, it must be opened again */
static bool reopen_file(void) {
    if (fsrc != SYS_FS_HANDLE_INVALID) {
        SYS_FS_FileClose(fsrc);
        fsrc = SYS_FS_HANDLE_INVALID;
    }
    if (file_path[0] == '\0') { return false; }
    fsrc = SYS_FS_FileOpen(file_path, SYS_FS_FILE_OPEN_READ);
    if (fsrc == SYS_FS_HANDLE_INVALID) { return false; }
    return SYS_FS_FileSeek(fsrc, file_error_position, SYS_FS_SEEK_SET) != -1;
}

typedef enum {FILE_READ_OK = 0, FILE_READ_END, FILE_READ_ERROR} file_read_t;

/* Reads a part of the file directly to the ring buffer, which can't be full */
static file_read_t read_file(void) {
    uint16_t len;
    size_t br = (size_t)-1;

    if (consecutiveReadErrors > 0) {
        if (consecutiveReadErrors > 1 && (uint32_t)(millis() - file_error_time) < FILE_RETRY_PERIOD_MS) { return FILE_READ_ERROR; }
    }
    else { file_error_position = SYS_FS_FileTell(fsrc); }

    if (consecutiveReadErrors == 0 || reopen_file()) {
        uint8_t* area = ringbuffer_get_free_area(&len);
        if (len > FILE_READ_MAX) { len = FILE_READ_MAX; }
        if (len > FILE_SECTOR_SIZE) { len -= len % FILE_SECTOR_SIZE; }
        br = SYS_FS_FileRead(fsrc, area, len);
    }
    if (br == (size_t)-1) {
        consecutiveReadErrors++;
        file_error_time = millis();
        SYS_CONSOLE_PRINT("File read error %d at %d (%d)\r\n", SYS_FS_FileError(fsrc), (int)file_error_position, consecutiveReadErrors);
        if (consecutiveReadErrors > FILE_RETRY_LIMIT) {
            SYS_CONSOLE_PRINT("The rest of the file can't be read\r\n");
            return FILE_READ_END;
        }
        return FILE_READ_ERROR;
    }
    consecutiveReadErrors = 0;
    ringbuffer_commit(br);
    return (br < len) ? FILE_READ_END : FILE_READ_OK;
}

static void VS1053_handle_player(void) {
	static uint32_t	timer;
    static IP_MULTI_ADDRESS ServerAddress;
    
	switch(StreamState)
	{
		case STREAM_HOME:
            //nothing to do here, just wait
            break;
        
        case STREAM_HTTP_BEGIN:
        {
            set_midi(uri.file);
            // Obtain the IP address associated with the radio server
            if(strlen(uri.server)) {
                TCPIP_DNS_RESULT dnsres = TCPIP_DNS_Resolve(uri.server, TCPIP_DNS_TYPE_A);
                if (dnsres < 0) {
                    SYS_CONSOLE_PRINT("TCPIP_DNS_Resolve error %d\r\n", dnsres);
                    // The failure stays in the DNS cache, a retry would only get it again
                    TCPIP_DNS_RemoveEntry(uri.server);
                    ReconnectStrategy = RECONNECT_WAIT_LONG;
                    StreamState = STREAM_HTTP_CLOSE;
                    #ifdef USE_LCD_UI
                    ui_update_state_info(VS1053_get_state_description());
                    #endif
                    break;
                }
                else if (dnsres == TCPIP_DNS_RES_NAME_IS_IPADDRESS) {
                    //TODO
                    TCPIP_Helper_StringToIPAddress(uri.server, &(ServerAddress.v4Add));
                    StreamState = STREAM_HTTP_OBTAIN_SOCKET;
                    break;
                }
                else {
                    StreamState = STREAM_HTTP_NAME_RESOLVE;
                    SYS_CONSOLE_PRINT("DNS begin: %s\r\n", uri.server);
                    ringbuffer_clear();
                    break;
                }
            }
            else {
                StreamState = STREAM_HOME;
                #ifdef USE_LCD_UI
                ui_clear_content_info();
                ui_clear_state_info();
                #endif                
                SYS_CONSOLE_PRINT("DNS uri.server empty\r\n");
                break;
            }
            SYS_CONSOLE_PRINT("TCPIP_DNS_Resolve: Something went wrong\r\n");
			break;
        }
            
        case STREAM_HTTP_NAME_RESOLVE:;
        {
            // Wait for the DNS server to return the requested IP address
            TCPIP_DNS_RESULT dnsres = TCPIP_DNS_IsResolved(uri.server, &ServerAddress, TCPIP_DNS_TYPE_A);
            if (dnsres < 0) {
                SYS_CONSOLE_PRINT("TCPIP_DNS_IsResolved error: %d\r\n", dnsres);
                // The failure stays in the DNS cache, a retry would only get it again
                TCPIP_DNS_RemoveEntry(uri.server);
                ReconnectStrategy = RECONNECT_WAIT_LONG;
                StreamState = STREAM_HTTP_CLOSE;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
                break;
            }
            else if ( dnsres == TCPIP_DNS_RES_PENDING) {
                break;
            }
            else if ( dnsres == TCPIP_DNS_RES_OK ) {
                uint8_t data[32];
                StreamState = STREAM_HTTP_OBTAIN_SOCKET;
                SYS_CONSOLE_PRINT("DNS OK\r\n");
                TCPIP_Helper_IPAddressToString(&ServerAddress.v4Add, (char*)data, 32);        
                SYS_CONSOLE_PRINT("IP address: %s\r\n", data);
                SYS_CONSOLE_PRINT("Obtaining socket\r\n");
                TCPIP_DNS_RemoveEntry(uri.server);
                break;
            }
            SYS_CONSOLE_PRINT("TCPIP_DNS_IsResolved: something went wrong\r\n");
            break;
        }
            
        case STREAM_HTTP_OBTAIN_SOCKET:
        {
            VS_Socket = TCPIP_TCP_ClientOpen(IP_ADDRESS_TYPE_IPV4, uri.port, &ServerAddress);
            
            if(VS_Socket == INVALID_SOCKET) {
                StreamState=STREAM_HTTP_CLOSE;
                ReconnectStrategy = RECONNECT_WAIT_SHORT;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
                SYS_CONSOLE_PRINT("Socket fail\r\n");
				break;
            }
            
            SYS_CONSOLE_PRINT("Socket obtained\r\n");
            // Increase size of RX buffer
            if (TCPIP_TCP_FifoSizeAdjust(VS_Socket, 4096, 512, TCP_ADJUST_RX_ONLY)) {
                SYS_CONSOLE_PRINT("RX buffer resized\r\n");
                StreamState = STREAM_HTTP_SOCKET_OBTAINED;
                timer = millis();
            }
            else {
                SYS_CONSOLE_PRINT("Can't resize RX buffer!\r\n");
				StreamState = STREAM_HTTP_CLOSE;
                ReconnectStrategy = RECONNECT_WAIT_SHORT;
            }
            break;
        }

		case STREAM_HTTP_SOCKET_OBTAINED:
        {
			// Wait for the remote server to accept our connection request
			if(!TCPIP_TCP_IsConnected(VS_Socket))
			{
                // Time out if too much time is spent in this state
				if((uint32_t)(millis()-timer) > 5000)
				{
					SYS_CONSOLE_PRINT("Socket timeout\r\n");
					StreamState = STREAM_HTTP_CLOSE;
                    ReconnectStrategy = RECONNECT_WAIT_LONG;
				}
				break;
			}
            SYS_CONSOLE_PRINT("Connected: sending request\r\n");
            StreamState = STREAM_HTTP_SEND_REQUEST;
			timer = millis();
            break;
        }
            
        case STREAM_HTTP_SEND_REQUEST:
        {
			// Make certain the socket can be written to
			if( TCPIP_TCP_PutIsReady(VS_Socket) < (49u + strlen(uri.file) + strlen(uri.server)) ) {
                if ( (uint32_t)(millis()-timer) > 5000 ) {
                    StreamState = STREAM_HTTP_CLOSE;
                    ReconnectStrategy = RECONNECT_WAIT_LONG;
                }
				break;
            }
			
			// Place the application protocol data into the transmit buffer.  For this example, we are connected to an HTTP server, so we'll send an HTTP GET request.
			TCPIP_TCP_StringPut(VS_Socket, (const uint8_t*)"GET ");
			TCPIP_TCP_StringPut(VS_Socket, (const uint8_t*)uri.file);
			TCPIP_TCP_StringPut(VS_Socket, (const uint8_t*)" HTTP/1.0\r\nHost: ");
			TCPIP_TCP_StringPut(VS_Socket, (const uint8_t*)uri.server);
			TCPIP_TCP_StringPut(VS_Socket, (const uint8_t*)"\r\nConnection: keep-alive\r\n\r\n");
            SYS_CONSOLE_PRINT("Sending headers\r\n");
            
            TCPIP_TCP_WasReset(VS_Socket);
			// Send the packet
			TCPIP_TCP_Flush(VS_Socket);
            timer = millis();
			StreamState = STREAM_HTTP_PROCESS_HEADER;
            http_prepare_parser();
			break;
        }
            
        case STREAM_HTTP_PROCESS_HEADER:
        {
			if(TCPIP_TCP_WasReset(VS_Socket))
			{
				StreamState = STREAM_HTTP_CLOSE;
                ReconnectStrategy = RECONNECT_IMMEDIATELY;
                SYS_CONSOLE_PRINT("Internet radio: socket disconnected - reseting\r\n");
				break;
			}
            
            uint8_t data[512];
            size_t w = TCPIP_TCP_ArrayGet(VS_Socket, data, sizeof(data)-1);
            if (w) {
                http_res_t http_result = http_parse_headers((char*)data, w, &uri);
                switch (http_result) {
                    case HTTP_HEADER_ERROR:
                        SYS_CONSOLE_PRINT("Parsing headers error code: %d\r\n", http_get_err_code());
                        // We have rubbish in uri from unsuccessful parsing attempt
                        // Need to be regenerated
                        get_uri_from_stream_id(current_stream_ind, &uri);
                        http_release_parser();
                        ReconnectStrategy = RECONNECT_WAIT_SHORT;
                        StreamState = STREAM_HTTP_CLOSE;
                        break;
                    case HTTP_HEADER_OK:
                        SYS_CONSOLE_PRINT("It is 200 OK\r\n");
                        // uri had been cleaned during parsin, so we need to regenerate it
                        // in case of reconnect
                        get_uri_from_stream_id(current_stream_ind, &uri);
                        http_release_parser();
                        #ifdef USE_LCD_UI
                        // Title may have been changed by icy-name header
                        ui_clear_content_info();
                        ui_update_content_info(mediainfo_title_get());
                        #endif
                        timer = millis();
                        StreamState = STREAM_HTTP_FILL_BUFFER;     //STREAM_HTTP_GET_DATA
                        VS1053_startPlaying();
                        break;
                    case HTTP_HEADER_REDIRECTED:
                        SYS_CONSOLE_PRINT("Stream redirected\r\n");
                        http_release_parser();
                        ReconnectStrategy = RECONNECT_IMMEDIATELY;
                        StreamState = STREAM_HTTP_CLOSE;
                        break;
                    case HTTP_HEADER_IN_PROGRESS:
                        break;
                    default:
                        break;
                }
            }
            
            if ( (uint32_t)(millis()-timer) > 5000) {
                //There was no data in 5 seconds - reconnect
                SYS_CONSOLE_PRINT("Internet radio: no header timeout - reseting\r\n");
                ReconnectStrategy = RECONNECT_WAIT_SHORT;
                StreamState = STREAM_HTTP_CLOSE;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
            }            
            break;
        }
            
        case STREAM_HTTP_FILL_BUFFER:
        {
            uint8_t data[512];
            while (get_remaining_space_in_ringbuffer() > sizeof(data)) {
                size_t w = TCPIP_TCP_ArrayGet(VS_Socket, data, sizeof(data));
                if (w) {
                    timer = millis();
                    write_array_to_ringbuffer(data, w);
                }
                else { break; }
                taskYIELD();
            }
            
            // The loop above stops when there is no space for another full read
            if (get_remaining_space_in_ringbuffer() <= sizeof(data)) {
                SYS_CONSOLE_PRINT("Buffer filled\r\n");
                // The stream really works, so the next drop gets all the retries again.
                // Not done on 200 OK: a server may accept and drop us every time.
                ReconnectLimit = RECONNECT_LIMIT;
                timer = millis();
                StreamState = STREAM_HTTP_GET_DATA;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
                break;
            }
    
			if(TCPIP_TCP_WasReset(VS_Socket))
			{
				StreamState = STREAM_HTTP_CLOSE;
                ReconnectStrategy = RECONNECT_WAIT_LONG;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
                SYS_CONSOLE_PRINT("Internet radio: socket disconnected - reseting\r\n");
				// Do not break;  We might still have data in the TCP RX FIFO waiting for us
			}
    
            if ( (uint32_t)(millis()-timer) > 5000) {
                //There was no data in 5 seconds - reconnect
                SYS_CONSOLE_PRINT("Internet radio: no new data timeout - reseting\r\n");
                ReconnectStrategy = RECONNECT_WAIT_LONG;
                StreamState = STREAM_HTTP_CLOSE;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
            }                        
            break;
        }

		case STREAM_HTTP_GET_DATA:
        {
            uint8_t data[512];
            while (get_remaining_space_in_ringbuffer() > sizeof(data)) {
                size_t w = TCPIP_TCP_ArrayGet(VS_Socket, data, sizeof(data));
                if (w) {
                    timer = millis();
                    write_array_to_ringbuffer(data, w);
                }
                else { break; }
                if (VS_DREQ_PIN && get_num_of_bytes_in_ringbuffer() >= REFILL_LEVEL) break;
                taskYIELD();
            }
            
            feed_ret_t feed_ret = VS1053_feed_from_buffer();
            if (feed_ret == FEED_RET_BUFFER_EMPTY) {
                StreamState = STREAM_HTTP_FILL_BUFFER;
                timer = millis();
                break;
            }
            else if (feed_ret == FEED_RET_ERR_TMOUT) {
                StreamState = STREAM_HTTP_CLOSE;
                timer = millis();
                ReconnectStrategy = DO_NOT_RECONNECT;
                break;
            }
			if(TCPIP_TCP_WasReset(VS_Socket))
			{
				StreamState = STREAM_HTTP_CLOSE;
                ReconnectStrategy = RECONNECT_WAIT_LONG;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
                SYS_CONSOLE_PRINT("Internet radio: socket disconnected - reseting\r\n");
				// Do not break;  We might still have data in the TCP RX FIFO waiting for us
			}
            if ( (uint32_t)(millis()-timer) > 5000) {
                //There was no data in 5 seconds - reconnect
                SYS_CONSOLE_PRINT("Internet radio: no new data timeout - reseting\r\n");
                ReconnectStrategy = RECONNECT_WAIT_LONG;
                StreamState = STREAM_HTTP_CLOSE;
                #ifdef USE_LCD_UI
                ui_update_state_info(VS1053_get_state_description());
                #endif
            }
			break;
        }
            
        case STREAM_FILE_FILL_BUFFER:
        {
            end_fill_queued = false;
            while (get_remaining_space_in_ringbuffer() >= FILE_READ_MIN_SPACE) {
                file_read_t ret = read_file();
                if (ret == FILE_READ_END) { StreamState = STREAM_FILE_PLAY_REST; }
                if (ret != FILE_READ_OK) break;
                taskYIELD();
            }
            if (StreamState == STREAM_FILE_PLAY_REST) break;
            StreamState = STREAM_FILE_GET_DATA;
            #ifdef USE_LCD_UI
            ui_update_state_info(VS1053_get_state_description());
            #endif
            break;
        }
            
        case STREAM_FILE_GET_DATA:
        {
            while (get_remaining_space_in_ringbuffer() >= FILE_READ_MIN_SPACE) {
                file_read_t ret = read_file();
                if (ret == FILE_READ_END) { StreamState = STREAM_FILE_PLAY_REST; }
                if (ret != FILE_READ_OK) break;
                if (VS_DREQ_PIN && get_num_of_bytes_in_ringbuffer() >= REFILL_LEVEL) break;
                taskYIELD();
            }
            if (StreamState == STREAM_FILE_PLAY_REST) break;
            feed_ret_t feed_ret = VS1053_feed_from_buffer();
            if (feed_ret == FEED_RET_BUFFER_EMPTY) {
                //buffer empty
                StreamState = STREAM_FILE_FILL_BUFFER;
            }
            break;
        }
            
        case STREAM_FILE_PLAY_REST:
        {
            feed_ret_t feed_ret = VS1053_feed_from_buffer();
            if (feed_ret == FEED_RET_BUFFER_EMPTY) {
                //buffer empty
                if (is_midi && !end_fill_queued) { queue_end_fill_bytes(); }
                else { VS1053_handle_end_of_file(); }
            }
        	break;
        }
	
		case STREAM_HTTP_CLOSE:
        {
			// Close the socket so it can be used by other modules
			// For this application, we wish to stay connected, but this state will still get entered if the remote server decides to disconnect
			if (!TCPIP_TCP_Close(VS_Socket)) {
                TCPIP_TCP_Abort(VS_Socket, true);
            }
			VS_Socket = INVALID_SOCKET;
            VS1053_stopPlaying();
            switch(ReconnectStrategy) {
                case DO_NOT_RECONNECT:
                    StreamState = STREAM_HOME;
                    #ifdef USE_LCD_UI
                    ui_clear_content_info();
                    ui_clear_state_info();
                    #endif
                    break;
                case RECONNECT_IMMEDIATELY:
                    ReconnectLimit--;
                    if (ReconnectLimit > 0) {
                        StreamState = STREAM_HTTP_BEGIN;
                    }
                    else {
                        StreamState = STREAM_HOME;
                        SYS_CONSOLE_PRINT("Reconnect limit reached\r\n");
                        #ifdef USE_LCD_UI
                        ui_clear_content_info();
                        ui_clear_state_info();
                        #endif
                    }
                    break;
                case RECONNECT_WAIT_LONG:
                case RECONNECT_WAIT_SHORT:
                    ReconnectLimit--;
                    if (ReconnectLimit > 0) {
                        StreamState = STREAM_HTTP_RECONNECT_WAIT;
                    }
                    else {
                        StreamState = STREAM_HOME;
                        SYS_CONSOLE_PRINT("Reconnect limit reached\r\n");
                        #ifdef USE_LCD_UI
                        ui_clear_content_info();
                        ui_clear_state_info();
                        #endif
                    }
                    break;
                default:
                    StreamState = STREAM_HOME;
                    break;
            }
            timer = millis();
			break;
        }
            
        case STREAM_HTTP_RECONNECT_WAIT:
        {
            if ( (uint32_t)(millis()-timer) > ((ReconnectStrategy == RECONNECT_WAIT_LONG) ? (5000) : (1000)) ) {
                SYS_CONSOLE_PRINT("Internet radio: reconnecting\r\n");
                StreamState = STREAM_HTTP_BEGIN;
            }
            break;
        }
	}
}

/* Resets the chip and sets it up again. Returns false if it doesn't work. */
static bool init_chip(void) {
    if (VS1053_low_level_init()) {
        VS1053B_apply_patch();
        if (line_in_active) { configure_line_in(); }
        else { set_vol_register((interrupted && announcement_volume != 0) ? announcement_volume : last_volume); }
    }
    return !VS1053_has_failed();
}

static void set_midi(const char* name) {
    const char* extension = strrchr(name, '.');
    char ext_lower[5] = "";
    if (extension != NULL && strlen(extension) < sizeof(ext_lower)) {
        strcpy(ext_lower, extension);
        to_lower(ext_lower);
    }
    is_midi = (strcmp(ext_lower, ".mid") == 0);
    VS1053_set_slow_data(is_midi);
}

static uint8_t read_end_fill_byte(void) {
    VS1053_wait_ready();
    VS1053_write_register(SCI_WRAMADDR, END_FILL_BYTE_ADDRESS);
    return (uint8_t)VS1053_read_register(SCI_WRAM);
}

/* What is in the decoder may be played for a minute, so MIDI isn't ended by
   end_decoding() alone, which would block the task for this time */
static void queue_end_fill_bytes(void) {
    uint8_t value = read_end_fill_byte();
    for (uint16_t i = 0; i < END_FILL_LENGTH; i++) { write_byte_to_ringbuffer(value); }
    end_fill_queued = true;
}

static void send_end_fill_bytes(uint16_t format) {
    uint8_t value = read_end_fill_byte();
    VS1053_sdi_send_fill(value, (format == HDAT1_FLAC) ? END_FILL_LENGTH_FLAC : END_FILL_LENGTH);
}

/* Without this the decoder takes the next file or stream as a continuation of
   the current one. If whole_file is false, what hasn't been played is dropped. */
static void end_decoding(bool whole_file) {
    uint8_t data[32];

    VS1053_wait_ready();
    uint16_t format = VS1053_read_register(SCI_HDAT1);

    if (whole_file) {
        uint16_t len;
        while ((len = read_array_from_ringbuffer(data, sizeof(data))) != 0) { VS1053_sdi_send_chunk(data, len); }
        send_end_fill_bytes(format);
    }
    VS1053_wait_ready();
    if (VS1053_read_register(SCI_HDAT1) != 0) {
        uint32_t start = millis();
        VS1053_write_register(SCI_MODE, (1 << SM_SDINEW) | (1 << SM_CANCEL));
        while (VS1053_read_register(SCI_MODE) & (1 << SM_CANCEL)) {
            if ((uint32_t)(millis() - start) > CANCEL_TIMEOUT_MS) { break; }
            // The decoder needs data to notice it, preferably the real ones
            uint16_t len = read_array_from_ringbuffer(data, sizeof(data));
            if (len != 0) { VS1053_sdi_send_chunk(data, len); }
            else { VS1053_sdi_send_zeroes(sizeof(data)); }
            VS1053_wait_ready();
        }
    }
    if (!whole_file) { send_end_fill_bytes(format); }
    ringbuffer_clear();

    VS1053_wait_ready();
    uint16_t left = VS1053_read_register(SCI_HDAT1);
    if (left != 0 && !VS1053_has_failed()) {
        SYS_CONSOLE_PRINT("VS1053 is still decoding (%04x), resetting it\r\n", left);
        init_chip();
    }
}

/* A stream is connected again. A file goes on if the decoder can start in the middle of it. */
static void restart_chip(void) {
    static uint32_t last_failure;
    static bool still_failed = false;

    if (still_failed && (uint32_t)(millis() - last_failure) < CHIP_RESTART_PERIOD_MS) { return; }
    SYS_CONSOLE_PRINT("VS1053 doesn't respond, restarting it (state %d)\r\n", StreamState);
    still_failed = !init_chip();
    if (still_failed) {
        last_failure = millis();
        SYS_CONSOLE_PRINT("VS1053 can't be restarted\r\n");
        VS1053_fullStop();
        return;
    }

    if (interrupted) { return; }    // the announcement goes on
    switch (StreamState) {
        case STREAM_HTTP_FILL_BUFFER:
        case STREAM_HTTP_GET_DATA:
            ReconnectStrategy = RECONNECT_WAIT_SHORT;
            StreamState = STREAM_HTTP_CLOSE;
            break;
        case STREAM_FILE_FILL_BUFFER:
        case STREAM_FILE_GET_DATA:
            if (!file_can_be_resumed) {
                SYS_CONSOLE_PRINT("The rest of the file is skipped\r\n");
                ringbuffer_clear();
                StreamState = STREAM_FILE_PLAY_REST;
            }
            break;
        default:
            break;
    }
}

void VS1053_handle(void) {
    if (VS1053_has_failed()) { restart_chip(); }
    handle_announcement();
    /* Sending a request starts the header parser, which may be in use */
    if (!interrupted && !(StreamState == STREAM_HTTP_SEND_REQUEST && announcement_uses_parser())) {
        VS1053_handle_player();
    }

    {
        vs1053cmd_t rcv;
        if (xQueueReceive(vsQueueHandle, &rcv, 5) == pdTRUE) {
            SYS_CONSOLE_PRINT("Received command %d from queque\r\n", rcv.cmd);
            switch(rcv.cmd) {
                case VS_MSG_NEXT:
                    VS1053_play_next();
                    break;
                case VS_MSG_PREV:
                    VS1053_play_prev();
                    break;
                case VS_MSG_STOP:
                    VS1053_fullStop();
                    break;
                case VS_MSG_PLAY_STREAM_BY_ID:
                    VS1053_fullStop();
                    VS1053_play_http_stream_by_id(rcv.param);
                    break;
                case VS_MSG_PLAY_FILE:
                    SYS_CONSOLE_PRINT("Playing file %s\r\n", rcv.path);
                    VS1053_fullStop();
                    VS1053_play_file(rcv.path);
                    safe_free(rcv.path);
                    break;
                case VS_MSG_PLAY_DIR:
                    SYS_CONSOLE_PRINT("Playing direcotry %s\r\n", rcv.path);
                    VS1053_fullStop();
                    VS1053_play_dir(rcv.path);
                    safe_free(rcv.path);
                    break;
                case VS_MSG_SET_VOL:
                    if ( (rcv.param >= 1) && (rcv.param <= 100) ) {
                        VS1053_setVolume(rcv.param);
                    }
                    break;
                case VS_MSG_LOOP:
                    if (rcv.param) { VS1053_setLoop(true); }
                    else { VS1053_setLoop(false); }
                    break;
                case VS_MSG_ANNOUNCE:
                    announce(rcv.path, (uint8_t)rcv.volume);
                    break;
                default:
                    break;
            }
        }    
    }
}

/*
 * Announcements
 *
 * The file is fetched while the current playback goes on. It is interrupted
 * when the first audio data arrive, so a server that doesn't work can't do it.
 */

/* Takes over the url, which must be allocated */
static void announce(char* url, uint8_t volume) {
    if (next_announcement != NULL) {
        SYS_CONSOLE_PRINT("Announcement: %s skipped, there is a newer one\r\n", next_announcement);
        safe_free(next_announcement);
    }
    next_announcement = url;
    next_announcement_volume = volume;
}

static bool is_file_state(StreamState_t state) {
    return state == STREAM_FILE_FILL_BUFFER || state == STREAM_FILE_GET_DATA || state == STREAM_FILE_PLAY_REST;
}

static void set_vol_register(uint8_t vol) {
    uint8_t att = VS1053_volume_to_att(vol);
    VS1053_write_register(SCI_VOL, ((uint16_t)att << 8) | att);
}

static void interrupt_playback(void) {
    if (line_in_active) {
        resume_what = RESUME_RADIO;
        #ifdef USE_LCD_UI
        resume_frequency = radio_screen_get_frequency();
        resume_band = radio_screen_get_band();
        #endif
        VS1053_stopLineInPassthrough();
    }
    else if (is_file_state(StreamState)) {
        resume_what = RESUME_FILE;
        resume_position = 0;
        if (file_can_be_resumed) {
            /* What is in the ring buffer hasn't been played yet */
            int32_t position = SYS_FS_FileTell(fsrc) - get_num_of_bytes_in_ringbuffer();
            /* Whole sectors are read faster */
            if (position > 0) { resume_position = position - position % FILE_SECTOR_SIZE; }
        }
        VS1053_stopPlaying();
    }
    else if (StreamState != STREAM_HOME) {
        resume_what = RESUME_STREAM;
        resume_stream_id = (uint16_t)current_stream_ind;
        VS1053_stop();
    }
    else {
        resume_what = RESUME_NOTHING;
        ringbuffer_clear();
    }
    interrupted = true;
    #ifdef USE_LCD_UI
    ui_update_state_info(VS1053_get_state_description());
    #endif
}

static void resume_file(void) {
    ringbuffer_clear();
    if (SYS_FS_FileSeek(fsrc, resume_position, SYS_FS_SEEK_SET) == -1) {
        SYS_CONSOLE_PRINT("Can't go back to the interrupted file\r\n");
        VS1053_stop();
        return;
    }
    consecutiveReadErrors = 0;
    StreamState = STREAM_FILE_FILL_BUFFER;
}

static void resume_playback(void) {
    resume_t what = resume_what;
    interrupted = false;
    resume_what = RESUME_NOTHING;
    set_vol_register(last_volume);
    #ifdef USE_LCD_UI
    ui_clear_state_info();
    #endif
    switch (what) {
        case RESUME_FILE:
            resume_file();
            break;
        case RESUME_STREAM:
            VS1053_play_http_stream_by_id(resume_stream_id);
            break;
        case RESUME_RADIO:
            #ifdef USE_LCD_UI
            if (resume_frequency == 0 || !radio_screen_remote_tune(resume_band, resume_frequency)) { radio_screen_start_band(resume_band); }
            #endif
            break;
        default:
            break;
    }
}

/* The user has chosen something else, so forget the interrupted stream or radio.
   A file is still opened: caller may stop it or leave it playing. An announcement
   that hasn't interrupted anything yet isn't affected. */
static void cancel_announcement(void) {
    if (!interrupted) { return; }
    announcement_abort();
    safe_free(next_announcement);
    next_announcement = NULL;
    VS1053_stopPlaying();
    if (resume_what != RESUME_FILE) { resume_what = RESUME_NOTHING; }
    resume_playback();
}

static void handle_announcement(void) {
    if (announcement_is_active()) {
        if (announcement_handle() == ANNOUNCEMENT_READY) {
            if (!interrupted) { interrupt_playback(); }
            else { end_decoding(true); }    // the previous announcement
            set_vol_register((announcement_volume != 0) ? announcement_volume : last_volume);
            announcement_play();
        }
    }
    else if (next_announcement != NULL) {
        /* If the previous one has just finished, playback is not resumed in the meantime */
        char* url = next_announcement;
        next_announcement = NULL;
        announcement_volume = next_announcement_volume;
        SYS_CONSOLE_PRINT("Announcement: %s\r\n", url);
        announcement_start(url);
        safe_free(url);
    }
    else if (interrupted) {
        end_decoding(true);
        resume_playback();
    }
}

bool VS1053_isAnnouncing(void) {
    return interrupted;
}

bool VS1053_isRadioInterrupted(void) {
    return interrupted && resume_what == RESUME_RADIO;
}

/* Volume 1..100 -> attenuation in 0.5 dB steps (SCI_VOL channel byte). */
static uint8_t VS1053_volume_to_att(uint8_t vol) {
  if (vol < 1) return 0xFE;
  if (vol > 100) vol = 100;
  int x = log10f(vol)*1000;
  return (uint8_t)map(x, 0, 2000, 0xFE, 0x00);
}

/*
 * Attenuation in 0.5 dB steps -> DAC_VOL value (datasheet 10.8.7, 11.8).
 * Per channel byte: bits 3:0 = attenuation in -6 dB steps (0..15),
 * bits 7:4 = gain in +0.5 dB steps (0..11). E.g. 1 -> 0xB1 (-0.5 dB).
 */
static uint16_t VS1053_att_to_dac_vol(uint8_t att) {
  uint8_t coarse = (uint8_t)((att + 11u) / 12u);
  uint8_t fine;
  if (coarse > 15u) {
    coarse = 15u;
    fine = 0u;
  } else {
    fine = (uint8_t)(coarse * 12u - att);
  }
  uint8_t ch = (uint8_t)((fine << 4) | coarse);
  return (uint16_t)(((uint16_t)ch << 8) | ch);
}

static void VS1053_write_dac_vol(uint16_t value) {
  VS1053_write_register(SCI_WRAMADDR, 0xC045); /* DAC_VOL */
  VS1053_write_register(SCI_WRAM, value);
}

void VS1053_setVolume(uint8_t vol) {
  if ((vol < 1) || (vol > 100)) return;
  uint8_t new_reg_value = VS1053_volume_to_att(vol);
  last_volume = vol;

  if (line_in_active) {
    /* SCI_VOL writes are ignored while recording (datasheet 10.8.7) */
    VS1053_write_dac_vol(VS1053_att_to_dac_vol(new_reg_value));
  } else {
    uint16_t value = new_reg_value;
    value <<= 8;
    value |= new_reg_value;
    VS1053_write_register(SCI_VOL,value); // VOL
  }
  
  #ifdef USE_LCD_UI
  ui_update_volume();
  #endif
}

uint8_t VS1053_getVolume(void) {
    return last_volume;
}

/****************************************************************************/

void VS1053_playChunk(const uint8_t* data, size_t len) {
  VS1053_sdi_send_buffer(data,len);
}

void VS1053_play_next(void) {
    cancel_announcement();
    switch (StreamState) {
        case STREAM_FILE_FILL_BUFFER:
        case STREAM_FILE_GET_DATA:
            if (dir_count > 0) {
                VS1053_play_next_audio_file_from_directory();
            }
            break;
        case STREAM_HOME:
        case STREAM_HTTP_FILL_BUFFER:
        case STREAM_HTTP_GET_DATA:
            VS1053_stop();
            VS1053_play_next_http_stream_from_list();
            break;
        default:
            break;
    }
}

void VS1053_play_prev(void) {
    cancel_announcement();
    switch (StreamState) {
        case STREAM_FILE_FILL_BUFFER:
        case STREAM_FILE_GET_DATA:
            if (dir_count > 0) {
                //TODO: This need to be implemented
                VS1053_play_prev_audio_file_from_directory();
            }
            break;
        case STREAM_HOME:
        case STREAM_HTTP_FILL_BUFFER:
        case STREAM_HTTP_GET_DATA:
            VS1053_stop();
            VS1053_play_prev_http_stream_from_list();
            break;
        default:
            break;
    }
}
  
static void VS1053_startPlaying(void) {
    VS1053_sdi_send_zeroes(10);
}
  
static void VS1053_stopPlaying(void) {
    end_decoding(false);
}

static void VS1053_handle_end_of_file (void) {
    int32_t res;
    
    /* MP3 and AAC can be looped without a gap, other formats have to be finished first */
    if (dir_count > 0 || !loop_flag || !file_can_be_resumed) { end_decoding(true); }
    if (dir_count > 0) {
        VS1053_play_next_audio_file_from_directory();   //it handles loops
    }
    else {
        /* It can't be rewound after a read error */
        res = loop_flag ? SYS_FS_FileSeek(fsrc, 0, SYS_FS_SEEK_SET) : -1;
        if (res != -1) {
            SYS_CONSOLE_PRINT("Loop flag set - rewinding\r\n");
            consecutiveReadErrors = 0;
            StreamState = STREAM_FILE_FILL_BUFFER;
        }
        else {
            SYS_CONSOLE_PRINT("End of file - closing it\r\n");
            if (fsrc != SYS_FS_HANDLE_INVALID) {
                SYS_FS_FileClose(fsrc);
                fsrc = SYS_FS_HANDLE_INVALID;
            }
            VS1053_stopPlaying();
            mediainfo_clean();
            #ifdef USE_LCD_UI
            ui_clear_content_info();
            ui_clear_state_info();
            #endif
            StreamState = STREAM_HOME;
        }
    }    
}
  
  
void VS1053_play_next_audio_file_from_directory (void) {
    if (dir_count == 0) { return; }
    dir_index++;
    if (dir_index > dir_count) {
        if (loop_flag) {
            dir_index = 1;
        }
        else {
            dir_count = 0;
            dir_index = 0;
            #ifdef USE_LCD_UI
            ui_update_dir_flag(0);
            #endif
        }
    }
    VS1053_stop();
    char *file_path = get_path_of_next_audio_file_in_currently_played_dir();
    if(file_path == NULL) { return; }
    VS1053_play_file(file_path);
}

void VS1053_play_prev_audio_file_from_directory(void) {
    if (dir_count == 0) { return; }
    dir_index--;
    if (dir_index == 0) {
        dir_index = dir_count;
    }
    VS1053_stop();
    char *file_path = get_path_of_next_audio_file_in_currently_played_dir();
    if(file_path == NULL) { return; }
    VS1053_play_file(file_path);
}

/*Always call VS1053_stop() before calling that function*/
void VS1053_play_http_stream(const char* url) {
    if (line_in_active) { VS1053_stopLineInPassthrough(); }
    if ((StreamState == STREAM_HOME) || (StreamState == STREAM_HTTP_RECONNECT_WAIT)) {
        if (parse_url(url, strlen(url), &uri)) {
            StreamState = STREAM_HTTP_BEGIN;
            ReconnectStrategy = RECONNECT_WAIT_SHORT;
            ReconnectLimit = RECONNECT_LIMIT;
        }
        else {
            StreamState = STREAM_HOME;
            ReconnectStrategy = DO_NOT_RECONNECT;
        }
        mediainfo_type_set(MEDIA_TYPE_STREAM);
        VS1053_startPlaying();
    }
}

bool VS1053_play_http_stream_by_id(uint16_t id) {
    char name[32];
    char working_buffer[512];
    memset(name, 0x00, sizeof(name));
	char* url = get_station_url_from_file(id, working_buffer, sizeof(working_buffer), name, sizeof(name)-1);
	if (url) {
        mediainfo_title_set(name);
        #ifdef USE_LCD_UI
        ui_update_content_info(mediainfo_title_get());
        ui_update_dir_flag(dir_count);
        // TODO: Fix it
        // ui_set_selected_stream_id(id); 
        #endif
		VS1053_play_http_stream(url);
        current_stream_ind = id;
        return true;
	}
    return false;
}

void VS1053_play_next_http_stream_from_list(void) {
    char name[32];
    char working_buffer[512];
    
    memset(name, 0x00, sizeof(name));
    current_stream_ind++;
    char* url = get_station_url_from_file(current_stream_ind, working_buffer, sizeof(working_buffer), name, sizeof(name)-1);
    if (url == NULL) {
        //Function returned NULL, there is no stream with such ind
        //Try again from the beginning
        current_stream_ind = 1;
        url = get_station_url_from_file(current_stream_ind, working_buffer, sizeof(working_buffer), name, sizeof(name)-1);
        if (url == NULL) return;
    }
    VS1053_stop();
    mediainfo_title_set(name);
    #ifdef USE_LCD_UI
    ui_update_content_info(mediainfo_title_get());
    ui_update_dir_flag(dir_count);
    //TODO: Fix it
    //ui_set_selected_stream_id(current_stream_ind);
    #endif
    VS1053_play_http_stream(url);
}

void VS1053_play_prev_http_stream_from_list(void) {
    char name[32];
    char working_buffer[512];
    
    memset(name, 0x00, sizeof(name));
    current_stream_ind--;
    if (current_stream_ind < 1) { current_stream_ind = get_max_stream_id(); }
    char* url = get_station_url_from_file(current_stream_ind, working_buffer, sizeof(working_buffer), name, sizeof(name)-1);
    if (url == NULL) return;
    VS1053_stop();
    mediainfo_title_set(name);
    #ifdef USE_LCD_UI
    ui_update_content_info(mediainfo_title_get());
    ui_update_dir_flag(dir_count);
    // TODO: Fix it
    //ui_set_selected_stream_id(current_stream_ind);
    #endif
    VS1053_play_http_stream(url);
}

/*Always call VS1053_stop() before calling that function*/
void VS1053_play_file (char* url) {
    SYS_CONSOLE_PRINT("Playing file: %s\r\n", url);
    if (line_in_active) { VS1053_stopLineInPassthrough(); }
    if (StreamState != STREAM_HOME) return;
    
    if (fsrc != SYS_FS_HANDLE_INVALID) {
        SYS_CONSOLE_PRINT("File already opened\r\n");
        return;
    }
    
    fsrc = SYS_FS_FileOpen(url, SYS_FS_FILE_OPEN_READ);
    if (fsrc == SYS_FS_HANDLE_INVALID) {
        SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "SYS_FS_FileOpen error %d\r\n", SYS_FS_Error());
        StreamState = STREAM_HOME;
        return;
    }
    
    if (strlen(url) < sizeof(file_path)) { strcpy(file_path, url); }
    else { file_path[0] = '\0'; }

    set_midi(url);
    // MP3 and AAC frames can be found in the middle of a file, other formats need the header
    const char* extension = strrchr(url, '.');
    char ext_lower[5] = "";
    if (extension != NULL && strlen(extension) < sizeof(ext_lower)) {
        strcpy(ext_lower, extension);
        to_lower(ext_lower);
    }
    file_can_be_resumed = (strcmp(ext_lower, ".mp3") == 0) || (strcmp(ext_lower, ".aac") == 0);

    //Read ID3
    {
        char id3[128];
        if (SYS_FS_FileSeek(fsrc, -128, SYS_FS_SEEK_END) == -1) {
            SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "ID3 SYS_FS_FileSeek (end-128) error\r\n");
            SYS_FS_FileClose(fsrc);
            fsrc = SYS_FS_HANDLE_INVALID;
            return;
        }
        if (SYS_FS_FileRead(fsrc, id3, 128) == -1) {
            SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "ID3 SYS_FS_FileRead error\r\n");
            SYS_FS_FileClose(fsrc);
            fsrc = SYS_FS_HANDLE_INVALID;
            return;
        }
        //Move to beginning
        if (SYS_FS_FileSeek(fsrc, 0, SYS_FS_SEEK_SET) == -1) {
            SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "ID3 SYS_FS_FileSeek (begin) error\r\n");
            SYS_FS_FileClose(fsrc);
            fsrc = SYS_FS_HANDLE_INVALID;
            return;
        }
        if (strncmp(id3, "TAG", 3)) {
            SYS_CONSOLE_PRINT("File doesn't have an ID3 tag\r\n");
            const char* filename = strrchr(url, '/');
            if (filename) {
                filename++;
                SYS_CONSOLE_PRINT("Name of opened file: %s\r\n", filename);
                mediainfo_title_set(filename);
            }
            else {
                mediainfo_title_set("No ID3");
            }
        }
        else {
            unsigned char *s = (unsigned char*)id3+3;
            
            /* Id3 tag elements don't necessarily end in a '\0' if they
            occupy the full 30 character space. Thus, we'll have to
            nul-terminate all strings just to be sure. */
            mediainfo_title_set((const char*)s);
            s += 30;
            mediainfo_artist_set((const char*)s);
            s += 30;
            mediainfo_album_set((const char*)s);
            s += 30;
            mediainfo_year_set((const char*)s);
            s += 4;
            mediainfo_comment_set((const char*)s);
            s += 30;

            /* The genre field is not encoded as a string, but just one byte
            that indexes the decoding table. If memory is too expensive,
            the whole field may be ignored or just shown as a number. */
            mediainfo_genre_set(*s);

            /* And now the final printing */
            SYS_CONSOLE_PRINT("Title  : %-30s  Artist: %s\r\n", mediainfo_title_get(), mediainfo_artist_get());
            SYS_CONSOLE_PRINT("Album  : %-30s  Year  : %4s\r\n", mediainfo_album_get(), mediainfo_year_get());
            SYS_CONSOLE_PRINT("Comment: %-30s  Genre : %s\r\n", mediainfo_comment_get(), mediainfo_genre_get());
        }
    }
    
    #ifdef USE_LCD_UI
    ui_update_content_info(mediainfo_title_get());
    ui_update_dir_flag(dir_count);
    #endif
    mediainfo_type_set(MEDIA_TYPE_FILE);
    StreamState = STREAM_FILE_FILL_BUFFER;
    consecutiveReadErrors = 0;
    VS1053_startPlaying();         //Start playing song
}


void VS1053_play_dir (const char* path) {
    dir_count = count_audio_files_in_dir(path);
    if (dir_count == 0) { return; }
    dir_index = 1;
    strncpy(uri.server, path, sizeof(uri.server)-1);		//we use uri.server to store current directory path
    int ret = snprintf(uri.server, sizeof(uri.server), "%s", path);   //we use uri.server to store current directory path
    if (ret <0 || ret >= sizeof(uri.server)) {
//        SYS_DEBUG_PRINT(SYS_ERROR_ERROR, "Play dir: uri.server does not fit directory path\r\n");
        return;
    }
    char* file_path = get_path_of_next_audio_file_in_currently_played_dir();
    if (file_path == NULL) { return; }
    VS1053_play_file(file_path);
}

static uint16_t count_audio_files_in_dir(const char* path) {
    SYS_FS_HANDLE dirHandle;
    SYS_FS_FSTAT dirEntry;
    uint16_t count = 0;
    
    dirEntry.lfname = NULL;
    dirEntry.lfsize = 0;

    dirHandle = SYS_FS_DirOpen(path);
    if (dirHandle == SYS_FS_HANDLE_INVALID) {
        SYS_FS_ERROR err = SYS_FS_Error();
        SYS_CONSOLE_PRINT("count_audio_files_in_dir error opening directory: %s, error code: %d\n", uri.server, err);
        return 0;
    }

    while (SYS_FS_DirRead(dirHandle, &dirEntry) == SYS_FS_RES_SUCCESS) {
        if (!dirEntry.fname[0]) { // empty string, end of directory
            break;
        }
        // Check for directory
        if (dirEntry.fattrib & SYS_FS_ATTR_DIR) {
            continue;
        }
        // Check if it's an audio file
        if (is_audio_file(dirEntry.fname)) {
            count++;
        }
    }

    SYS_FS_DirClose(dirHandle);
    return count;    
}

static char* get_path_of_next_audio_file_in_currently_played_dir(void) {
    SYS_FS_HANDLE dirHandle;
    SYS_FS_FSTAT dirEntry;
    uint16_t count = 0;
    
    dirEntry.lfname = NULL;
    dirEntry.lfsize = 0;

    dirHandle = SYS_FS_DirOpen(uri.server);     // We use uri.server to store path for currently played dir
    if (dirHandle == SYS_FS_HANDLE_INVALID) {
        SYS_FS_ERROR err = SYS_FS_Error();
        SYS_CONSOLE_PRINT("get_path_of_next_audio_file_in_currently_played_dir error opening directory: %s, error code: %d\n", uri.server, err);
        return NULL;
    }

    while (SYS_FS_DirRead(dirHandle, &dirEntry) == SYS_FS_RES_SUCCESS) {
        if (!dirEntry.fname[0]) { // empty string, end of directory
            break;
        }
        // Check for directory
        if (dirEntry.fattrib & SYS_FS_ATTR_DIR) {
            continue;
        }
        // Check if it's an audio file
        if (is_audio_file(dirEntry.fname)) {
            count++;
        }
        if (count == dir_index) {
            char* file_name = dirEntry.altname[0] ? dirEntry.altname : dirEntry.fname;
            if (strlen(uri.server) + 1 + strlen(file_name) >= sizeof(uri.file)) {
                break;
            }
            strlcpy(uri.file, uri.server, sizeof(uri.file));
            strlcat(uri.file, "/", sizeof(uri.file));
            strlcat(uri.file, file_name, sizeof(uri.file));
            SYS_FS_DirClose(dirHandle);
            return uri.file;
        }
    }

    SYS_FS_DirClose(dirHandle);
    return NULL;     
}

void VS1053_stop(void) {
    /* Leaving line-in mode: put the chip back into decode mode */
    if (line_in_active) { VS1053_stopLineInPassthrough(); }
    //Every state except STREAM_HOME can be stopped, also when connecting or waiting to reconnect
    switch (StreamState) {
        case STREAM_HTTP_BEGIN:
        case STREAM_HTTP_NAME_RESOLVE:
        case STREAM_HTTP_OBTAIN_SOCKET:
        case STREAM_HTTP_CLOSE:
        case STREAM_HTTP_RECONNECT_WAIT:
        case STREAM_HTTP_SOCKET_OBTAINED:
        case STREAM_HTTP_SEND_REQUEST:
        case STREAM_HTTP_PROCESS_HEADER:
        case STREAM_HTTP_FILL_BUFFER:
        case STREAM_HTTP_GET_DATA:
            if (StreamState == STREAM_HTTP_PROCESS_HEADER) { http_release_parser(); }
            if (uri.server[0] != '\0') {
                TCPIP_DNS_RemoveEntry(uri.server);
            }
            if(VS_Socket != INVALID_SOCKET) {
                if (!TCPIP_TCP_Close(VS_Socket)) {
                    TCPIP_TCP_Abort(VS_Socket, true);
                }
                VS_Socket = INVALID_SOCKET;       
            }
            break;
        case STREAM_FILE_FILL_BUFFER:    
        case STREAM_FILE_GET_DATA:
        case STREAM_FILE_PLAY_REST:
            if (fsrc != SYS_FS_HANDLE_INVALID) {
                SYS_FS_FileClose(fsrc);
                fsrc = SYS_FS_HANDLE_INVALID;
            }
            break;
        default:
            return;
            break;
    }
    VS1053_stopPlaying();
    mediainfo_clean();
    #ifdef USE_LCD_UI
    ui_clear_content_info();
    ui_clear_state_info();
    ui_update_dir_flag(dir_count);
    #endif
    StreamState = STREAM_HOME;
}

void VS1053_fullStop(void) {
    cancel_announcement();
    dir_count = 0;
    dir_index = 0;
    VS1053_stop();
}

void VS1053_startRecordingPCM(void) {
    VS1053_soft_reset();
    VS1053_wait_ready();
    VS1053_write_register(SCI_AICTRL0, 48000); // Sample rate
    VS1053_write_register(SCI_AICTRL1, 0); // Recording gain : 1024 : 1.If 0, use AGC
    VS1053_write_register(SCI_AICTRL2, 4096); // Maximum AGC level: 1024 = 1. Only used if SCI_AICTRL1 is set to 0.
    VS1053_write_register(SCI_AICTRL3, 4); //joint stereo AGC + LINEAR PCM
    VS1053_wait_ready();
    VS1053_write_register(SCI_MODE, (1 << SM_RESET) | (1 << SM_ADPCM) | (1 << SM_LINE_IN) | (1 << SM_SDINEW));
    VS1053_wait_ready();
}

void VS1053_stopRecordingPCM(void) {
    VS1053_write_register(SCI_AICTRL3, 1);
}

void VS1053_setLoop(bool val) {
    loop_flag = val;
  #ifdef USE_LCD_UI
  ui_update_loop_flag(val);
  #endif
}

void VS1053_toggleLoop(void) {
  loop_flag = !loop_flag;
  #ifdef USE_LCD_UI
  ui_update_loop_flag(loop_flag);
  #endif    
}

bool VS1053_getLoop(void) {
    return loop_flag;
}

bool VS1053_getDirFlag() {
    return (dir_count > 0);
}

StreamState_t VS1053_getStreamState(void) {
    return StreamState;
}

uint16_t VS1053_getCurrentStreamId(void) {
    if (interrupted && resume_what == RESUME_STREAM) { return resume_stream_id; }
    switch (StreamState) {
        case STREAM_HOME:
        case STREAM_FILE_FILL_BUFFER:
        case STREAM_FILE_PLAY_REST:
        case STREAM_FILE_GET_DATA:
            return 0;
        default:
            return (uint16_t)current_stream_ind;
    }
}

/*
 * Commands are sent from the TCP/IP task, so waiting for a free slot must be
 * short: blocking here stops the whole network stack.
 * Return false if the queue is full and the command was not accepted.
 */
static bool VS1053_queue_cmd(const vs1053cmd_t* command) {
	if (xQueueSend(vsQueueHandle, (const void*)command, pdMS_TO_TICKS(CMD_QUEUE_TIMEOUT_MS)) != pdTRUE) {
		SYS_CONSOLE_PRINT("VS1053 command queue full, command %d rejected\r\n", command->cmd);
		return false;
	}
	SYS_CONSOLE_PRINT("Sending thread safe command to VS1053: %d\r\n", command->cmd);
	return true;
}

/* For commands with numeric parameter or without any */
bool VS1053_send_cmd_thread_safe(uint8_t cmd, uint32_t param) {
	vs1053cmd_t command = { .cmd = cmd };
	command.param = param;
	return VS1053_queue_cmd(&command);
}

static bool send_allocated_path(vs1053cmd_t* command, const char* path) {
	size_t size = strlen(path) + 1;
	command->path = (char*)safe_malloc(size);
	if (command->path == NULL) {
		SYS_CONSOLE_PRINT("No memory for path, command %d rejected\r\n", command->cmd);
		return false;
	}
	memcpy(command->path, path, size);
	if (!VS1053_queue_cmd(command)) {
		safe_free(command->path);
		return false;
	}
	return true;
}

/* For VS_MSG_PLAY_FILE and VS_MSG_PLAY_DIR. Path is copied, caller may reuse its buffer. */
bool VS1053_send_path_cmd_thread_safe(uint8_t cmd, const char* path) {
	vs1053cmd_t command = { .cmd = cmd };
	return send_allocated_path(&command, path);
}

bool VS1053_send_announcement_thread_safe(const char* url, uint8_t volume) {
	vs1053cmd_t command = { .cmd = VS_MSG_ANNOUNCE, .volume = volume };
	return send_allocated_path(&command, url);
}

const char* VS1053_get_state_description(void) {
    if (interrupted) { return "Announcement"; }
    if (line_in_active) { return "FM radio"; }
    switch(StreamState) {
//        case STREAM_HTTP_NAME_RESOLVE:
//        case STREAM_HTTP_OBTAIN_SOCKET:            
//        case STREAM_HTTP_SOCKET_OBTAINED:
//        case STREAM_HTTP_SEND_REQUEST:
//        case STREAM_HTTP_PROCESS_HEADER:
        case STREAM_HTTP_FILL_BUFFER:
        case STREAM_HTTP_GET_DATA:
            return "Playing stream";
        case STREAM_FILE_FILL_BUFFER:
        case STREAM_FILE_PLAY_REST:
        case STREAM_FILE_GET_DATA:
            return "Playing file";
        default:
            return NULL;
//        case STREAM_HTTP_CLOSE:
//        case STREAM_HTTP_RECONNECT_WAIT:     
    }
    return NULL;
}


static void get_uri_from_stream_id(uint16_t id, uri_t* uri) {
    char working_buffer[512];
    char* url = get_station_url_from_file(id, working_buffer, sizeof(working_buffer), NULL, 0);
    if (url == NULL || !parse_url(url, strlen(url), uri)) {
        // List not available (e.g. USB drive removed) or wrong entry. Current stream
        // may go on, but with empty uri reconnecting ends in STREAM_HOME.
        SYS_CONSOLE_PRINT("Can't restore uri of stream %u\r\n", id);
        memset(uri, 0x00, sizeof(uri_t));
    }
}

/* The chip setup only, also after a restart of the chip */
static void configure_line_in(void) {
    /* Soft reset ? known state.  Does NOT reset SCI_VOL (§9.6.11). */
    VS1053_soft_reset();
    VS1053_wait_ready();

    /* Sample rate for the ADC (must be set BEFORE activating ADPCM mode,
       as it is only read at recording startup ? §10.8.1). */
    VS1053_write_register(SCI_AICTRL0, 44100);

    /* Recording gain: 1024 = fixed unity gain (1×), 0 = AGC.
       Fixed gain keeps the radio level steady. */
    VS1053_write_register(SCI_AICTRL1, 1024);

    /* Maximum AGC amplification: 1024 = 1×.  Only relevant when
       SCI_AICTRL1 == 0 (AGC mode). */
    VS1053_write_register(SCI_AICTRL2, 1024);

    /* AICTRL3 bits [1:0]: 00 = joint stereo (common AGC)
       AICTRL3 bit  [2]:    1 = LINEAR PCM (not IMA ADPCM)
       All other bits must be 0 (§10.8.1). */
    VS1053_write_register(SCI_AICTRL3, (1 << 2)); /* = 0x0004 */
    VS1053_wait_ready();

    /* Activate PCM recording mode via SM_RESET | SM_ADPCM | SM_LINE1.
     *   SM_RESET  (bit 2)  ? required to latch the AICTRL0/3 values
     *   SM_ADPCM  (bit 12) ? activates the ADC/DAC record path
     *   SM_LINE_IN (bit 14) ? selects LINE_IN input instead of mic (§9.6.1)
     *   SM_SDINEW (bit 11) ? keep SPI in VS10xx native mode
     */
    VS1053_write_register(SCI_MODE,
        (1 << SM_RESET)  |
        (1 << SM_ADPCM)  |
        (1 << SM_LINE_IN)  |
        (1 << SM_SDINEW)
    );
    VS1053_wait_ready();

    /*
     * Load the VS1053b patches package, which includes the IMA ADPCM
     * encoder fix the datasheet requires for recording (§10.8.1).
     */
    VS1053B_apply_patch();
    VS1053_wait_ready();

    /*
     * Set the monitoring level via the hardware DAC_VOL register (§10.8.7):
     * SCI_VOL writes are ignored while recording.  From here on
     * VS1053_setVolume() writes DAC_VOL as well.
     */
    line_in_active = true;
    VS1053_write_dac_vol(VS1053_att_to_dac_vol(VS1053_volume_to_att(last_volume)));
}

/*
 * VS1053_startLineInPassthrough()
 *
 * Stops any current playback and configures the VS1053b for line-in
 * monitoring: ADC records from LINE1 and the signal is routed back to
 * the DAC output via the hardware DAC_VOL register (§10.8.7).
 *
 * There is NO hardware analog bypass on VS1053b.  The only supported
 * monitoring path is: LINE1 ? ADC ? DSP (ADPCM/PCM record mode) ? DAC.
 * The DSP must therefore be kept in PCM recording mode while monitoring.
 *
 * Call VS1053_stopLineInPassthrough() to return to normal decode mode.
 */
void VS1053_startLineInPassthrough(void) {
    VS1053_fullStop();
    configure_line_in();

    StreamState = STREAM_HOME;

    #ifdef USE_LCD_UI
    ui_update_state_info("Line-in monitor");
    #endif

    SYS_CONSOLE_PRINT("VS1053: line-in passthrough active (PCM monitor mode)\r\n");
}

/*
 * VS1053_stopLineInPassthrough()
 *
 * Mutes DAC_VOL first to suppress any pop, then soft-resets the chip to
 * return it to normal decode mode.  Re-applies the patch so plugin-
 * dependent features are available again.
 */
void VS1053_stopLineInPassthrough(void) {
    if (!line_in_active) { return; }

    /* Mute via DAC_VOL before reset to avoid a pop (§10.8.7). */
    VS1053_write_dac_vol(0x0E0E); /* -84 dB */

    /* Clear the recording parameters so nothing is left for the decoder */
    VS1053_write_register(SCI_AICTRL0, 0);
    VS1053_write_register(SCI_AICTRL1, 0);
    VS1053_write_register(SCI_AICTRL2, 0);
    VS1053_write_register(SCI_AICTRL3, 0);

    /* Soft reset with SM_ADPCM/SM_LINE1 cleared -> back to decode mode
       (SM_SDINEW stays set, see VS1053_soft_reset()). */
    VS1053_soft_reset();
    VS1053_wait_ready();

    /* Patches are lost on reset: load them again for normal decoding. */
    VS1053B_apply_patch();
    VS1053_wait_ready();

    line_in_active = false;
    VS1053_setVolume(last_volume);  /* restore SCI_VOL */

    StreamState = STREAM_HOME;
    mediainfo_clean();              /* drop the radio frequency "title" */

    #ifdef USE_LCD_UI
    ui_clear_content_info();
    ui_clear_state_info();
    #endif

    SYS_CONSOLE_PRINT("VS1053: line-in passthrough stopped\r\n");
}

bool VS1053_isLineInActive(void) {
    return line_in_active;
}


//#define BASE 0x1800
//
//void VS1053_read_spectrum_analyzer(void) {
//    //SYS_CONSOLE_PRINT("Reading spectrum analyzer data: ");
//    VS1053_write_register(SCI_WRAMADDR, BASE+2);
//    int bands = VS1053_read_register(SCI_WRAM);
//    SYS_CONSOLE_PRINT("Bands: %d\r\n", bands);
//    VS1053_write_register(SCI_WRAMADDR, BASE+4);
//    for (int i=0; i<bands; i++) {
//        VS1053_read_register(SCI_WRAM);
//        //SYS_CONSOLE_PRINT("%d, ", val);
//    }
//    //SYS_CONSOLE_PRINT("\r\n");
//}
//
//
//void VS1053_set_bands(void) {
//    int bands = 14;
//    int i;
//    
//    static const short frequency[] = {50, 79, 126, 200, 317, 504, 800, 1270, 2016, 3200, 5080, 8063, 12800, 20319};
//    /* send new frequencies */
//    VS1053_write_register(SCI_WRAMADDR, BASE+0x68);
//    VS1053_write_register(SCI_WRAMADDR, BASE+0x68);
//    for (i=0;i<bands;i++) {
//        VS1053_write_register(SCI_WRAM, frequency[i]);
//    }
//    if (i < 23) {
//        VS1053_write_register(SCI_WRAM, 25000);
//    }
//    /* activate */
//    VS1053_write_register(SCI_WRAMADDR, BASE+1);
//    VS1053_write_register(SCI_WRAM, 0);
//}
