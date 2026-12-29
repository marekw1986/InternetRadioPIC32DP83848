#include <stdio.h>
#include <string.h>
#include "definitions.h"
#include "tcpip/tcpip.h"
#include "tcpip/sntp.h"
#include "common.h"
#include "json.h"
#include "settings.h"

#define FILE_MAX_SIZE           2048
#define NETWORK_CHECK_MS        2000
#define DEFAULT_TIMEZONE        60          // minutes
#define DEFAULT_DST             true
#define DEFAULT_MQTT_PORT       1883
#define DEFAULT_MQTT_PREFIX     "etherplayer"

typedef enum {
    NETWORK_IDLE = 0,
    NETWORK_SET,
    NETWORK_CHECK
} network_state_t;

static settings_t settings;
static const char* source = "default values";
static network_state_t network_state = NETWORK_IDLE;
static uint32_t network_timer;
static bool ntp_pending = false;

/****************************************************************************
  Reading values
 ****************************************************************************/
static bool parse_ip(const char* str, uint8_t* ip) {
    uint8_t result[4];
    int i;
    for (i = 0; i < 4; i++) {
        unsigned int octet = 0;
        int digits = 0;
        while (*str >= '0' && *str <= '9') {
            octet = octet * 10 + (unsigned int)(*str++ - '0');
            if (++digits > 3) { return false; }
        }
        if (digits == 0 || octet > 255) { return false; }
        if (*str++ != ((i < 3) ? '.' : '\0')) { return false; }
        result[i] = (uint8_t)octet;
    }
    memcpy(ip, result, sizeof(result));
    return true;
}

static uint32_t ip_to_int(const uint8_t* ip) {
    return ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) | ((uint32_t)ip[2] << 8) | ip[3];
}

static bool wrong_value(const char* name) {
    SYS_CONSOLE_PRINT("Config: wrong value of %s\r\n", name);
    return false;
}

static void unknown_option(const char* section, const char* key) {
    SYS_CONSOLE_PRINT("Config: unknown option %s%s\r\n", section, key);
}

/* Read functions leave the previous value if the new one is wrong */

static bool read_string(const char* value, const char* name, char* dst, size_t dst_size) {
    char tmp[65];
    if (dst_size > sizeof(tmp)) { dst_size = sizeof(tmp); }
    if (!json_get_string(value, tmp, dst_size)) { return wrong_value(name); }
    strcpy(dst, tmp);
    return true;
}

static bool read_ip(const char* value, const char* name, uint8_t* dst) {
    char tmp[16];
    if (!json_get_string(value, tmp, sizeof(tmp)) || !parse_ip(tmp, dst)) { return wrong_value(name); }
    return true;
}

static bool read_dns(const char* value, uint8_t dns[2][4]) {
    static const char name[] = "network.dns";
    uint8_t result[2][4] = {{0}};
    json_iterator_t it;
    const char* element;
    char key[1];
    int count = 0;

    if (*value == '"') {
        if (!read_ip(value, name, result[0])) { return false; }
    }
    else if (*value == '[') {
        json_begin(&it, value);
        while (json_next(&it, key, sizeof(key), &element)) {
            if (count == 2) { return wrong_value(name); }
            if (!read_ip(element, name, result[count++])) { return false; }
        }
    }
    else { return wrong_value(name); }
    memcpy(dns, result, sizeof(result));
    return true;
}

/* Addresses make sense only together */
static bool addresses_correct(const settings_t* s) {
    uint32_t ip = ip_to_int(s->ip);
    uint32_t mask = ip_to_int(s->netmask);
    uint32_t gateway = ip_to_int(s->gateway);
    uint32_t host_bits = ~mask;

    if (host_bits < 3 || (host_bits & (host_bits + 1)) != 0 || mask == 0) { return wrong_value("network.netmask"); }
    if (s->ip[0] == 0 || s->ip[0] == 127 || s->ip[0] >= 224 ||
        (ip & host_bits) == 0 || (ip & host_bits) == host_bits) { return wrong_value("network.ip"); }
    if (gateway != 0 && (gateway == ip || ((gateway ^ ip) & mask) != 0)) {
        SYS_CONSOLE_PRINT("Config: network.gateway must be another address in the same network\r\n");
        return false;
    }
    return true;
}

