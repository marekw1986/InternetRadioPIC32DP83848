/*
 * Home Assistant integration over MQTT.
 *
 * Topics (<id> is "ep_" followed by the MAC address):
 *   etherplayer/<id>/status      "online"/"offline" (last will), retained
 *   etherplayer/<id>/state       player state as JSON, retained
 *   etherplayer/<id>/cmd/player  "stop", "next", "prev"
 *   etherplayer/<id>/cmd/volume  "1".."100"
 *   etherplayer/<id>/cmd/loop    "ON", "OFF"
 *   etherplayer/<id>/cmd/station name from radio.txt
 *   etherplayer/<id>/cmd/fm      "ON", "OFF", "up", "down" (seek in the band that is on)
 *   etherplayer/<id>/cmd/freq    "64.0".."108.0" (MHz)
 *   etherplayer/<id>/cmd/am      the same as fm
 *   etherplayer/<id>/cmd/am_freq "153".."30000" (kHz), hundredths are used in SSB
 *   etherplayer/<id>/cmd/am_mode "AM", "LSB", "USB"
 *   etherplayer/<id>/cmd/announce  http:// address of an audio file, optionally
 *                                preceded by volume: "80 http://..."
 *   homeassistant/<component>/<id>/<object>/config   discovery, retained
 *
 * Everything is sent with QoS 0. There is always only one packet being sent,
 * as wolfMQTT uses a single TX buffer.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "definitions.h"
#include "tcpip/tcpip.h"
#include "common.h"
#include "mqtt_ha.h"
#include "stream_list.h"
#include "lcd/radio_screen.h"
#include "radio/rds.h"
#include "vs1053/vs1053.h"
#include "vs1053/mediainfo.h"
#include "wolfmqtt/mqtt_client.h"

#define MQTT_HA_KEEP_ALIVE_SEC      60
#define MQTT_HA_PING_PERIOD_MS      30000
#define MQTT_HA_STATE_PERIOD_MS     500     // how often player state is checked for changes
#define MQTT_HA_OP_TIMEOUT_MS       10000   // DNS, connecting, sending or receiving a packet
#define MQTT_HA_RETRY_MIN_MS        5000
#define MQTT_HA_RETRY_MAX_MS        60000

// Longer packets are sent in parts. Payload must fit the player state with all
// texts at their maximum length and every character escaped.
#define MQTT_HA_TX_BUF_SIZE         768
#define MQTT_HA_RX_BUF_SIZE         384
#define MQTT_HA_PAYLOAD_SIZE        880
#define MQTT_HA_TOPIC_SIZE          80
#define MQTT_HA_VALUE_SIZE          (4 + 255 + 1)   // announcement: volume and address
// List of stations is allocated only while it is being sent
#define MQTT_HA_STATIONS_MAX_SIZE   4096
#define MQTT_HA_FREQ_MAX            3000000 // hundredths of MHz or kHz
#define MQTT_HA_ESCAPED_NAME_SIZE   (2 * STREAM_NAME_LEN + 1)

typedef enum {
    MQTT_HA_WAIT_RETRY = 0,
    MQTT_HA_DNS_BEGIN,
    MQTT_HA_DNS_WAIT,
    MQTT_HA_SOCKET_OPEN,
    MQTT_HA_SOCKET_WAIT,
    MQTT_HA_CONNECT,
    MQTT_HA_SUBSCRIBE,
    MQTT_HA_DISCOVERY,
    MQTT_HA_ONLINE,
    MQTT_HA_RUN
} mqtt_ha_state_t;

typedef enum {
    MQTT_HA_OP_RECEIVE = 0,
    MQTT_HA_OP_PUBLISH_STATE,
    MQTT_HA_OP_PING
} mqtt_ha_op_t;

// Subscribed one by one: with a wildcard anyone could send a topic longer than
// RX buffer, and wolfMQTT can only disconnect then
static const char* const commands[] = {"player", "volume", "loop", "station", "fm", "freq", "am", "am_freq", "am_mode", "announce"};
#define COMMANDS_NO     (sizeof(commands)/sizeof(commands[0]))

typedef struct {
    // configuration
    char host[64];
    char user[33];
    char password[65];
    uint16_t port;
    // identification
    char id[16];                // ep_aabbccddeeff
    char status_topic[MQTT_HA_TOPIC_SIZE];
    // connection
    mqtt_ha_state_t state;
    mqtt_ha_op_t op;
    uint32_t timer;             // start of the current state or operation
    uint32_t ping_timer;
    uint32_t state_timer;
    uint32_t retry_delay;
    TCP_SOCKET socket;
    IP_MULTI_ADDRESS address;
    MqttNet net;
    MqttClient client;
    MqttConnect connect;
    MqttMessage will;
    MqttSubscribe subscribe;
    MqttTopic subscribe_topics[COMMANDS_NO];
    MqttPublish publish;
    MqttPing ping;
    // messages
    uint8_t discovery_index;
    bool publishing;            // publish contains a packet not sent completely yet
    bool state_known;           // state_hash is valid
    uint32_t state_hash;        // last published state
    char topic[MQTT_HA_TOPIC_SIZE];
    char payload[MQTT_HA_PAYLOAD_SIZE];
    char* stations_payload;     // discovery message with the list of stations, NULL if not being sent
    uint16_t station_id;        // station whose name is kept below, 0 if none
    char station[MQTT_HA_ESCAPED_NAME_SIZE];
    // command received, but not executed yet
    bool command_pending;
    char command[16];
    char value[MQTT_HA_VALUE_SIZE];
    byte tx_buf[MQTT_HA_TX_BUF_SIZE];
    byte rx_buf[MQTT_HA_RX_BUF_SIZE];
} mqtt_ha_t;

typedef struct {
    const char* component;
    const char* object;
    const char* config;         // entity specific part of the JSON, "~" is the base topic
} mqtt_ha_entity_t;

static const mqtt_ha_entity_t entities[] = {
    {"button", "stop",   "\"name\":\"Stop\",\"ic\":\"mdi:stop\",\"cmd_t\":\"~/cmd/player\",\"pl_prs\":\"stop\""},
    {"button", "next",   "\"name\":\"Next\",\"ic\":\"mdi:skip-next\",\"cmd_t\":\"~/cmd/player\",\"pl_prs\":\"next\""},
    {"button", "prev",   "\"name\":\"Previous\",\"ic\":\"mdi:skip-previous\",\"cmd_t\":\"~/cmd/player\",\"pl_prs\":\"prev\""},
    {"number", "volume", "\"name\":\"Volume\",\"ic\":\"mdi:volume-high\",\"cmd_t\":\"~/cmd/volume\",\"min\":1,\"max\":100,\"mode\":\"slider\","
                         "\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.volume}}\""},
    {"switch", "loop",   "\"name\":\"Loop\",\"ic\":\"mdi:repeat\",\"cmd_t\":\"~/cmd/loop\","
                         "\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.loop}}\""},
    {"sensor", "state",  "\"name\":\"State\",\"ic\":\"mdi:radio\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.state}}\""},
    {"sensor", "title",  "\"name\":\"Title\",\"ic\":\"mdi:music-note\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.title}}\""},
    {"sensor", "artist", "\"name\":\"Artist\",\"ic\":\"mdi:account-music\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.artist}}\""},
    {"select", "station", "\"name\":\"Station\",\"ic\":\"mdi:radio-tower\",\"cmd_t\":\"~/cmd/station\","
                         "\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.station}}\""},     // options are added by prepare_stations()
    {"switch", "fm",     "\"name\":\"FM radio\",\"ic\":\"mdi:radio-fm\",\"cmd_t\":\"~/cmd/fm\","
                         "\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.fm}}\""},
    {"number", "freq",   "\"name\":\"FM frequency\",\"ic\":\"mdi:sine-wave\",\"cmd_t\":\"~/cmd/freq\",\"min\":64,\"max\":108,\"step\":0.1,"
                         "\"mode\":\"box\",\"unit_of_meas\":\"MHz\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.freq}}\""},
    {"button", "fm_up",  "\"name\":\"Radio seek up\",\"ic\":\"mdi:chevron-up\",\"cmd_t\":\"~/cmd/fm\",\"pl_prs\":\"up\""},
    {"button", "fm_down", "\"name\":\"Radio seek down\",\"ic\":\"mdi:chevron-down\",\"cmd_t\":\"~/cmd/fm\",\"pl_prs\":\"down\""},
    {"switch", "am",     "\"name\":\"AM radio\",\"ic\":\"mdi:radio-am\",\"cmd_t\":\"~/cmd/am\","
                         "\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.am}}\""},
    {"number", "am_freq", "\"name\":\"AM frequency\",\"ic\":\"mdi:sine-wave\",\"cmd_t\":\"~/cmd/am_freq\",\"min\":153,\"max\":30000,\"step\":0.01,"
                         "\"mode\":\"box\",\"unit_of_meas\":\"kHz\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.am_freq}}\""},
    {"select", "am_mode", "\"name\":\"AM mode\",\"ic\":\"mdi:waveform\",\"cmd_t\":\"~/cmd/am_mode\",\"ops\":[\"AM\",\"LSB\",\"USB\"],"
                         "\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.am_mode}}\""},
    {"sensor", "rds_name", "\"name\":\"RDS station\",\"ic\":\"mdi:radio-tower\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.rds_name}}\""},
    {"sensor", "rds_text", "\"name\":\"RDS text\",\"ic\":\"mdi:text\",\"stat_t\":\"~/state\",\"val_tpl\":\"{{value_json.rds_text}}\""},
    {"notify", "announce", "\"name\":\"Announcement\",\"ic\":\"mdi:bullhorn\",\"cmd_t\":\"~/cmd/announce\""},
};
#define ENTITIES_NO     (sizeof(entities)/sizeof(entities[0]))

// Allocated by mqtt_ha_init(), NULL when the integration is disabled
static mqtt_ha_t* ha = NULL;

/****************************************************************************
  Network callbacks for wolfMQTT

  Used instead of mqtt_net_glue.c generated by Harmony. The glue keeps one state
  for both directions, so sending in the middle of receiving loses data, and it
  closes socket 0 (not its own) if it fails before opening a socket.
  Callbacks return number of bytes moved; wolfMQTT remembers the position and
  asks for the rest later. Timeouts are handled by mqtt_ha_handle().
 ****************************************************************************/
