
 // SPDX-License-Identifier: GPL-2.0-or-later
//
// ZEN auto mouse layer with motion activation threshold.

#define DT_DRV_COMPAT zen_input_processor_auto_mouse

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <drivers/input_processor.h>
#include <zephyr/dt-bindings/input/input-event-codes.h>
#include <zephyr/logging/log.h>

#include <zmk/keymap.h>
#include <zmk/event_manager.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/events/layer_state_changed.h>

#include "zen_pointer_settings.h"

/* ===== AML sensitivity settings ===== */

#define AML_MOTION_THRESHOLD 30
#define AML_MOTION_WINDOW_MS 100

/* ==================================== */

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

#define ZEN_HAS_KEYMAP \
    (!IS_ENABLED(CONFIG_ZMK_SPLIT) || IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL))

#if ZEN_HAS_KEYMAP

struct zen_auto_mouse_config {
    uint8_t layer;
};

struct zen_auto_mouse_data {
    const struct device *dev;
    struct k_mutex lock;
    bool active;
    int64_t off_at;
    int64_t last_key_time;

    /* Motion accumulation for AML activation. */
    uint32_t motion_sum;
    int64_t motion_window_start;

    struct k_work_delayable work;
};

static void reset_motion(struct zen_auto_mouse_data *data) {
    data->motion_sum = 0;
    data->motion_window_start = 0;
}

static void auto_mouse_work_cb(struct k_work *work) {
    struct k_work_delayable *delayable =
        k_work_delayable_from_work(work);

    struct zen_auto_mouse_data *data =
        CONTAINER_OF(delayable, struct zen_auto_mouse_data, work);

    const struct zen_auto_mouse_config *cfg = data->dev->config;

    if (k_mutex_lock(&data->lock, K_FOREVER) < 0) {
        return;
    }

    const int64_t now = k_uptime_get();
    const int64_t remaining = data->off_at - now;

    if (remaining > 0) {
        if (!data->active) {
            data->active = true;
            reset_motion(data);

            zmk_keymap_layer_activate(cfg->layer);
            LOG_DBG("auto-mouse: layer %d on", cfg->layer);
        }

        k_work_reschedule(&data->work, K_MSEC(remaining));

    } else if (data->active) {
        data->active = false;
        reset_motion(data);

        zmk_keymap_layer_deactivate(cfg->layer);
        LOG_DBG("auto-mouse: layer %d off", cfg->layer);
    }

    k_mutex_unlock(&data->lock);
}

static bool is_motion(const struct input_event *event) {
    if (event->type != INPUT_EV_REL || event->value == 0) {
        return false;
    }

    switch (event->code) {
    case INPUT_REL_X:
    case INPUT_REL_Y:
    case INPUT_REL_WHEEL:
    case INPUT_REL_HWHEEL:
        return true;

    default:
        return false;
    }
}

static int zen_auto_mouse_handle_event(
    const struct device *dev,
    struct input_event *event,
    uint32_t param1,
    uint32_t param2,
    struct zmk_input_processor_state *state) {

    ARG_UNUSED(param1);
    ARG_UNUSED(param2);
    ARG_UNUSED(state);

    struct zen_auto_mouse_data *data = dev->data;

    const struct zen_pointer_settings_payload *settings =
        zen_pointer_settings_payload();

    if (!is_motion(event)) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (k_mutex_lock(&data->lock, K_NO_WAIT) < 0) {
        return ZMK_INPUT_PROC_CONTINUE;
    }

    if (!settings->auto_mouse_enabled) {
        reset_motion(data);
        data->off_at = 0;

        if (data->active) {
            k_work_reschedule(&data->work, K_NO_WAIT);
        }

        k_mutex_unlock(&data->lock);
        return ZMK_INPUT_PROC_CONTINUE;
    }

    const int64_t now = k_uptime_get();

    const bool typing =
        settings->auto_mouse_idle_ms > 0 &&
        now < data->last_key_time + settings->auto_mouse_idle_ms;

    /* Preserve the original typing guard. */
    if (typing && !data->active) {
        reset_motion(data);
        data->off_at = 0;

        k_mutex_unlock(&data->lock);
        return ZMK_INPUT_PROC_CONTINUE;
    }

    /*
     * Apply the motion threshold only when AML is inactive
     * and activation has not already been scheduled.
     */
    if (!data->active && data->off_at <= now) {

        if (data->motion_sum == 0 ||
            now - data->motion_window_start >= AML_MOTION_WINDOW_MS) {

            data->motion_sum = 0;
            data->motion_window_start = now;
        }

        /* Accumulate absolute X/Y movement. */
        if (event->code == INPUT_REL_X ||
            event->code == INPUT_REL_Y) {

            const int64_t value = event->value;

            const uint32_t movement =
                (uint32_t)(value < 0 ? -value : value);

            const uint32_t needed =
                AML_MOTION_THRESHOLD - data->motion_sum;

            if (movement >= needed) {
                data->motion_sum = AML_MOTION_THRESHOLD;
            } else {
                data->motion_sum += movement;
            }

            if (data->motion_sum < AML_MOTION_THRESHOLD) {
                k_mutex_unlock(&data->lock);
                return ZMK_INPUT_PROC_CONTINUE;
            }
        }

        reset_motion(data);
    }

    /*
     * Once AML is active, every motion event extends
     * the timeout exactly as before.
     */
    data->off_at = now + settings->auto_mouse_timeout_ms;

    const bool poke = !data->active;

    k_mutex_unlock(&data->lock);

    if (poke) {
        k_work_reschedule(&data->work, K_NO_WAIT);
    }

    return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api
    zen_auto_mouse_driver_api = {
        .handle_event = zen_auto_mouse_handle_event,
};

#define ZEN_AUTO_MOUSE_INST(n)                                      \
    static struct zen_auto_mouse_data zen_auto_mouse_data_##n;      \
    static const struct zen_auto_mouse_config                       \
        zen_auto_mouse_config_##n = {                              \
            .layer = DT_INST_PROP(n, layer),                        \
        };                                                         \
    static int zen_auto_mouse_init_##n(const struct device *dev) {  \
        struct zen_auto_mouse_data *data = dev->data;               \
        data->dev = dev;                                           \
        k_mutex_init(&data->lock);                                 \
        reset_motion(data);                                       \
        k_work_init_delayable(&data->work, auto_mouse_work_cb);     \
        return 0;                                                  \
    }                                                              \
    DEVICE_DT_INST_DEFINE(                                         \
        n, zen_auto_mouse_init_##n, NULL,                           \
        &zen_auto_mouse_data_##n,                                  \
        &zen_auto_mouse_config_##n,                                \
        POST_KERNEL,                                              \
        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                      \
        &zen_auto_mouse_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ZEN_AUTO_MOUSE_INST)