static bool read_network(const char* section, settings_t* s) {
    json_iterator_t it;
    const char* value;
    char key[16];
    bool address_set = false;
    bool dns_set = false;
    bool ok = true;

    if (*section != '{') { return wrong_value("network"); }
    json_begin(&it, section);
    while (json_next(&it, key, sizeof(key), &value)) {
        if (*value == 'n') { continue; }        // null: not set
        if (strcmp(key, "dhcp") == 0) {
            if (!json_get_bool(value, &s->dhcp)) { ok = wrong_value("network.dhcp"); }
        }
        else if (strcmp(key, "ip") == 0) { ok &= read_ip(value, "network.ip", s->ip); }
        else if (strcmp(key, "netmask") == 0) { ok &= read_ip(value, "network.netmask", s->netmask); }
        else if (strcmp(key, "gateway") == 0) { ok &= read_ip(value, "network.gateway", s->gateway); }
        else if (strcmp(key, "dns") == 0) {
            dns_set = true;
            ok &= read_dns(value, s->dns);
        }
        else { unknown_option("network.", key); }
        if (strcmp(key, "dhcp") != 0) { address_set = true; }
    }
    if (!dns_set) { memcpy(s->dns[0], s->gateway, sizeof(s->dns[0])); }
    if (ok && s->dhcp && address_set) { SYS_CONSOLE_PRINT("Config: DHCP is on, addresses are ignored\r\n"); }
    if (ok && !s->dhcp) { ok = addresses_correct(s); }
    if (!ok) {
        SYS_CONSOLE_PRINT("Config: wrong network settings, DHCP is used\r\n");
        s->dhcp = true;
    }
    return ok;
}

/* Prefix of MQTT topics, e.g. home/livingroom. Slashes around it are removed. */
static bool read_mqtt_prefix(const char* value, char* dst) {
    static const char name[] = "mqtt.prefix";
    char tmp[65];
    const char* begin = tmp;

    if (!json_get_string(value, tmp, sizeof(tmp))) { return wrong_value(name); }
    while (*begin == '/') { begin++; }
    size_t len = strlen(begin);
    while (len > 0 && begin[len-1] == '/') { len--; }
    /* Topics starting with $ are reserved for the broker */
    if (len == 0 || len > SETTINGS_MQTT_PREFIX_LEN || *begin == '$') { return wrong_value(name); }
    for (size_t i = 0; i < len; i++) {
        /* Wildcards, and characters that would need escaping in discovery messages */
        if (begin[i] < ' ' || begin[i] > '~' || strchr("+#\"\\", begin[i]) != NULL) { return wrong_value(name); }
    }
    memcpy(dst, begin, len);
    dst[len] = '\0';
    return true;
}

static bool read_mqtt(const char* section, settings_t* s) {
    json_iterator_t it;
    const char* value;
    char key[16];
    long number;
    bool ok = true;

    if (*section != '{') { return wrong_value("mqtt"); }
    json_begin(&it, section);
    while (json_next(&it, key, sizeof(key), &value)) {
        if (*value == 'n') { continue; }
        if (strcmp(key, "host") == 0) { ok &= read_string(value, "mqtt.host", s->mqtt.host, sizeof(s->mqtt.host)); }
        else if (strcmp(key, "user") == 0) { ok &= read_string(value, "mqtt.user", s->mqtt.user, sizeof(s->mqtt.user)); }
        else if (strcmp(key, "password") == 0) { ok &= read_string(value, "mqtt.password", s->mqtt.password, sizeof(s->mqtt.password)); }
        else if (strcmp(key, "prefix") == 0) { ok &= read_mqtt_prefix(value, s->mqtt.prefix); }
        else if (strcmp(key, "port") == 0) {
            if (json_get_hundredths(value, &number) && number % 100 == 0 && number >= 100 && number <= 6553500) {
                s->mqtt.port = (uint16_t)(number / 100);
            }
            else { ok = wrong_value("mqtt.port"); }
        }
        else { unknown_option("mqtt.", key); }
    }
    if (s->mqtt.host[0] == '\0') {
        SYS_CONSOLE_PRINT("Config: mqtt.host is required\r\n");
        ok = false;
    }
    return ok;
}