static bool socket_is_dead(void) {
    return !TCPIP_TCP_IsConnected(ha->socket) || TCPIP_TCP_WasReset(ha->socket) || TCPIP_TCP_WasDisconnected(ha->socket);
}

static int net_connect(void* context, const char* host, word16 port, int timeout_ms) {
    return MQTT_CODE_SUCCESS;   // connected already, see MQTT_HA_SOCKET_WAIT
}

static int net_read(void* context, byte* buf, int buf_len, int timeout_ms) {
    // The next message waits in the socket until the last command is executed.
    // wolfMQTT may read several messages in one call.
    if (ha->command_pending) { return MQTT_CODE_CONTINUE; }
    uint16_t available = TCPIP_TCP_GetIsReady(ha->socket);
    // MqttPacket_Read() forgets the first byte of the fixed header if it doesn't
    // get both of them at once
    if (available == 0 || (buf_len <= MQTT_PACKET_HEADER_MIN_SIZE && available < buf_len)) {
        return socket_is_dead() ? MQTT_CODE_ERROR_NETWORK : MQTT_CODE_CONTINUE;
    }
    int len = TCPIP_TCP_ArrayGet(ha->socket, buf, (uint16_t)buf_len);
    return (len > 0) ? len : MQTT_CODE_CONTINUE;
}