#define ZEN_AUTO_MOUSE_FOR_EACH(fn) \
    DT_INST_FOREACH_STATUS_OKAY(fn)

#define NOTE_KEYSTROKE(n)                                          \
    {                                                              \
        struct zen_auto_mouse_data *data =                         \
            &zen_auto_mouse_data_##n;                              \
        if (k_mutex_lock(&data->lock, K_MSEC(10)) == 0) {           \
            data->last_key_time = ev->timestamp;                    \
            reset_motion(data);                                   \
            k_mutex_unlock(&data->lock);                           \
        }                                                          \
    }

#define NOTE_LAYER_CHANGE(n)                                       \
    {                                                              \
        struct zen_auto_mouse_data *data =                         \
            &zen_auto_mouse_data_##n;                              \
        const struct zen_auto_mouse_config *cfg =                  \
            &zen_auto_mouse_config_##n;                            \
        if (k_mutex_lock(&data->lock, K_MSEC(10)) == 0) {           \
            if (data->active &&                                    \
                !zmk_keymap_layer_active(cfg->layer)) {             \
                data->active = false;                              \
                data->off_at = 0;                                  \
                reset_motion(data);                               \
            }                                                      \
            k_mutex_unlock(&data->lock);                           \
        }                                                          \
    }

static int zen_auto_mouse_event_listener(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *key =
        as_zmk_keycode_state_changed(eh);

    if (key != NULL) {
        if (key->state) {
            const struct zmk_keycode_state_changed *ev = key;
            ZEN_AUTO_MOUSE_FOR_EACH(NOTE_KEYSTROKE)
        }

        return ZMK_EV_EVENT_BUBBLE;
    }

    if (as_zmk_layer_state_changed(eh) != NULL) {
        ZEN_AUTO_MOUSE_FOR_EACH(NOTE_LAYER_CHANGE)
    }

    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(zen_auto_mouse, zen_auto_mouse_event_listener);
ZMK_SUBSCRIPTION(zen_auto_mouse, zmk_keycode_state_changed);
ZMK_SUBSCRIPTION(zen_auto_mouse, zmk_layer_state_changed);

#else /* split peripheral */

static int zen_auto_mouse_handle_event(
    const struct device *dev,
    struct input_event *event,
    uint32_t param1,
    uint32_t param2,
    struct zmk_input_processor_state *state) {

    ARG_UNUSED(dev);
    ARG_UNUSED(event);
    ARG_UNUSED(param1);
    ARG_UNUSED(param2);
    ARG_UNUSED(state);

    return ZMK_INPUT_PROC_CONTINUE;
}

static const struct zmk_input_processor_driver_api
    zen_auto_mouse_driver_api = {
        .handle_event = zen_auto_mouse_handle_event,
};

#define ZEN_AUTO_MOUSE_STUB(n)                                     \
    DEVICE_DT_INST_DEFINE(                                         \
        n, NULL, NULL, NULL, NULL,                                 \
        POST_KERNEL,                                              \
        CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,                      \
        &zen_auto_mouse_driver_api);

DT_INST_FOREACH_STATUS_OKAY(ZEN_AUTO_MOUSE_STUB)

#endif /* ZEN_HAS_KEYMAP */

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
