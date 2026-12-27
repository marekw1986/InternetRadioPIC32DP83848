#include <stdint.h>
#include <string.h>
#include "definitions.h"
#include "tcpip/tcpip.h"
#include "announcement.h"
#include "ringbuffer.h"
#include "vs1053.h"
#include "vs1053_low_level.h"
#include "../common.h"
#include "../http_header_parser.h"

#define ANNOUNCEMENT_TIMEOUT_MS         5000    // for every step of connecting and for data
#define ANNOUNCEMENT_RESPONSE_TIMEOUT_MS 20000  // speech may be generated after the request
#define ANNOUNCEMENT_MAX_DURATION_MS    300000  // in case of an endless stream
#define ANNOUNCEMENT_MAX_REDIRECTS      3
#define ANNOUNCEMENT_RX_BUF_SIZE        2048
#define ANNOUNCEMENT_PREBUFFER_SIZE     2048
// Zeros sent after the audio push it out of the 2048 byte FIFO in VS1053.
// 32 more, because the ring buffer is read in chunks of 32 bytes.
#define ANNOUNCEMENT_PADDING_SIZE       (2048 + 32)

typedef enum {
    STATE_RESOLVE = 0,
    STATE_WAIT_DNS,
    STATE_OPEN_SOCKET,
    STATE_WAIT_CONNECTION,
    STATE_SEND_REQUEST,
    STATE_WAIT_HEADERS,
    STATE_READY,
    STATE_PLAYING
} announcement_state_t;

typedef struct {
    announcement_state_t state;
    uri_t uri;
    TCP_SOCKET socket;
    IP_MULTI_ADDRESS address;
    uint32_t timer;
    uint32_t play_start_time;
    uint8_t redirects;
    int32_t remaining;          // bytes to be received, -1 if not known
    bool closed;                // by the server, there may still be data to read
    bool received;              // everything received
    bool buffering;
    uint16_t padding;           // zeros still to be added
    uint16_t data_len;
    char data[512];
} announcement_t;

// Allocated for the time of an announcement
static announcement_t* ann = NULL;

static void set_state(announcement_state_t state) {
    ann->state = state;
    ann->timer = millis();
}

static bool is_timeout(void) {
    uint32_t limit = (ann->state == STATE_WAIT_HEADERS) ? ANNOUNCEMENT_RESPONSE_TIMEOUT_MS : ANNOUNCEMENT_TIMEOUT_MS;
    return (uint32_t)(millis() - ann->timer) > limit;
}

static void close_socket(void) {
    if (ann->socket != INVALID_SOCKET) {
        TCPIP_TCP_Abort(ann->socket, true);
        ann->socket = INVALID_SOCKET;
    }
}

static announcement_status_t finish(const char* reason) {
    SYS_CONSOLE_PRINT("Announcement: %s\r\n", reason);
    announcement_abort();
    return ANNOUNCEMENT_IDLE;
}

static bool is_uri_supported(void) {
    return !ann->uri.https && ann->uri.server[0] != '\0' && ann->uri.port != 0;
}

bool announcement_start(const char* url) {
    if (ann != NULL) { return false; }
    ann = (announcement_t*)safe_calloc(1, sizeof(announcement_t));
    if (ann == NULL) {
        SYS_CONSOLE_PRINT("Announcement: not enough memory\r\n");
        return false;
    }
    ann->socket = INVALID_SOCKET;
    if (!parse_url(url, strlen(url), &ann->uri) || !is_uri_supported()) {
        finish("wrong address, only http:// is supported");
        return false;
    }
    set_state(STATE_RESOLVE);
    return true;
}

void announcement_abort(void) {
    if (ann == NULL) { return; }
    if (announcement_uses_parser()) { http_release_parser(); }
    close_socket();
    safe_free(ann);
    ann = NULL;
}

bool announcement_is_active(void) {
    return ann != NULL;
}

bool announcement_uses_parser(void) {
    return ann != NULL && ann->state == STATE_WAIT_HEADERS;
}

static bool send_request(void) {
    char port[8];
    snprintf(port, sizeof(port), ":%u", ann->uri.port);
    const char* parts[] = {"GET ", ann->uri.file, " HTTP/1.0\r\nHost: ", ann->uri.server, port, "\r\nConnection: close\r\n\r\n"};
    size_t len = 0;
    for (size_t i = 0; i < sizeof(parts)/sizeof(parts[0]); i++) { len += strlen(parts[i]); }
    if (TCPIP_TCP_PutIsReady(ann->socket) < len) { return false; }
    for (size_t i = 0; i < sizeof(parts)/sizeof(parts[0]); i++) {
        TCPIP_TCP_StringPut(ann->socket, (const uint8_t*)parts[i]);
    }
    TCPIP_TCP_Flush(ann->socket);
    return true;
}

/* The connection is checked before reading. In the other order, data that came
   between reading and checking, together with closing, would be lost. */
static size_t receive(void) {
    if (!TCPIP_TCP_IsConnected(ann->socket) || TCPIP_TCP_WasReset(ann->socket) || TCPIP_TCP_WasDisconnected(ann->socket)) {
        ann->closed = true;
    }
    return TCPIP_TCP_ArrayGet(ann->socket, (uint8_t*)ann->data, sizeof(ann->data));
}