static int net_write(void* context, const byte* buf, int buf_len, int timeout_ms) {
    if (socket_is_dead()) { return MQTT_CODE_ERROR_NETWORK; }
    int len = TCPIP_TCP_ArrayPut(ha->socket, buf, (uint16_t)buf_len);
    if (len == 0) { return MQTT_CODE_CONTINUE; }
    TCPIP_TCP_Flush(ha->socket);
    return len;
}

static int net_disconnect(void* context) {
    return MQTT_CODE_SUCCESS;   // socket is closed by connection_lost()
}

/****************************************************************************
  Helpers
 ****************************************************************************/
static bool is_expired(uint32_t start, uint32_t period) {
    return (uint32_t)(millis() - start) >= period;
}

static void set_state(mqtt_ha_state_t state) {
    ha->state = state;
    ha->timer = millis();
}

static void free_stations(void) {
    safe_free(ha->stations_payload);
    ha->stations_payload = NULL;
}

static void connection_lost(const char* reason, int code) {
    SYS_CONSOLE_PRINT("MQTT: %s (%d), next attempt in %u s\r\n", reason, code, (unsigned int)(ha->retry_delay / 1000));
    if (ha->socket != INVALID_SOCKET) {
        // Abort instead of close, so the broker sends the last will at once and
        // the socket is available immediately
        TCPIP_TCP_Abort(ha->socket, true);
        ha->socket = INVALID_SOCKET;
    }
    free_stations();
    set_state(MQTT_HA_WAIT_RETRY);
}

static char* trim(char* str) {
    while (*str == ' ' || *str == '\t') { str++; }
    size_t len = strlen(str);
    while (len > 0 && strchr(" \t\r\n", str[len-1]) != NULL) { str[--len] = '\0'; }
    return str;
}

/* Length of a valid UTF-8 sequence at the beginning of str, 0 if it's not valid */
static size_t utf8_sequence_len(const uint8_t* str) {
    size_t len;
    if (str[0] < 0x80) { return 1; }
    else if (str[0] >= 0xC2 && str[0] <= 0xDF) { len = 2; }
    else if (str[0] >= 0xE0 && str[0] <= 0xEF) { len = 3; }
    else if (str[0] >= 0xF0 && str[0] <= 0xF4) { len = 4; }
    else { return 0; }
    for (size_t i = 1; i < len; i++) {
        if ((str[i] & 0xC0) != 0x80) { return 0; }      // also the end of string
    }
    // overlong forms, surrogates and codes above U+10FFFF
    if ((str[0] == 0xE0 && str[1] < 0xA0) || (str[0] == 0xED && str[1] > 0x9F) ||
        (str[0] == 0xF0 && str[1] < 0x90) || (str[0] == 0xF4 && str[1] > 0x8F)) { return 0; }
    return len;
}

/* Copy src as content of a JSON string. Titles come from ID3 tags and stream
   headers in any encoding, and may be cut in the middle of a character. Home
   Assistant rejects the whole message if it isn't valid UTF-8. */
static void json_escape(char* dst, size_t dst_size, const char* src) {
    const uint8_t* s = (const uint8_t*)src;
    size_t pos = 0;
    while (*s) {
        size_t len = utf8_sequence_len(s);
        if (len <= 1) {
            char c = (len == 0 || *s < 0x20 || *s == 0x7F) ? '?' : (char)*s;
            bool escape = (c == '"' || c == '\\');
            if (pos + (escape ? 2 : 1) >= dst_size) { break; }
            if (escape) { dst[pos++] = '\\'; }
            dst[pos++] = c;
            s++;
        }
        else {
            if (pos + len >= dst_size) { break; }
            memcpy(&dst[pos], s, len);
            pos += len;
            s += len;
        }
    }
    dst[pos] = '\0';
}

static uint32_t hash_string(const char* str) {      // FNV-1a
    uint32_t hash = 2166136261u;
    while (*str) {
        hash = (hash ^ (uint8_t)*str++) * 16777619u;
    }
    return hash;
}

static const char* get_player_state(void) {
    if (VS1053_isAnnouncing()) { return "Announcement"; }
    if (VS1053_isLineInActive()) {
        if (radio_screen_get_band() == RADIO_BAND_AM) { return radio_screen_is_seeking() ? "AM seeking" : "AM radio"; }
        return radio_screen_is_seeking() ? "FM seeking" : "FM radio";
    }
    switch (VS1053_getStreamState()) {
        case STREAM_HOME:
            return "Stopped";
        case STREAM_HTTP_GET_DATA:
            return "Playing stream";
        case STREAM_FILE_FILL_BUFFER:
        case STREAM_FILE_GET_DATA:
        case STREAM_FILE_PLAY_REST:
            return "Playing file";
        default:
            return "Connecting";
    }
}

/****************************************************************************
  Messages
 ****************************************************************************/

