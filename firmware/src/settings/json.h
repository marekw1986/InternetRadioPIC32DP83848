/*
 * Minimal JSON reader. It works on the text itself, without allocating memory.
 * The text has to be checked with json_is_object() before anything is read from it.
 */

#ifndef JSON_H
#define JSON_H

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char* pos;
} json_iterator_t;

/* True if the whole text is one correct JSON object */
bool json_is_object(const char* text);

/* Go through members of an object or elements of an array. Values are pointers to
   the text. Key is empty for array elements and for keys that don't fit. */
void json_begin(json_iterator_t* it, const char* container);
bool json_next(json_iterator_t* it, char* key, size_t key_size, const char** value);

/* All of them return false if the value has a different type or doesn't fit */
bool json_get_string(const char* value, char* dst, size_t dst_size);
bool json_get_bool(const char* value, bool* dst);
/* Number multiplied by 100, e.g. 550 for 5.5. No exponents, up to 2 decimal places. */
bool json_get_hundredths(const char* value, long* dst);

#ifdef __cplusplus
}
#endif

#endif /* JSON_H */