static announcement_status_t wait_headers(void) {
    size_t len = receive();
    if (len == 0) {
        if (ann->closed) { return finish("connection closed before the end of headers"); }
        if (is_timeout()) { return finish("no response"); }
        return ANNOUNCEMENT_FETCHING;
    }
    switch (http_parse_headers(ann->data, len, &ann->uri)) {
        case HTTP_HEADER_IN_PROGRESS:
            if (is_timeout()) { return finish("headers too long"); }
            return ANNOUNCEMENT_FETCHING;

        case HTTP_HEADER_REDIRECTED:
            http_release_parser();
            close_socket();
            if (++ann->redirects > ANNOUNCEMENT_MAX_REDIRECTS || !is_uri_supported()) {
                return finish("wrong redirection");
            }
            set_state(STATE_RESOLVE);
            return ANNOUNCEMENT_FETCHING;

        case HTTP_HEADER_OK:
            // The first part of audio has come together with the headers
            ann->data_len = http_get_body_len();
            ann->remaining = http_get_content_length();
            memmove(ann->data, &ann->data[len - ann->data_len], ann->data_len);
            http_release_parser();
            set_state(STATE_READY);
            return ANNOUNCEMENT_READY;

        default:
            return finish("wrong response, file not found?");
    }
}

/* Move ann->data to the ring buffer */
static void store_data(void) {
    if (ann->remaining >= 0) {
        if (ann->data_len > ann->remaining) { ann->data_len = ann->remaining; }
        ann->remaining -= ann->data_len;
    }
    write_array_to_ringbuffer((const uint8_t*)ann->data, ann->data_len);
    ann->data_len = 0;
    if (ann->remaining == 0) { ann->received = true; }
}

void announcement_play(void) {
    if (ann == NULL || ann->state != STATE_READY) { return; }
    ann->received = false;
    ann->buffering = true;
    ann->padding = ANNOUNCEMENT_PADDING_SIZE;
    ann->play_start_time = millis();
    store_data();
    set_state(STATE_PLAYING);
}

static announcement_status_t play(void) {
    while (!ann->received && get_remaining_space_in_ringbuffer() > sizeof(ann->data)) {
        ann->data_len = receive();
        if (ann->data_len == 0) {
            // Closing the connection is a normal end if the length wasn't given
            if (ann->closed || is_timeout()) { ann->received = true; }
            break;
        }
        ann->timer = millis();
        store_data();
    }
    if (ann->received) {
        close_socket();
        ann->buffering = false;
        while (ann->padding > 0 && get_remaining_space_in_ringbuffer() > 0) {
            write_byte_to_ringbuffer(0);
            ann->padding--;
        }
    }
    if (ann->buffering) {
        if (get_num_of_bytes_in_ringbuffer() < ANNOUNCEMENT_PREBUFFER_SIZE) { return ANNOUNCEMENT_PLAYING; }
        ann->buffering = false;
    }

    switch (VS1053_feed_from_buffer()) {
        case FEED_RET_BUFFER_EMPTY:
            if (ann->received && ann->padding == 0) { return finish("end"); }
            if (!ann->received) { ann->buffering = true; }
            break;
        case FEED_RET_ERR_TMOUT:
            return finish("can't be decoded");
        default:
            break;
    }
    if ((uint32_t)(millis() - ann->play_start_time) > ANNOUNCEMENT_MAX_DURATION_MS) { return finish("too long"); }
    return ANNOUNCEMENT_PLAYING;
}

announcement_status_t announcement_handle(void) {
    TCPIP_DNS_RESULT dns_result;

    if (ann == NULL) { return ANNOUNCEMENT_IDLE; }

    switch (ann->state) {
        case STATE_RESOLVE:
            dns_result = TCPIP_DNS_Resolve(ann->uri.server, TCPIP_DNS_TYPE_A);
            if (dns_result < 0) { return finish("can't resolve server name"); }
            if (dns_result == TCPIP_DNS_RES_NAME_IS_IPADDRESS) {
                if (!TCPIP_Helper_StringToIPAddress(ann->uri.server, &ann->address.v4Add)) { return finish("wrong address"); }
                set_state(STATE_OPEN_SOCKET);
            }
            else { set_state(STATE_WAIT_DNS); }
            break;

        case STATE_WAIT_DNS:
            dns_result = TCPIP_DNS_IsResolved(ann->uri.server, &ann->address, IP_ADDRESS_TYPE_IPV4);
            if (dns_result == TCPIP_DNS_RES_OK) { set_state(STATE_OPEN_SOCKET); }
            else if (dns_result < 0 || is_timeout()) { return finish("can't resolve server name"); }
            break;

        case STATE_OPEN_SOCKET:
            ann->socket = TCPIP_TCP_ClientOpen(IP_ADDRESS_TYPE_IPV4, ann->uri.port, &ann->address);
            if (ann->socket == INVALID_SOCKET) { return finish("no free socket"); }
            // Not critical, the default size is only slower. TX has to fit the whole request.
            TCPIP_TCP_FifoSizeAdjust(ann->socket, ANNOUNCEMENT_RX_BUF_SIZE, 0, TCP_ADJUST_RX_ONLY);
            ann->closed = false;
            set_state(STATE_WAIT_CONNECTION);
            break;

        case STATE_WAIT_CONNECTION:
            if (TCPIP_TCP_IsConnected(ann->socket)) {
                TCPIP_TCP_WasReset(ann->socket);    // clear the flag
                set_state(STATE_SEND_REQUEST);
            }
            else if (is_timeout()) { return finish("can't connect to server"); }
            break;

        case STATE_SEND_REQUEST:
            if (is_timeout()) { return finish("can't send request"); }
            if (VS1053_getStreamState() == STREAM_HTTP_PROCESS_HEADER) { break; }   // parser is busy
            if (send_request()) {
                if (!http_prepare_parser()) { return finish("not enough memory"); }
                set_state(STATE_WAIT_HEADERS);
            }
            break;

        case STATE_WAIT_HEADERS:
            return wait_headers();

        case STATE_READY:
            return ANNOUNCEMENT_READY;

        case STATE_PLAYING:
            return play();
    }
    return ANNOUNCEMENT_FETCHING;
}