/* Start sending payload to ha->topic. It must not change until it's sent. */
static void publish_begin(const char* payload) {
    memset(&ha->publish, 0x00, sizeof(ha->publish));
    ha->publish.qos = MQTT_QOS_0;
    ha->publish.retain = 1;
    ha->publish.topic_name = ha->topic;
    ha->publish.buffer = (byte*)payload;
    ha->publish.total_len = strlen(payload);
    ha->publish.buffer_len = ha->publish.total_len;
    ha->publishing = true;
    ha->timer = millis();
}

/* Returns MQTT_CODE_CONTINUE until the whole packet is sent */
static int publish_continue(void) {
    int rc = MqttClient_Publish(&ha->client, &ha->publish);
    if (rc == MQTT_CODE_CONTINUE || rc == MQTT_CODE_PUB_CONTINUE) {     // PUB: there are more parts
        if (is_expired(ha->timer, MQTT_HA_OP_TIMEOUT_MS)) { rc = MQTT_CODE_ERROR_TIMEOUT; }
        else { return MQTT_CODE_CONTINUE; }
    }
    ha->publishing = false;
    return rc;
}

/* Write discovery message; extra is an additional part of JSON. Works like snprintf(). */
static int print_discovery(char* dst, size_t dst_size, const mqtt_ha_entity_t* entity, const char* extra) {
    return snprintf(dst, dst_size,
        "{\"~\":\"etherplayer/%s\",%s%s,\"uniq_id\":\"%s_%s\",\"avty_t\":\"~/status\","
        "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Internet Radio\",\"mdl\":\"EtherPlayer\"}}",
        ha->id, entity->config, extra, ha->id, entity->object, ha->id);
}

/* Station name as content of a JSON string. The same form is used in the list, in
   the state and for searching, as Home Assistant requires them to be identical. */
static void escape_station_name(char* dst, const char* name) {
    char trimmed[STREAM_NAME_LEN+1];
    snprintf(trimmed, sizeof(trimmed), "%s", name);
    json_escape(dst, MQTT_HA_ESCAPED_NAME_SIZE, trim(trimmed));
}

typedef struct {
    char* buf;                  // NULL: only calculate the size
    size_t len;
} station_list_t;

static bool add_station(uint16_t id, const char* name, void* context) {
    station_list_t* list = (station_list_t*)context;
    char escaped[MQTT_HA_ESCAPED_NAME_SIZE];
    escape_station_name(escaped, name);
    size_t len = strlen(escaped);
    if (len == 0) { return true; }
    if (list->len + len + 3 > MQTT_HA_STATIONS_MAX_SIZE) {
        if (list->buf != NULL) { SYS_CONSOLE_PRINT("MQTT: too many stations, list ends before %u\r\n", id); }
        return false;
    }
    if (list->buf != NULL) { sprintf(&list->buf[list->len], "%s\"%s\"", (list->len > 0) ? "," : "", escaped); }
    list->len += len + ((list->len > 0) ? 3 : 2);
    return true;
}

/* Discovery message with all station names, in a buffer allocated for that time */
static bool prepare_stations(const mqtt_ha_entity_t* entity) {
    static const char ops_begin[] = ",\"ops\":[";
    station_list_t list = { .buf = NULL, .len = 0 };

    if (!stream_list_for_each(add_station, &list) || list.len == 0) { return false; }
    int message_len = print_discovery(NULL, 0, entity, "");
    size_t extra_size = sizeof(ops_begin) - 1 + list.len + 2;       // with "]" and null
    size_t size = message_len + extra_size;
    char* extra = (char*)safe_malloc(extra_size);
    ha->stations_payload = (char*)safe_malloc(size);
    bool result = false;
    if (extra != NULL && ha->stations_payload != NULL) {
        size_t expected_len = list.len;
        strcpy(extra, ops_begin);
        list.buf = &extra[sizeof(ops_begin) - 1];
        list.len = 0;
        // The file is read again, it can't be longer than before unless the drive was changed
        if (stream_list_for_each(add_station, &list) && list.len == expected_len) {
            strcat(extra, "]");
            print_discovery(ha->stations_payload, size, entity, extra);
            result = true;
        }
    }
    else {
        SYS_CONSOLE_PRINT("MQTT: not enough memory for the list of stations\r\n");
    }
    safe_free(extra);
    if (!result) { free_stations(); }
    return result;
}

/* Returns the message for ha->topic or NULL if the entity has to be skipped */
static const char* prepare_discovery(uint8_t index) {
    const mqtt_ha_entity_t* entity = &entities[index];
    snprintf(ha->topic, sizeof(ha->topic), "homeassistant/%s/%s/%s/config", entity->component, ha->id, entity->object);
    if (strcmp(entity->object, "station") == 0) {
        return prepare_stations(entity) ? ha->stations_payload : NULL;
    }
    int len = print_discovery(ha->payload, sizeof(ha->payload), entity, "");
    return (len > 0 && len < (int)sizeof(ha->payload)) ? ha->payload : NULL;
}

static bool remember_station(uint16_t id, const char* name, void* context) {
    if (id != ha->station_id) { return true; }
    escape_station_name(ha->station, name);
    return false;
}

/* The list is read only when the station changes */
static void update_station(void) {
    uint16_t id = VS1053_getCurrentStreamId();
    if (id == ha->station_id) { return; }
    ha->station_id = id;
    ha->station[0] = '\0';
    if (id != 0) { stream_list_for_each(remember_station, NULL); }
}

static void add_text(const char* key, const char* text) {
    size_t len = strlen(ha->payload);
    len += snprintf(&ha->payload[len], sizeof(ha->payload) - len, ",\"%s\":\"", key);
    json_escape(&ha->payload[len], sizeof(ha->payload) - len, text);
    strcat(ha->payload, "\"");
}

static const char* const am_mode_names[] = {"AM", "LSB", "USB"};      // radio_am_mode_t

