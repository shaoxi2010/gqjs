/*
 * SPDX-License-Identifier: LGPL-2.0-or-later WITH WxWindows-exception-3.1
 *
 * Example 02 (C side): Minimal HMI Hardware Abstraction shared library
 *
 * Build standalone:
 *   gcc -shared -fPIC -O2 examples/02_custom_hal.c -o libdemo_hal.so
 * Then run:
 *   GQJS_DEMO_HAL_SO=./libdemo_hal.so gqjs run examples/02_ffi_custom_hal.js
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int32_t backlight;
    int32_t volume;
    double temp_c;
} HalStatus;

typedef void (*HalEventCallback)(int32_t event_code, const char *detail, void *user_data);

static int32_t g_backlight = 80;
static int32_t g_volume = 50;
static HalEventCallback g_event_cb = NULL;
static void *g_event_ud = NULL;

int32_t hal_set_backlight(int32_t percent) {
    if (percent < 0 || percent > 100) {
        errno = EINVAL;
        return -1;
    }
    g_backlight = percent;
    return 0;
}

int32_t hal_get_backlight(void) {
    return g_backlight;
}

int32_t hal_set_volume(int32_t percent) {
    if (percent < 0 || percent > 100) {
        errno = EINVAL;
        return -1;
    }
    g_volume = percent;
    return 0;
}

/* Struct returned by value via libffi */
HalStatus hal_query_status(void) {
    HalStatus st;
    st.backlight = g_backlight;
    st.volume = g_volume;
    st.temp_c = 42.5;
    return st;
}

/* Zero-copy buffer fill (caller passes Memory.alloc / ArrayBuffer.wrap) */
void hal_fill_waveform(uint8_t *buf, size_t len, uint8_t amplitude) {
    for (size_t i = 0; i < len; i++) {
        buf[i] = (uint8_t)((i * amplitude) & 0xff);
    }
}

void hal_subscribe_events(HalEventCallback cb, void *user_data) {
    g_event_cb = cb;
    g_event_ud = user_data;
}

void hal_emit_event(int32_t code, const char *detail) {
    if (g_event_cb != NULL) {
        g_event_cb(code, detail, g_event_ud);
    }
}
