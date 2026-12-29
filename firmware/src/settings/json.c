#include <string.h>
#include "json.h"

#define MAX_DEPTH       8
#define MAX_INTEGER     1000000L

static const char* skip_spaces(const char* p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { p++; }
    return p;
}

static bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

static int hex_digit(char c) {
    if (is_digit(c)) { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

/* Value of the 4 digits after \u, -1 if they are not correct */
static long read_hex4(const char* p) {
    long value = 0;
    int i;
    for (i = 0; i < 4; i++) {
        int digit = hex_digit(p[i]);
        if (digit < 0) { return -1; }
        value = value * 16 + digit;
    }
    return value;
}

/* Skip functions return the first character after the skipped part, or NULL if it
   isn't correct. */

static const char* skip_string(const char* p) {
    if (*p++ != '"') { return NULL; }
    while (*p != '"') {
        if ((unsigned char)*p < ' ') { return NULL; }       // also the end of the text
        if (*p++ == '\\') {
            if (*p == 'u') {
                if (read_hex4(p + 1) < 0) { return NULL; }
                p += 5;
            }
            else if (*p != '\0' && strchr("\"\\/bfnrt", *p)) { p++; }
            else { return NULL; }
        }
    }
    return p + 1;
}

static const char* skip_digits(const char* p) {
    if (!is_digit(*p)) { return NULL; }
    while (is_digit(*p)) { p++; }
    return p;
}

static const char* skip_number(const char* p) {
    if (*p == '-') { p++; }
    if (*p == '0') { p++; }
    else if ((p = skip_digits(p)) == NULL) { return NULL; }
    if (*p == '.' && (p = skip_digits(p + 1)) == NULL) { return NULL; }
    if (*p == 'e' || *p == 'E') {
        p++;
        if (*p == '+' || *p == '-') { p++; }
        p = skip_digits(p);
    }
    return p;
}

static const char* skip_value(const char* p, int depth) {
    static const char* const words[] = {"true", "false", "null"};
    size_t i;

    if (*p == '"') { return skip_string(p); }
    if (*p == '{' || *p == '[') {
        bool object = (*p == '{');
        char end = object ? '}' : ']';
        if (depth == 0) { return NULL; }
        p = skip_spaces(p + 1);
        if (*p == end) { return p + 1; }
        while (1) {
            if (object) {
                if ((p = skip_string(p)) == NULL) { return NULL; }
                p = skip_spaces(p);
                if (*p++ != ':') { return NULL; }
                p = skip_spaces(p);
            }
            if ((p = skip_value(p, depth - 1)) == NULL) { return NULL; }
            p = skip_spaces(p);
            if (*p == end) { return p + 1; }
            if (*p++ != ',') { return NULL; }
            p = skip_spaces(p);
        }
    }
    for (i = 0; i < sizeof(words)/sizeof(words[0]); i++) {
        size_t len = strlen(words[i]);
        if (strncmp(p, words[i], len) == 0) { return p + len; }
    }
    return skip_number(p);
}

bool json_is_object(const char* text) {
    text = skip_spaces(text);
    if (*text != '{') { return false; }
    text = skip_value(text, MAX_DEPTH);
    return text != NULL && *skip_spaces(text) == '\0';
}

void json_begin(json_iterator_t* it, const char* container) {
    it->pos = skip_spaces(container);
    if (*it->pos == '{' || *it->pos == '[') { it->pos = skip_spaces(it->pos + 1); }
    else { it->pos = ""; }      // not a container, nothing to go through
}

bool json_next(json_iterator_t* it, char* key, size_t key_size, const char** value) {
    const char* p = it->pos;
    const char* start = p;

    if (key_size) { key[0] = '\0'; }
    if (*p == '}' || *p == ']' || *p == '\0') { return false; }
    /* A string followed by a colon is a key */
    if (*p == '"') {
        p = skip_spaces(skip_string(p));
        if (*p == ':') {
            if (!json_get_string(start, key, key_size) && key_size) { key[0] = '\0'; }
            start = skip_spaces(p + 1);
        }
    }
    *value = start;
    p = skip_spaces(skip_value(start, MAX_DEPTH));
    if (*p == ',') { p = skip_spaces(p + 1); }
    it->pos = p;
    return true;
}

static size_t encode_utf8(unsigned long code, char* dst) {
    if (code < 0x80) {
        dst[0] = (char)code;
        return 1;
    }
    if (code < 0x800) {
        dst[0] = (char)(0xC0 | (code >> 6));
        dst[1] = (char)(0x80 | (code & 0x3F));
        return 2;
    }
    if (code < 0x10000) {
        dst[0] = (char)(0xE0 | (code >> 12));
        dst[1] = (char)(0x80 | ((code >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (code & 0x3F));
        return 3;
    }
    dst[0] = (char)(0xF0 | (code >> 18));
    dst[1] = (char)(0x80 | ((code >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((code >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (code & 0x3F));
    return 4;
}

bool json_get_string(const char* p, char* dst, size_t dst_size) {
    static const char escapes[] = "bfnrt";
    static const char escaped[] = "\b\f\n\r\t";
    size_t len = 0;

    if (*p++ != '"') { return false; }
    while (*p != '"') {
        char bytes[4];
        size_t count = 1;
        bytes[0] = *p++;
        if (bytes[0] == '\\') {
            const char* escape = strchr(escapes, *p);
            if (*p == 'u') {
                unsigned long code = (unsigned long)read_hex4(p + 1);
                p += 5;
                if (code >= 0xD800 && code < 0xDC00 && p[0] == '\\' && p[1] == 'u') {
                    unsigned long low = (unsigned long)read_hex4(p + 2);
                    if (low < 0xDC00 || low > 0xDFFF) { return false; }
                    code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                    p += 6;
                }
                else if (code >= 0xD800 && code <= 0xDFFF) { return false; }
                if (code == 0) { return false; }        // would end the string
                count = encode_utf8(code, bytes);
            }
            else {
                bytes[0] = escape ? escaped[escape - escapes] : *p;
                p++;
            }
        }
        if (len + count >= dst_size) { return false; }
        memcpy(dst + len, bytes, count);
        len += count;
    }
    if (dst_size == 0) { return false; }
    dst[len] = '\0';
    return true;
}

bool json_get_bool(const char* value, bool* dst) {
    if (*value != 't' && *value != 'f') { return false; }
    *dst = (*value == 't');
    return true;
}

bool json_get_hundredths(const char* p, long* dst) {
    bool negative = (*p == '-');
    long value = 0;
    int i;

    if (negative) { p++; }
    if (!is_digit(*p)) { return false; }
    while (is_digit(*p)) {
        value = value * 10 + (*p++ - '0');
        if (value > MAX_INTEGER) { return false; }
    }
    if (*p == '.') { p++; }
    for (i = 0; i < 2; i++) {
        value *= 10;
        if (is_digit(*p)) { value += *p++ - '0'; }
    }
    if (is_digit(*p) || *p == 'e' || *p == 'E') { return false; }
    *dst = negative ? -value : value;
    return true;
}