static bool is_radio_selected(radio_band_t band) {
    return (VS1053_isLineInActive() || VS1053_isRadioInterrupted()) && radio_screen_get_band() == band;
}

/* null makes Home Assistant show "unknown" */
static void prepare_player_state(void) {
    bool fm = is_radio_selected(RADIO_BAND_FM);
    bool am = is_radio_selected(RADIO_BAND_AM);
    uint32_t freq = radio_screen_get_frequency();
    char fm_freq[16] = "null";
    char am_freq[16] = "null";
    if (freq != 0 && fm) { snprintf(fm_freq, sizeof(fm_freq), "%u.%u", (unsigned)(freq / 100u), (unsigned)((freq % 100u) / 10u)); }
    if (freq != 0 && am) { snprintf(am_freq, sizeof(am_freq), "%u.%02u", (unsigned)(freq / 100u), (unsigned)(freq % 100u)); }
    bool has_station = (ha->station[0] != '\0');
    const char* quote = has_station ? "\"" : "";

    snprintf(ha->topic, sizeof(ha->topic), "etherplayer/%s/state", ha->id);
    snprintf(ha->payload, sizeof(ha->payload),
        "{\"state\":\"%s\",\"volume\":%u,\"loop\":\"%s\",\"fm\":\"%s\",\"freq\":%s,\"am\":\"%s\",\"am_freq\":%s,\"am_mode\":\"%s\",\"station\":%s%s%s",
        get_player_state(), VS1053_getVolume(), VS1053_getLoop() ? "ON" : "OFF", fm ? "ON" : "OFF", fm_freq,
        am ? "ON" : "OFF", am_freq, am_mode_names[radio_screen_get_am_mode()],
        quote, has_station ? ha->station : "null", quote);
    add_text("title", mediainfo_title_get());
    add_text("artist", mediainfo_artist_get());
    add_text("rds_name", fm ? rds_get_name() : "");
    add_text("rds_text", fm ? rds_get_text() : "");
    strcat(ha->payload, "}");
}

typedef struct {
    char name[MQTT_HA_ESCAPED_NAME_SIZE];
    uint16_t id;                // 0 if not found
} station_search_t;

static bool compare_station(uint16_t id, const char* name, void* context) {
    station_search_t* search = (station_search_t*)context;
    char escaped[MQTT_HA_ESCAPED_NAME_SIZE];
    escape_station_name(escaped, name);
    if (strcmp(escaped, search->name) != 0) { return true; }
    search->id = id;
    return false;
}

static void play_station(const char* name) {
    station_search_t search = { .id = 0 };
    escape_station_name(search.name, name);
    if (search.name[0] != '\0') { stream_list_for_each(compare_station, &search); }
    if (search.id != 0) { VS1053_send_cmd_thread_safe(VS_MSG_PLAY_STREAM_BY_ID, search.id); }
    else { SYS_CONSOLE_PRINT("MQTT: no such station\r\n"); }
}

/* "98.4" -> 9840. Returns 0 if it's not a number or it's too big. Digits after the second
   decimal place are ignored. */
static uint32_t parse_frequency(const char* str) {
    uint32_t freq = 0;
    int decimals = -1;          // digits after the point, -1: no point yet
    if (*str < '0' || *str > '9') { return 0; }
    for (; *str; str++) {
        if (*str == '.' && decimals < 0) { decimals = 0; continue; }
        if (*str < '0' || *str > '9') { return 0; }
        if (decimals >= 2) { continue; }
        freq = freq * 10 + (*str - '0');
        if (freq > MQTT_HA_FREQ_MAX) { return 0; }
        if (decimals >= 0) { decimals++; }
    }
    for (; decimals < 2; decimals++) {
        if (decimals < 0) { decimals = 0; }
        freq *= 10;
    }
    return (freq <= MQTT_HA_FREQ_MAX) ? freq : 0;
}

/* "<address>" or "<volume> <address>" */
static void play_announcement(const char* value) {
    uint8_t volume = 0;
    if (*value >= '0' && *value <= '9') {
        char* end;
        long number = strtol(value, &end, 10);
        if (*end != ' ' || number < 1 || number > 100) {
            SYS_CONSOLE_PRINT("MQTT: wrong announcement volume\r\n");
            return;
        }
        volume = (uint8_t)number;
        value = end + 1;
    }
    if (strncmp(value, "http://", 7) != 0) {
        SYS_CONSOLE_PRINT("MQTT: announcement has to be an http:// address\r\n");
        return;
    }
    VS1053_send_announcement_thread_safe(value, volume);
}

static void control_radio(radio_band_t band, const char* value) {
    if (strcmp(value, "ON") == 0) {
        if (!radio_screen_is_on(band)) { radio_screen_start_band(band); }
    }
    else if (strcmp(value, "OFF") == 0) {
        if (is_radio_selected(band)) { VS1053_send_cmd_thread_safe(VS_MSG_STOP, 0); }
    }
    else if (strcmp(value, "up") == 0) { radio_screen_remote_seek(band, true); }
    else if (strcmp(value, "down") == 0) { radio_screen_remote_seek(band, false); }
}

static void select_am_mode(const char* name) {
    for (size_t i = 0; i < sizeof(am_mode_names)/sizeof(am_mode_names[0]); i++) {
        if (strcmp(name, am_mode_names[i]) == 0) {
            radio_screen_set_am_mode((radio_am_mode_t)i);
            return;
        }
    }
}

static void tune_radio(radio_band_t band, uint32_t freq) {
    if (!radio_screen_remote_tune(band, freq)) { SYS_CONSOLE_PRINT("MQTT: wrong frequency\r\n"); }
}

