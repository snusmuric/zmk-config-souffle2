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
    AUTOCOMPLETE_CANDIDATES = 4,
    AUTOCOMPLETE_ACTIONS = 16,
    MODEL_BOS = 1,
    MODEL_SPACE = 9,
    MODEL_A = 17,
    AUTOCOMPLETE_ACTION_BACKSPACE = 0xFF,
    AUTOCOMPLETE_TAP_MS = 20,
};

BUILD_ASSERT(AUTOCOMPLETE_CONTEXT + AUTOCOMPLETE_SUFFIX + 1 <= MS_CONTEXT,
             "Autocomplete context and suffix must fit the model");
BUILD_ASSERT(AUTOCOMPLETE_ACTIONS >= 2 * AUTOCOMPLETE_SUFFIX,
             "Autocomplete must be able to replace one suffix with another");

extern const uint8_t souffle_autocomplete_model[];

struct completion_candidate {
    uint8_t suffix[AUTOCOMPLETE_SUFFIX];
    uint8_t length;
    float score;
};

struct completion_session {
    bool active;
    uint8_t base_context[AUTOCOMPLETE_CONTEXT];
    uint8_t base_length;
    uint8_t current_suffix[AUTOCOMPLETE_SUFFIX];
    uint8_t current_length;
    struct completion_candidate candidates[AUTOCOMPLETE_CANDIDATES];
    uint8_t candidate_count;
    uint8_t candidate_index;
};

static struct k_spinlock state_lock;
static struct k_sem request_sem;
static struct k_thread worker_thread;
K_THREAD_STACK_DEFINE(worker_stack, 3072);

static uint8_t context[AUTOCOMPLETE_CONTEXT];
static uint8_t context_length;
static uint32_t context_revision;
static uint32_t request_id;
static bool request_pending;
static struct zmk_behavior_binding_event request_event;

static uint8_t expected_codes[AUTOCOMPLETE_ACTIONS];
static uint8_t expected_length;
static uint8_t expected_index;

static struct completion_session session;

static struct zmk_behavior_binding key_press_binding = {
    .behavior_dev = DEVICE_DT_NAME(DT_NODELABEL(kp)),
};

static bool is_word_boundary(uint8_t symbol) {
    return symbol == MODEL_SPACE ||
           (symbol > MODEL_SPACE && symbol < MODEL_A - 1) ||
           symbol == 2;
}

static void cancel_session(void) {
    session.active = false;
    session.candidate_count = 0;
    session.candidate_index = 0;
    session.current_length = 0;
    expected_length = 0;
    expected_index = 0;
}

static void invalidate_request(void) {
    context_revision++;
    request_pending = false;
    cancel_session();
}

static void clear_context(void) {
    context_length = 0;
    invalidate_request();
}

static void append_context(uint8_t symbol) {
    if (context_length == AUTOCOMPLETE_CONTEXT) {
        memmove(context, context + 1, AUTOCOMPLETE_CONTEXT - 1);
        context_length--;
    }

    context[context_length++] = symbol;
}

static void remove_context_symbol(void) {
    if (context_length > 0) {
        context_length--;
    }
}

static bool pop_expected_code(uint16_t keycode) {
    if (expected_index >= expected_length || expected_codes[expected_index] != keycode) {
        return false;
    }

    expected_index++;
    if (expected_index == expected_length) {
        expected_length = 0;
        expected_index = 0;
    }
    return true;
}