static void set_defaults(settings_t* s) {
    memset(s, 0, sizeof(*s));
    s->dhcp = true;
    parse_ip(TCPIP_NETWORK_DEFAULT_IP_ADDRESS_IDX0, s->ip);
    parse_ip(TCPIP_NETWORK_DEFAULT_IP_MASK_IDX0, s->netmask);
    parse_ip(TCPIP_NETWORK_DEFAULT_GATEWAY_IDX0, s->gateway);
    parse_ip(TCPIP_NETWORK_DEFAULT_DNS_IDX0, s->dns[0]);
    strcpy(s->ntp, TCPIP_NTP_SERVER);
    s->timezone = DEFAULT_TIMEZONE;
    s->dst = DEFAULT_DST;
    s->mqtt.port = DEFAULT_MQTT_PORT;
    strcpy(s->mqtt.prefix, DEFAULT_MQTT_PREFIX);
}

/* Returns false if anything is wrong. Correct values are used also then. */
static bool parse(const char* text, settings_t* s) {
    json_iterator_t it;
    const char* value;
    char key[16];
    long number;
    bool ok = true;

    set_defaults(s);
    if (strncmp(text, "\xEF\xBB\xBF", 3) == 0) { text += 3; }       // UTF-8 BOM
    if (!json_is_object(text)) {
        SYS_CONSOLE_PRINT("Config: the file isn't correct JSON\r\n");
        return false;
    }
    json_begin(&it, text);
    while (json_next(&it, key, sizeof(key), &value)) {
        if (*value == 'n') { continue; }
        if (strcmp(key, "network") == 0) { ok &= read_network(value, s); }
        else if (strcmp(key, "mqtt") == 0) { ok &= read_mqtt(value, s); }
        else if (strcmp(key, "ntp") == 0) {
            ok &= read_string(value, "ntp", s->ntp, sizeof(s->ntp));
            if (s->ntp[0] == '\0') {
                strcpy(s->ntp, TCPIP_NTP_SERVER);
                ok = wrong_value("ntp");
            }
        }
        else if (strcmp(key, "timezone") == 0) {
            /* Hours, some countries use halves and quarters */
            if (json_get_hundredths(value, &number) && number >= -1200 && number <= 1400 && number % 25 == 0) {
                s->timezone = (int16_t)(number * 60 / 100);
            }
            else { ok = wrong_value("timezone"); }
        }
        else if (strcmp(key, "dst") == 0) {
            if (!json_get_bool(value, &s->dst)) { ok = wrong_value("dst"); }
        }
        else { unknown_option("", key); }
    }
    return ok;
}

/****************************************************************************
  Files
 ****************************************************************************/

/* Returned text has to be released with safe_free(). NULL if there is no file. */
static char* read_file(const char* path) {
    SYS_FS_HANDLE file = SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_READ);
    if (file == SYS_FS_HANDLE_INVALID) { return NULL; }

    char* text = (char*)safe_malloc(FILE_MAX_SIZE + 1);
    size_t len = (text != NULL) ? SYS_FS_FileRead(file, text, FILE_MAX_SIZE + 1) : (size_t)-1;
    SYS_FS_FileClose(file);
    if (len > FILE_MAX_SIZE) {      // also read error
        SYS_CONSOLE_PRINT("Config: can't read %s or it is larger than %d bytes\r\n", path, FILE_MAX_SIZE);
        safe_free(text);
        return NULL;
    }
    text[len] = '\0';
    return text;
}