static void execute_command(const char* command, const char* value) {
    SYS_CONSOLE_PRINT("MQTT: command %s, value %s\r\n", command, value);
    if (strcmp(command, "player") == 0) {
        if (strcmp(value, "stop") == 0) { VS1053_send_cmd_thread_safe(VS_MSG_STOP, 0); }
        else if (strcmp(value, "next") == 0) { VS1053_send_cmd_thread_safe(VS_MSG_NEXT, 0); }
        else if (strcmp(value, "prev") == 0) { VS1053_send_cmd_thread_safe(VS_MSG_PREV, 0); }
    }
    else if (strcmp(command, "volume") == 0) {
        long volume = strtol(value, NULL, 10);
        if (volume >= 1 && volume <= 100) { VS1053_send_cmd_thread_safe(VS_MSG_SET_VOL, (uint32_t)volume); }
    }
    else if (strcmp(command, "loop") == 0) {
        if (strcmp(value, "ON") == 0) { VS1053_send_cmd_thread_safe(VS_MSG_LOOP, 1); }
        else if (strcmp(value, "OFF") == 0) { VS1053_send_cmd_thread_safe(VS_MSG_LOOP, 0); }
    }
    else if (strcmp(command, "station") == 0) {
        play_station(value);
    }
    else if (strcmp(command, "fm") == 0) {
        control_radio(RADIO_BAND_FM, value);
    }
    else if (strcmp(command, "announce") == 0) {
        play_announcement(value);
    }
    else if (strcmp(command, "freq") == 0) {
        tune_radio(RADIO_BAND_FM, parse_frequency(value));          // in 10 kHz
    }
    else if (strcmp(command, "am") == 0) {
        control_radio(RADIO_BAND_AM, value);
    }
    else if (strcmp(command, "am_freq") == 0) {
        tune_radio(RADIO_BAND_AM, parse_frequency(value));          // in 10 Hz
    }
    else if (strcmp(command, "am_mode") == 0) {
        select_am_mode(value);
    }
}

/* Called by wolfMQTT. Topic is not null terminated and valid only if msg_new is set.
   The command is only stored here: executing it may need a lot of stack. */
static int message_received(MqttClient* client, MqttMessage* message, byte msg_new, byte msg_done) {
    // All commands are short, ignore anything that comes in parts. Retained
    // commands are old ones, they would be executed again after every reconnect.
    if (!msg_new || !msg_done || message->retain) { return MQTT_CODE_SUCCESS; }

    // Only etherplayer/<id>/cmd/... topics are subscribed
    size_t command_len = 0;
    while (command_len < message->topic_name_len &&
           message->topic_name[message->topic_name_len - command_len - 1] != '/') { command_len++; }
    if (command_len >= sizeof(ha->command) || message->buffer_len >= sizeof(ha->value)) { return MQTT_CODE_SUCCESS; }

    memcpy(ha->command, &message->topic_name[message->topic_name_len - command_len], command_len);
    ha->command[command_len] = '\0';
    memcpy(ha->value, message->buffer, message->buffer_len);
    ha->value[message->buffer_len] = '\0';
    ha->command_pending = true;
    return MQTT_CODE_SUCCESS;
}

/****************************************************************************
  Connection
 ****************************************************************************/
static void prepare_client(void) {
    memset(&ha->net, 0x00, sizeof(ha->net));
    ha->net.connect = net_connect;
    ha->net.read = net_read;
    ha->net.write = net_write;
    ha->net.disconnect = net_disconnect;
    MqttClient_Init(&ha->client, &ha->net, message_received, ha->tx_buf, sizeof(ha->tx_buf),
        ha->rx_buf, sizeof(ha->rx_buf), MQTT_HA_OP_TIMEOUT_MS);

    static const char offline[] = "offline";
    memset(&ha->will, 0x00, sizeof(ha->will));
    ha->will.qos = MQTT_QOS_0;
    ha->will.retain = 1;
    ha->will.topic_name = ha->status_topic;
    ha->will.buffer = (byte*)offline;
    ha->will.total_len = sizeof(offline) - 1;
    ha->will.buffer_len = ha->will.total_len;

    memset(&ha->connect, 0x00, sizeof(ha->connect));
    ha->connect.keep_alive_sec = MQTT_HA_KEEP_ALIVE_SEC;
    ha->connect.clean_session = 1;
    ha->connect.client_id = ha->id;
    ha->connect.enable_lwt = 1;
    ha->connect.lwt_msg = &ha->will;
    if (ha->user[0] != '\0') {
        ha->connect.username = ha->user;
        ha->connect.password = ha->password;
    }

    memset(&ha->subscribe, 0x00, sizeof(ha->subscribe));
    memset(ha->subscribe_topics, 0x00, sizeof(ha->subscribe_topics));
    ha->subscribe.packet_id = 1;
    ha->subscribe.topic_count = COMMANDS_NO;
    ha->subscribe.topics = ha->subscribe_topics;
    // Payload buffer isn't used until discovery, keep the topics there
    for (size_t i = 0; i < COMMANDS_NO; i++) {
        char* topic = &ha->payload[i * MQTT_HA_TOPIC_SIZE];
        snprintf(topic, MQTT_HA_TOPIC_SIZE, "etherplayer/%s/cmd/%s", ha->id, commands[i]);
        ha->subscribe_topics[i].topic_filter = topic;
        ha->subscribe_topics[i].qos = MQTT_QOS_0;
    }

    memset(&ha->ping, 0x00, sizeof(ha->ping));
    ha->op = MQTT_HA_OP_RECEIVE;
    ha->publishing = false;
    ha->state_known = false;
    ha->discovery_index = 0;
    ha->command_pending = false;
    ha->station_id = 0;         // the list may have been changed
    ha->station[0] = '\0';
}

