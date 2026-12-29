#include "buttons.h"
#include "../common.h"

#define BUTTON_DEBOUNCE_MS  30
#define BUTTON_LONG_MS      1000    // counted from the debounced press

void (*any_proc)(void);

void button_init(button_t *btn, volatile unsigned int *port, uint16_t pin_bm, void (*push_proc)(void), void (*long_proc)(void)) {
    btn->port = port;
    btn->pin_bm = pin_bm;
    btn->push_proc = push_proc;
    btn->long_proc = long_proc;
    btn->timer = 0;
    btn->debounce_timer = 0;
    btn->raw = 0;
    btn->pressed = 0;
    btn->state = 0;
}

void button_register_push_callback(button_t *btn, void (*push_proc)(void)) {
    btn->push_proc = push_proc;
}

void button_register_long_callback(button_t *btn, void (*long_proc)(void)) {
    btn->long_proc = long_proc;
}

void button_register_global_callback(void (*cbk)(void)) {
    any_proc = cbk;
}

void button_call_global_callback(void) {
    if (any_proc) {
        (*any_proc)();
    }
}

void button_handle(button_t *btn) {
    enum {IDLE, WAIT_LONG, WAIT_RELEASE};
    uint32_t now = millis();
    uint8_t raw = !(*(btn->port) & (btn->pin_bm));

    // Accept a new level only after it has been stable, both on press and on release
    if (raw != btn->raw) {
        btn->raw = raw;
        btn->debounce_timer = now;
    }
    else if (raw != btn->pressed && (uint32_t)(now - btn->debounce_timer) >= BUTTON_DEBOUNCE_MS) {
        btn->pressed = raw;
    }

    // The state is changed before the callbacks, as they may take a while
    switch (btn->state) {
        case IDLE:
        if (btn->pressed) {
            btn->state = WAIT_LONG;
            btn->timer = now;
        }
        break;

        case WAIT_LONG:
        if (!btn->pressed) {
            btn->state = IDLE;
            button_call_global_callback();
            if (btn->push_proc) (btn->push_proc)();
        }
        // raw: don't report a long press while the release is being debounced
        else if (raw && (uint32_t)(now - btn->timer) >= BUTTON_LONG_MS) {
            btn->state = WAIT_RELEASE;
            button_call_global_callback();
            if (btn->long_proc) (btn->long_proc)();
        }
        break;

        case WAIT_RELEASE:
        default:
        if (!btn->pressed) btn->state = IDLE;
        break;
    }
}