static int keycode_state_changed_cb(const zmk_event_t *eh) {
    const struct zmk_keycode_state_changed *event = as_zmk_keycode_state_changed(eh);
    if (event == NULL || !event->state) {
        return ZMK_EV_EVENT_BUBBLE;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);

    if (pop_expected_code(event->keycode)) {
        k_spin_unlock(&state_lock, key);
        return ZMK_EV_EVENT_BUBBLE;
    }

    if (event->usage_page != HID_USAGE_KEY ||
        event->implicit_modifiers != 0 ||
        zmk_hid_get_explicit_mods() != 0) {
        clear_context();
    } else if (event->keycode >= HID_USAGE_KEY_KEYBOARD_A &&
               event->keycode <= HID_USAGE_KEY_KEYBOARD_Z) {
        append_context(MODEL_A + event->keycode - HID_USAGE_KEY_KEYBOARD_A);
        invalidate_request();
    } else if (event->keycode == HID_USAGE_KEY_KEYBOARD_SPACEBAR) {
        append_context(MODEL_SPACE);
        invalidate_request();
    } else if (event->keycode == HID_USAGE_KEY_KEYBOARD_DELETE_BACKSPACE) {
        remove_context_symbol();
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

static bool model_logits(const uint8_t *input, uint8_t input_length, const uint8_t *suffix,
                         uint8_t suffix_length, float next[MS_SYMBOLS], uint32_t id,
                         uint32_t revision) {
    ms_truncate(0);
    ms_step(MODEL_BOS, next);

    for (uint8_t i = 0; i < input_length; i++) {
        if (!request_is_current(id, revision)) {
            ms_truncate(0);
            return false;
        }
        ms_step(input[i], next);
    }

    for (uint8_t i = 0; i < suffix_length; i++) {
        if (!request_is_current(id, revision)) {
            ms_truncate(0);
            return false;
        }
        ms_step(suffix[i], next);
    }

    return true;
}

static bool greedy_continue(const uint8_t *input, uint8_t input_length, uint8_t *suffix,
                            uint8_t *suffix_length, float *score, uint32_t id, uint32_t revision) {
    float next[MS_SYMBOLS];
    uint8_t length = *suffix_length;

    if (!model_logits(input, input_length, suffix, length, next, id, revision)) {
        return false;
    }

    bool complete = false;
    while (length <= AUTOCOMPLETE_SUFFIX && request_is_current(id, revision)) {
        uint8_t best = 0;
        for (uint8_t i = 1; i < MS_SYMBOLS; i++) {
            if (next[i] > next[best]) {
                best = i;
            }
        }

        if (is_word_boundary(best)) {
            complete = length > 0;
            break;
        }

        if (best < MODEL_A || length == AUTOCOMPLETE_SUFFIX) {
            break;
        }

        suffix[length++] = best;
        *score += next[best];

        if (!model_logits(input, input_length, suffix, length, next, id, revision)) {
            return false;
        }
    }

    ms_truncate(0);
    *suffix_length = length;
    return complete;
}

static bool candidate_add(struct completion_candidate candidates[AUTOCOMPLETE_CANDIDATES],
                          uint8_t *count, const uint8_t *suffix, uint8_t length, float score) {
    if (length == 0) {
        return false;
    }

    for (uint8_t i = 0; i < *count; i++) {
        if (candidates[i].length == length &&
            memcmp(candidates[i].suffix, suffix, length) == 0) {
            return false;
        }
    }

    uint8_t insert = *count;
    while (insert > 0 && candidates[insert - 1].score < score) {
        if (insert < AUTOCOMPLETE_CANDIDATES) {
            candidates[insert] = candidates[insert - 1];
        }
        insert--;
    }

    if (insert >= AUTOCOMPLETE_CANDIDATES) {
        return false;
    }

    candidates[insert].length = length;
    candidates[insert].score = score;
    memcpy(candidates[insert].suffix, suffix, length);

    if (*count < AUTOCOMPLETE_CANDIDATES) {
        (*count)++;
    }

    return true;
}

static bool predict_candidates(const uint8_t *input, uint8_t input_length,
                               struct completion_candidate candidates[AUTOCOMPLETE_CANDIDATES],
                               uint8_t *count, uint32_t id, uint32_t revision) {
    uint8_t current_word_length = 0;
    while (current_word_length < input_length &&
           input[input_length - current_word_length - 1] >= MODEL_A) {
        current_word_length++;
    }
    if (current_word_length < 2) {
        return false;
    }

    uint8_t primary[AUTOCOMPLETE_SUFFIX] = {0};
    uint8_t alternate[AUTOCOMPLETE_SUFFIX] = {0};
    float primary_logp[AUTOCOMPLETE_SUFFIX] = {0};
    float alternate_logp[AUTOCOMPLETE_SUFFIX] = {0};
    uint8_t primary_length = 0;
    float score = 0;

    float next[MS_SYMBOLS];
    if (!model_logits(input, input_length, primary, 0, next, id, revision)) {
        return false;
    }

    bool complete = false;
    while (primary_length <= AUTOCOMPLETE_SUFFIX && request_is_current(id, revision)) {
        uint8_t best = 0;
        uint8_t second = 0;

        for (uint8_t i = 1; i < MS_SYMBOLS; i++) {
            if (next[i] > next[best]) {
                second = best;
                best = i;
            } else if (second == 0 || next[i] > next[second]) {
                second = i;
            }
        }

        if (is_word_boundary(best)) {
            complete = primary_length > 0;
            break;
        }

        if (best < MODEL_A || primary_length == AUTOCOMPLETE_SUFFIX) {
            break;
        }

        primary[primary_length] = best;
        primary_logp[primary_length] = next[best];
        alternate_logp[primary_length] = next[second];
        alternate[primary_length] = second >= MODEL_A ? second : 0;
        primary_length++;
        score += next[best];

        if (!model_logits(input, input_length, primary, primary_length, next, id, revision)) {
            return false;
        }
    }

    if (complete) {
        candidate_add(candidates, count, primary, primary_length, score);
    }

    for (uint8_t i = 0; i < primary_length; i++) {
        if (alternate[i] == 0 || !request_is_current(id, revision)) {
            continue;
        }

        uint8_t variant[AUTOCOMPLETE_SUFFIX];
        memcpy(variant, primary, i);
        variant[i] = alternate[i];
        uint8_t variant_length = i + 1;

        float variant_score = alternate_logp[i];
        for (uint8_t j = 0; j < i; j++) {
            variant_score += primary_logp[j];
        }

        if (greedy_continue(input, input_length, variant, &variant_length, &variant_score, id,
                            revision)) {
            candidate_add(candidates, count, variant, variant_length, variant_score);
        }
    }

    ms_truncate(0);
    return *count > 0;
}

static void queue_code(uint16_t keycode,
                       const struct zmk_behavior_binding_event *event) {
    key_press_binding.param1 = keycode;

    int ret = zmk_behavior_queue_add(event, key_press_binding, true, AUTOCOMPLETE_TAP_MS);
    if (ret < 0) {
        LOG_WRN("Could not queue autocomplete key press (%d)", ret);
        return;
    }

    ret = zmk_behavior_queue_add(event, key_press_binding, false, AUTOCOMPLETE_TAP_MS);
    if (ret < 0) {
        LOG_WRN("Could not queue autocomplete key release (%d)", ret);
    }
}

static bool queue_actions(const uint8_t *codes, uint8_t length,
                          const struct zmk_behavior_binding_event *event) {
    if (length > AUTOCOMPLETE_ACTIONS) {
        return false;
    }

    k_spinlock_key_t key = k_spin_lock(&state_lock);
    for (uint8_t i = 0; i < length; i++) {
        expected_codes[i] = codes[i] == AUTOCOMPLETE_ACTION_BACKSPACE
                                ? HID_USAGE_KEY_KEYBOARD_DELETE_BACKSPACE
                                : HID_USAGE_KEY_KEYBOARD_A + codes[i] - MODEL_A;
    }
    expected_length = length;
    expected_index = 0;
    k_spin_unlock(&state_lock, key);

    for (uint8_t i = 0; i < length; i++) {
        queue_code(expected_codes[i], event);
    }

    key = k_spin_lock(&state_lock);
    for (uint8_t i = 0; i < length; i++) {
        if (codes[i] == AUTOCOMPLETE_ACTION_BACKSPACE) {
            remove_context_symbol();
        } else {
            append_context(codes[i]);
        }
    }
    k_spin_unlock(&state_lock, key);

    return true;
}

static bool session_matches_context(void) {
    if (!session.active ||
        context_length != session.base_length + session.current_length ||
        session.base_length + session.current_length > AUTOCOMPLETE_CONTEXT) {
        return false;
    }

    if (memcmp(context, session.base_context, session.base_length) != 0) {
        return false;
    }

    return memcmp(context + session.base_length, session.current_suffix,
                  session.current_length) == 0;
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
        uint8_t input_length;
        uint32_t id;
        uint32_t revision;
        struct zmk_behavior_binding_event event;

        k_spinlock_key_t key = k_spin_lock(&state_lock);
        if (!request_pending) {
            k_spin_unlock(&state_lock, key);
            continue;
        }

        input_length = context_length;
        memcpy(input, context, input_length);
        id = request_id;
        revision = context_revision;
        event = request_event;
        k_spin_unlock(&state_lock, key);

        uint8_t next_codes[AUTOCOMPLETE_ACTIONS];
        uint8_t next_length = 0;
        bool have_next = false;

        key = k_spin_lock(&state_lock);
        const bool session_valid = request_pending && request_id == id &&
                                   context_revision == revision &&
                                   session_matches_context();
        const bool can_cycle = session_valid && session.candidate_count > 1;
        if (session_valid && session.candidate_count == 1) {
            request_pending = false;
            k_spin_unlock(&state_lock, key);
            continue;
        }
        if (can_cycle) {
            session.candidate_index =
                (session.candidate_index + 1) % session.candidate_count;
            const struct completion_candidate *candidate =
                &session.candidates[session.candidate_index];

            for (uint8_t i = 0; i < session.current_length; i++) {
                next_codes[next_length++] = AUTOCOMPLETE_ACTION_BACKSPACE;
            }
            for (uint8_t i = 0; i < candidate->length; i++) {
                next_codes[next_length++] = candidate->suffix[i];
            }

            session.current_length = candidate->length;
            memcpy(session.current_suffix, candidate->suffix, candidate->length);
            have_next = true;
        } else {
            cancel_session();
        }
        k_spin_unlock(&state_lock, key);

        if (!have_next) {
            struct completion_candidate candidates[AUTOCOMPLETE_CANDIDATES];
            uint8_t candidate_count = 0;

            if (!predict_candidates(input, input_length, candidates, &candidate_count, id,
                                    revision)) {
                key = k_spin_lock(&state_lock);
                if (request_pending && request_id == id) {
                    request_pending = false;
                }
                k_spin_unlock(&state_lock, key);
                continue;
            }

            key = k_spin_lock(&state_lock);
            const bool still_current = request_pending && request_id == id &&
                                       context_revision == revision;
            if (!still_current || input_length + candidates[0].length > AUTOCOMPLETE_CONTEXT) {
                if (request_pending && request_id == id) {
                    request_pending = false;
                }
                k_spin_unlock(&state_lock, key);
                continue;
            }

            session.active = true;
            session.base_length = input_length;
            memcpy(session.base_context, input, input_length);
            session.candidate_count = candidate_count;
            session.candidate_index = 0;
            memcpy(session.candidates, candidates, sizeof(candidates));
            session.current_length = candidates[0].length;
            memcpy(session.current_suffix, candidates[0].suffix, candidates[0].length);

            for (uint8_t i = 0; i < candidates[0].length; i++) {
                next_codes[next_length++] = candidates[0].suffix[i];
            }
            have_next = true;
            k_spin_unlock(&state_lock, key);
        }

        if (!have_next || zmk_hid_get_explicit_mods() != 0) {
            key = k_spin_lock(&state_lock);
            if (request_pending && request_id == id) {
                request_pending = false;
            }
            k_spin_unlock(&state_lock, key);
            continue;
        }

        queue_actions(next_codes, next_length, &event);

        key = k_spin_lock(&state_lock);
        if (request_pending && request_id == id) {
            request_pending = false;
        }
        k_spin_unlock(&state_lock, key);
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
    if (expected_length != 0) {
        k_spin_unlock(&state_lock, key);
        return ZMK_BEHAVIOR_OPAQUE;
    }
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