static bool write_file(const char* path, const char* text) {
    size_t len = strlen(text);
    SYS_FS_HANDLE file = SYS_FS_FileOpen(path, SYS_FS_FILE_OPEN_WRITE);
    if (file == SYS_FS_HANDLE_INVALID) { return false; }
    bool ok = (SYS_FS_FileWrite(file, text, len) == len);
    if (SYS_FS_FileClose(file) != SYS_FS_RES_SUCCESS) { ok = false; }
    return ok;
}

static bool is_same(const char* path, const char* text) {
    char* current = read_file(path);
    bool same = (current != NULL && strcmp(current, text) == 0);
    safe_free(current);
    return same;
}

void settings_load(bool flash_available) {
    char* text = flash_available ? read_file(CONFIG_PATH) : NULL;

    if (text != NULL) {
        (void)parse(text, &settings);
        source = CONFIG_PATH;
        safe_free(text);
    }
    SYS_CONSOLE_PRINT("Config: using %s\r\n", source);

    time_zone = -settings.timezone;
    daylight_saving = settings.dst;
    if (!settings.dhcp) { network_state = NETWORK_SET; }
    ntp_pending = (strcmp(settings.ntp, TCPIP_NTP_SERVER) != 0);
}

bool settings_import(void) {
    char* text = read_file(CONFIG_IMPORT_PATH);
    bool imported = false;
    if (text == NULL) { return false; }

    if (!is_same(CONFIG_PATH, text)) {
        settings_t* parsed = (settings_t*)safe_malloc(sizeof(settings_t));
        /* The flash contains settings that worked, so don't replace them with wrong ones */
        if (parsed == NULL || !parse(text, parsed)) {
            SYS_CONSOLE_PRINT("Config: %s is ignored\r\n", CONFIG_IMPORT_PATH);
        }
        /* The radio is restarted then, so the file has to be really there. Otherwise
           restarting would never end. */
        else if (write_file(CONFIG_PATH, text) && is_same(CONFIG_PATH, text)) {
            SYS_CONSOLE_PRINT("Config: copied from the SD card to the SPI flash\r\n");
            imported = true;
        }
        else { SYS_CONSOLE_PRINT("Config: can't write to the SPI flash\r\n"); }
        safe_free(parsed);
    }
    safe_free(text);
    return imported;
}

const settings_t* settings_get(void) {
    return &settings;
}

/****************************************************************************
  TCP/IP stack
 ****************************************************************************/
static IPV4_ADDR to_stack_address(const uint8_t* ip) {
    IPV4_ADDR address;
    memcpy(address.v, ip, sizeof(address.v));
    return address;
}

static void set_static_address(TCPIP_NET_HANDLE net) {
    IPV4_ADDR ip = to_stack_address(settings.ip);
    IPV4_ADDR netmask = to_stack_address(settings.netmask);
    IPV4_ADDR gateway = to_stack_address(settings.gateway);
    IPV4_ADDR dns1 = to_stack_address(settings.dns[0]);
    IPV4_ADDR dns2 = to_stack_address(settings.dns[1]);

    /* Stopping DHCP restores addresses from configuration.h */
    TCPIP_DHCP_Disable(net);
    if (!TCPIP_STACK_NetAddressSet(net, &ip, &netmask, true) ||
        !TCPIP_STACK_NetAddressGatewaySet(net, &gateway) ||
        !TCPIP_STACK_NetAddressDnsPrimarySet(net, &dns1) ||
        !TCPIP_STACK_NetAddressDnsSecondSet(net, &dns2)) {
        SYS_CONSOLE_PRINT("Config: can't set the IP address\r\n");
    }
}