/* Connected and announced: exchange messages. Only one operation at a time. */
static void handle_running(void) {
    int rc;

    if (ha->op == MQTT_HA_OP_RECEIVE) {
        // Ping reads its response using a different context, so it must not start
        // in the middle of a received packet
        bool packet_pending = (ha->client.msg.stat.read != MQTT_MSG_BEGIN);
        if (!packet_pending) { ha->timer = millis(); }

        if (!packet_pending && is_expired(ha->ping_timer, MQTT_HA_PING_PERIOD_MS)) {
            ha->ping_timer = millis();
            ha->op = MQTT_HA_OP_PING;
        }
        else if (!packet_pending && is_expired(ha->state_timer, MQTT_HA_STATE_PERIOD_MS)) {
            ha->state_timer = millis();
            update_station();
            prepare_player_state();
            uint32_t hash = hash_string(ha->payload);
            if (!ha->state_known || hash != ha->state_hash) {
                ha->state_known = true;
                ha->state_hash = hash;
                publish_begin(ha->payload);
                ha->op = MQTT_HA_OP_PUBLISH_STATE;
            }
        }
    }

    switch (ha->op) {
        case MQTT_HA_OP_PUBLISH_STATE:
            rc = publish_continue();
            break;
        case MQTT_HA_OP_PING:
            rc = MqttClient_Ping_ex(&ha->client, &ha->ping);
            break;
        default:
            rc = MqttClient_WaitMessage(&ha->client, MQTT_HA_OP_TIMEOUT_MS);
            break;
    }

    if (ha->command_pending) {
        uint32_t start = millis();
        execute_command(ha->command, ha->value);
        ha->command_pending = false;
        ha->timer += millis() - start;      // starting the tuner takes a while, don't blame the broker
    }

    if (rc == MQTT_CODE_SUCCESS) {
        ha->op = MQTT_HA_OP_RECEIVE;
        ha->timer = millis();
    }
    else if (rc != MQTT_CODE_CONTINUE) {
        connection_lost("connection lost", rc);
    }
    else if (is_expired(ha->timer, MQTT_HA_OP_TIMEOUT_MS)) {
        connection_lost("broker doesn't respond", rc);
    }
}

void mqtt_ha_handle(void) {
    int rc;

    if (ha == NULL) { return; }

    switch (ha->state) {
        case MQTT_HA_WAIT_RETRY:
            if (is_expired(ha->timer, ha->retry_delay)) {
                ha->retry_delay *= 2;
                if (ha->retry_delay > MQTT_HA_RETRY_MAX_MS) { ha->retry_delay = MQTT_HA_RETRY_MAX_MS; }
                set_state(MQTT_HA_DNS_BEGIN);
            }
            break;

        case MQTT_HA_DNS_BEGIN:
            rc = TCPIP_DNS_Resolve(ha->host, TCPIP_DNS_TYPE_A);
            if (rc < 0) {
                connection_lost("can't resolve broker name", rc);
            }
            else if (rc == TCPIP_DNS_RES_NAME_IS_IPADDRESS) {
                if (TCPIP_Helper_StringToIPAddress(ha->host, &ha->address.v4Add)) { set_state(MQTT_HA_SOCKET_OPEN); }
                else { connection_lost("wrong broker address", 0); }
            }
            else {
                set_state(MQTT_HA_DNS_WAIT);
            }
            break;

        case MQTT_HA_DNS_WAIT:
            rc = TCPIP_DNS_IsResolved(ha->host, &ha->address, IP_ADDRESS_TYPE_IPV4);
            if (rc == TCPIP_DNS_RES_OK) { set_state(MQTT_HA_SOCKET_OPEN); }
            else if (rc < 0 || is_expired(ha->timer, MQTT_HA_OP_TIMEOUT_MS)) {
                TCPIP_DNS_RemoveEntry(ha->host);
                connection_lost("can't resolve broker name", rc);
            }
            break;

        case MQTT_HA_SOCKET_OPEN:
            ha->socket = TCPIP_TCP_ClientOpen(IP_ADDRESS_TYPE_IPV4, ha->port, &ha->address);
            if (ha->socket == INVALID_SOCKET) { connection_lost("no free socket", 0); }
            else { set_state(MQTT_HA_SOCKET_WAIT); }
            break;

        case MQTT_HA_SOCKET_WAIT:
            if (TCPIP_TCP_IsConnected(ha->socket)) {
                TCPIP_TCP_WasReset(ha->socket);     // clear the flag
                prepare_client();
                set_state(MQTT_HA_CONNECT);
            }
            else if (is_expired(ha->timer, MQTT_HA_OP_TIMEOUT_MS)) {
                connection_lost("can't connect to broker", 0);
            }
            break;

        case MQTT_HA_CONNECT:
            rc = MqttClient_Connect(&ha->client, &ha->connect);
            if (rc == MQTT_CODE_SUCCESS && ha->connect.ack.return_code != MQTT_CONNECT_ACK_CODE_ACCEPTED) {
                connection_lost("broker refused connection, check user and password", ha->connect.ack.return_code);
            }
            else if (rc == MQTT_CODE_SUCCESS) {
                set_state(MQTT_HA_SUBSCRIBE);
            }
            else if (rc != MQTT_CODE_CONTINUE || is_expired(ha->timer, MQTT_HA_OP_TIMEOUT_MS)) {
                connection_lost("MQTT connect failed", rc);
            }
            break;

        case MQTT_HA_SUBSCRIBE:
            rc = MqttClient_Subscribe(&ha->client, &ha->subscribe);
            if (rc == MQTT_CODE_SUCCESS) {
                for (size_t i = 0; i < COMMANDS_NO; i++) {
                    if (ha->subscribe_topics[i].return_code > MQTT_QOS_2) {
                        // State is still reported, so go on
                        SYS_CONSOLE_PRINT("MQTT: broker refused subscription of %s\r\n", commands[i]);
                    }
                }
                set_state(MQTT_HA_DISCOVERY);
            }
            else if (rc != MQTT_CODE_CONTINUE || is_expired(ha->timer, MQTT_HA_OP_TIMEOUT_MS)) {
                connection_lost("MQTT subscribe failed", rc);
            }
            break;

        case MQTT_HA_DISCOVERY:
            if (!ha->publishing) {
                const char* message = prepare_discovery(ha->discovery_index);
                if (message == NULL) {
                    SYS_CONSOLE_PRINT("MQTT: %s is not available\r\n", entities[ha->discovery_index].object);
                    if (++ha->discovery_index >= ENTITIES_NO) { set_state(MQTT_HA_ONLINE); }
                    break;
                }
                publish_begin(message);
            }
            rc = publish_continue();
            if (rc == MQTT_CODE_SUCCESS) {
                free_stations();
                if (++ha->discovery_index >= ENTITIES_NO) { set_state(MQTT_HA_ONLINE); }
            }
            else if (rc != MQTT_CODE_CONTINUE) { connection_lost("can't send discovery", rc); }
            break;

        case MQTT_HA_ONLINE:
            if (!ha->publishing) {
                strcpy(ha->topic, ha->status_topic);
                strcpy(ha->payload, "online");
                publish_begin(ha->payload);
            }
            rc = publish_continue();
            if (rc == MQTT_CODE_SUCCESS) {
                ha->retry_delay = MQTT_HA_RETRY_MIN_MS;
                ha->ping_timer = millis();
                ha->state_timer = millis() - MQTT_HA_STATE_PERIOD_MS;   // send player state at once
                set_state(MQTT_HA_RUN);
                SYS_CONSOLE_PRINT("MQTT: connected to %s, largest free heap block: %u\r\n", ha->host, (unsigned int)heap_largest_free_block());
            }
            else if (rc != MQTT_CODE_CONTINUE) { connection_lost("can't send status", rc); }
            break;

        case MQTT_HA_RUN:
            handle_running();
            break;
    }
}

