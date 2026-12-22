/*
 * Copyright (c) 2026 The ZMK Contributors
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT souffle_behavior_autocomplete

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>

#include <drivers/behavior.h>
#include <dt-bindings/zmk/hid_usage.h>
#include <zmk/behavior.h>
#include <zmk/behavior_queue.h>
#include <zmk/events/keycode_state_changed.h>
#include <zmk/hid.h>

#include "../autocomplete/model.h"

LOG_MODULE_REGISTER(souffle_autocomplete, CONFIG_ZMK_LOG_LEVEL);

enum {
    AUTOCOMPLETE_CONTEXT = 40,
    AUTOCOMPLETE_SUFFIX = 8,
    MODEL_BOS = 1,
    MODEL_SPACE = 9,
    MODEL_A = 17,
    AUTOCOMPLETE_TAP_MS = 20,
};

BUILD_ASSERT(AUTOCOMPLETE_CONTEXT + AUTOCOMPLETE_SUFFIX + 1 <= MS_CONTEXT,
             "Autocomplete context and suffix must fit the model");

extern const uint8_t souffle_autocomplete_model[];

static struct k_spinlock state_lock;
static struct k_sem request_sem;
static struct k_thread worker_thread;
K_THREAD_STACK_DEFINE(worker_stack, 1536);

static uint8_t context[AUTOCOMPLETE_CONTEXT];
static uint8_t context_length;
static uint32_t context_revision;
static uint32_t request_id;
static bool request_pending;
static struct zmk_behavior_binding_event request_event;

static struct zmk_behavior_binding key_press_binding = {
    .behavior_dev = DEVICE_DT_NAME(DT_NODELABEL(kp)),
};

static void invalidate_request(void) {
    context_revision++;
    request_pending = false;
}

static void clear_context(void) {
    context_length = 0;
    invalidate_request();
}

static void append_symbol(uint8_t symbol) {
    if (context_length == AUTOCOMPLETE_CONTEXT) {
        memmove(context, context + 1, AUTOCOMPLETE_CONTEXT - 1);
        context_length--;
    }

    context[context_length++] = symbol;
    invalidate_request();
}

static int keycode_state_changed_cb(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *event = as_zmk_keycode_state_changed(eh);
    if (event == NULL || !event->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);

    if (event->usage_page != HID_USAGE_KEY ||
        event->implicit_modifiers != 0 ||
        zmk_hid_get_explicit_mods() != 0) {
        clear_context();
    } else if (event->keycode >= HID_USAGE_KEY_KEYBOARD_A &&
               event->keycode <= HID_USAGE_KEY_KEYBOARD_Z) {
        append_symbol(MODEL_A + event->keycode - HID_USAGE_KEY_KEYBOARD_A);
    } else if (event->keycode == HID_USAGE_KEY_KEYBOARD_SPACEBAR) {
        append_symbol(MODEL_SPACE);
    } else if (event->keycode == HID_USAGE_KEY_KEYBOARD_DELETE_BACKSPACE) {
        if (context_length > 0) {
            context_length--;
        }
        invalidate_request();
    } else {
        clear_context();
    }

    k_spin_unlock(&state_lock, key);
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(souffle_autocomplete, keycode_state_changed_cb);
ZMK_SUBSCRIPTION(souffle_autocomplete, zmk_keycode_state_changed);

static bool request_is_current(uint32_t id, uint32_t revision) {
    k_spinlock_key_t key = k_spin_lock(&state_lock);
    const bool current = request_pending && request_id == id && context_revision == revision;
    k_spin_unlock(&state_lock, key);
    return current;
}

static bool predict_suffix(const uint8_t *input, uint8_t length, uint8_t *suffix,
                           uint8_t *suffix_length, uint32_t id, uint32_t revision) {
    uint8_t current_word_length = 0;
    while (current_word_length < length &&
           input[length - current_word_length - 1] >= MODEL_A) {
        current_word_length++;
    }

    if (current_word_length < 2) {
        return false;
    }

    float next[MS_SYMBOLS];
    ms_truncate(0);
    ms_step(MODEL_BOS, next);

    for (uint8_t i = 0; i < length; i++) {
        if (!request_is_current(id, revision)) {
            ms_truncate(0);
            return false;
        }
        ms_step(input[i], next);
    }

    uint8_t count = 0;
    bool complete = false;
    while (count <= AUTOCOMPLETE_SUFFIX && request_is_current(id, revision)) {
        uint8_t best = 0;
        for (uint8_t i = 1; i < MS_SYMBOLS; i++) {
            if (next[i] > next[best]) {
                best = i;
            }
        }

        if (best < MODEL_A) {
            complete = best == MODEL_SPACE ||
                       (best > MODEL_SPACE && best < MODEL_A - 1) ||
                       best == 2;
            break;
        }

        if (count == AUTOCOMPLETE_SUFFIX) {
            break;
        }

        suffix[count++] = best;
        ms_step(best, next);
    }

    ms_truncate(0);
    *suffix_length = count;
    return complete && count > 0;
}

static void queue_suffix(const uint8_t *suffix, uint8_t length,
                         const struct zmk_behavior_binding_event *event) {
    for (uint8_t i = 0; i < length; i++) {
        key_press_binding.param1 =
            HID_USAGE_KEY_KEYBOARD_A + suffix[i] - MODEL_A;

        int ret = zmk_behavior_queue_add(event, key_press_binding, true, AUTOCOMPLETE_TAP_MS);
        if (ret < 0) {
            LOG_WRN("Could not queue autocomplete key press (%d)", ret);
            return;
        }

        ret = zmk_behavior_queue_add(event, key_press_binding, false, AUTOCOMPLETE_TAP_MS);
        if (ret < 0) {
            LOG_WRN("Could not queue autocomplete key release (%d)", ret);
            return;
        }
    }
}

static void autocomplete_worker(void *p1, void *p2, void *p3) {
    ARG_UNUSED(p1);
    ARG_UNUSED(p2);
    ARG_UNUSED(p3);

    if (!ms_open(souffle_autocomplete_model)) {
        LOG_ERR("Could not load the autocomplete model");
        return;
    }

    while (true) {
        k_sem_take(&request_sem, K_FOREVER);

        uint8_t input[AUTOCOMPLETE_CONTEXT];
        uint8_t length;
        uint32_t id;
        uint32_t revision;
        struct zmk_behavior_binding_event event;

        k_spinlock_key_t key = k_spin_lock(&state_lock);
        if (!request_pending) {
            k_spin_unlock(&state_lock, key);
            continue;
        }
        length = context_length;
        memcpy(input, context, length);
        id = request_id;
        revision = context_revision;
        event = request_event;
        k_spin_unlock(&state_lock, key);

        uint8_t suffix[AUTOCOMPLETE_SUFFIX];
        uint8_t suffix_length = 0;
        const bool predicted =
            predict_suffix(input, length, suffix, &suffix_length, id, revision);

        key = k_spin_lock(&state_lock);
        const bool still_current =
            request_pending && request_id == id && context_revision == revision;
        if (still_current) {
            request_pending = false;
        }
        k_spin_unlock(&state_lock, key);

        if (!predicted || !still_current || zmk_hid_get_explicit_mods() != 0) {
            continue;
        }

        queue_suffix(suffix, suffix_length, &event);
    }
}

static int behavior_autocomplete_init(const struct device *dev) {
    ARG_UNUSED(dev);

    k_sem_init(&request_sem, 0, 1);
    k_thread_create(&worker_thread, worker_stack, K_THREAD_STACK_SIZEOF(worker_stack),
                    autocomplete_worker, NULL, NULL, NULL,
                    K_LOWEST_APPLICATION_THREAD_PRIO, 0, K_NO_WAIT);
    return 0;
}

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);

    if (zmk_hid_get_explicit_mods() != 0) {
        return ZMK_BEHAVIOR_OPAQUE;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    request_id++;
    request_pending = true;
    request_event = event;
    k_spin_unlock(&state_lock, key);

    k_sem_give(&request_sem);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_autocomplete_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
};

BEHAVIOR_DT_INST_DEFINE(
    0,
    behavior_autocomplete_init,
    NULL,
    NULL,
    NULL,
    POST_KERNEL,
    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
    &behavior_autocomplete_driver_api
);