void settings_handle(void) {
    TCPIP_NET_HANDLE net;

    if (network_state == NETWORK_IDLE && !ntp_pending) { return; }
    if (TCPIP_STACK_Status(sysObj.tcpip) != SYS_STATUS_READY) { return; }
    net = TCPIP_STACK_IndexToNet(0);

    if (network_state == NETWORK_SET) {
        set_static_address(net);
        network_timer = millis();
        network_state = NETWORK_CHECK;
    }
    else if (network_state == NETWORK_CHECK && (uint32_t)(millis() - network_timer) > NETWORK_CHECK_MS) {
        /* The TCP/IP task could have been just setting an address received from DHCP */
        bool correct = (TCPIP_STACK_NetAddress(net) == to_stack_address(settings.ip).Val);
        network_state = correct ? NETWORK_IDLE : NETWORK_SET;
    }

    /* It can't be changed while the stack is waiting for an answer from the server */
    if (ntp_pending && TCPIP_SNTP_ConnectionParamSet(0, IP_ADDRESS_TYPE_ANY, settings.ntp) == SNTP_RES_OK) {
        TCPIP_SNTP_ConnectionInitiate();
        ntp_pending = false;
    }
}

/****************************************************************************
  Console commands
 ****************************************************************************/
static void print_ip(const char* name, const uint8_t* ip) {
    SYS_CONSOLE_PRINT("%s: %d.%d.%d.%d\r\n", name, ip[0], ip[1], ip[2], ip[3]);
}

static void cmd_config(SYS_CMD_DEVICE_NODE* pCmdIO, int argc, char** argv) {
    int minutes = (settings.timezone < 0) ? -settings.timezone : settings.timezone;

    SYS_CONSOLE_PRINT("Source: %s\r\n", source);
    SYS_CONSOLE_PRINT("DHCP: %s\r\n", settings.dhcp ? "on" : "off");
    if (!settings.dhcp) {
        print_ip("IP", settings.ip);
        print_ip("Netmask", settings.netmask);
        print_ip("Gateway", settings.gateway);
        print_ip("DNS 1", settings.dns[0]);
        print_ip("DNS 2", settings.dns[1]);
    }
    vTaskDelay(pdMS_TO_TICKS(50));      // the UART buffer is only 512 bytes long
    SYS_CONSOLE_PRINT("NTP: %s\r\n", settings.ntp);
    SYS_CONSOLE_PRINT("Time zone: UTC%c%d:%02d, daylight saving %s\r\n", (settings.timezone < 0) ? '-' : '+',
                      minutes / 60, minutes % 60, settings.dst ? "on" : "off");
    if (settings.mqtt.host[0] == '\0') {
        SYS_CONSOLE_PRINT("MQTT: disabled\r\n");
        return;
    }
    SYS_CONSOLE_PRINT("MQTT: %s, port %d\r\n", settings.mqtt.host, settings.mqtt.port);
    SYS_CONSOLE_PRINT("MQTT user: %s, password: %s\r\n", settings.mqtt.user[0] ? settings.mqtt.user : "none",
                      settings.mqtt.password[0] ? "set" : "none");
    SYS_CONSOLE_PRINT("MQTT prefix: %s\r\n", settings.mqtt.prefix);
}

static void cmd_config_reset(SYS_CMD_DEVICE_NODE* pCmdIO, int argc, char** argv) {
    if (SYS_FS_FileDirectoryRemove(CONFIG_PATH) == SYS_FS_RES_SUCCESS) {
        SYS_CONSOLE_PRINT("Config: removed from the SPI flash, restart the radio\r\n");
        SYS_CONSOLE_PRINT("Remove %s too, or it will be copied again\r\n", CONFIG_IMPORT_PATH);
    }
    else { SYS_CONSOLE_PRINT("Config: can't remove %s, error %d\r\n", CONFIG_PATH, SYS_FS_Error()); }
}

void settings_init(void) {
    static const SYS_CMD_DESCRIPTOR commands[] = {
        {"config", (SYS_CMD_FNC)cmd_config, ": show settings"},
        {"configreset", (SYS_CMD_FNC)cmd_config_reset, ": remove settings from the SPI flash"},
    };
    set_defaults(&settings);
    if (!SYS_CMD_ADDGRP(commands, sizeof(commands)/sizeof(commands[0]), "config", ": settings")) {
        SYS_CONSOLE_PRINT("Config: can't add console commands\r\n");
    }
}