/****************************************************************************
  Configuration
 ****************************************************************************/
static void set_option(char* dst, size_t dst_size, const char* key, const char* value) {
    if (strlen(value) >= dst_size) {
        SYS_CONSOLE_PRINT("MQTT: value of %s is too long\r\n", key);
        return;
    }
    strcpy(dst, value);
}

/* Lines "key=value"; empty lines and lines starting with # are ignored */
static bool read_config(void) {
    char line[128];
    SYS_FS_HANDLE file = SYS_FS_FileOpen(MQTT_CONFIG_PATH, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) { return false; }

    while (SYS_FS_FileStringGet(file, line, sizeof(line)) == SYS_FS_RES_SUCCESS) {
        char* key = line;
        if (strncmp(key, "\xEF\xBB\xBF", 3) == 0) { key += 3; }     // UTF-8 BOM
        key = trim(key);
        char* value = strchr(key, '=');
        if (*key == '#' || value == NULL) { continue; }
        *value++ = '\0';
        key = trim(key);
        value = trim(value);
        if (strcmp(key, "host") == 0) { set_option(ha->host, sizeof(ha->host), key, value); }
        else if (strcmp(key, "user") == 0) { set_option(ha->user, sizeof(ha->user), key, value); }
        else if (strcmp(key, "password") == 0) { set_option(ha->password, sizeof(ha->password), key, value); }
        else if (strcmp(key, "port") == 0) {
            long port = strtol(value, NULL, 10);
            if (port > 0 && port <= 65535) { ha->port = (uint16_t)port; }
            else { SYS_CONSOLE_PRINT("MQTT: wrong port\r\n"); }
        }
        else { SYS_CONSOLE_PRINT("MQTT: unknown option %s\r\n", key); }
    }
    SYS_FS_FileClose(file);
    return ha->host[0] != '\0';
}

void mqtt_ha_init(void) {
    if (ha != NULL) { return; }

    SYS_CONSOLE_PRINT("MQTT: largest free heap block: %u, needed: %u\r\n", (unsigned int)heap_largest_free_block(), (unsigned int)sizeof(mqtt_ha_t));
    ha = (mqtt_ha_t*)safe_calloc(1, sizeof(mqtt_ha_t));
    if (ha == NULL) {
        SYS_CONSOLE_PRINT("MQTT: not enough memory\r\n");
        return;
    }
    ha->socket = INVALID_SOCKET;
    ha->port = 1883;
    ha->retry_delay = MQTT_HA_RETRY_MIN_MS;

    const uint8_t* mac = TCPIP_STACK_NetAddressMac(TCPIP_STACK_IndexToNet(0));
    if (mac == NULL || !read_config()) {
        SYS_CONSOLE_PRINT("MQTT: disabled, no broker in %s\r\n", MQTT_CONFIG_PATH);
        safe_free(ha);
        ha = NULL;
        return;
    }
    snprintf(ha->id, sizeof(ha->id), "ep_%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(ha->status_topic, sizeof(ha->status_topic), "etherplayer/%s/status", ha->id);
    set_state(MQTT_HA_WAIT_RETRY);      // gives DHCP some time
}
