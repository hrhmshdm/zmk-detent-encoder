/*
 * Copyright (c) 2026 hrhmshdm
 * SPDX-License-Identifier: MIT
 *
 * Detent-locked quadrature rotary encoder driver for ZMK / Zephyr:
 * - Zero idle overhead: waits on GPIO edge interrupts while stationary
 * - High-rate active timer sampling (default 2 kHz / 500 us) while rotating,
 *   completely decoupled from BLE/HID work queue latency
 * - Emits exactly 1 detent tick only upon landing on a physical detent rest state:
 *     * half-step mode (2 transitions/detent, e.g. 12P/24D mouse encoders):
 *       auto-detects {00,11} vs {01,10} rest parity at init
 *     * full-step mode (4 transitions/detent, e.g. 20P/20D Alps EC11):
 *       auto-detects initial rest state and emits on completing a full 4-state cycle
 */

#define DT_DRV_COMPAT zmk_detent_encoder

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(zmk_detent_encoder, CONFIG_SENSOR_LOG_LEVEL);

#define DETENT_STATE_UNSYNCED 0xFFU

enum detent_rest_mode {
    DETENT_REST_AUTO = 0,
    DETENT_REST_SAME = 1,     /* {00, 11}: A == B (parity 0) */
    DETENT_REST_OPPOSITE = 2, /* {01, 10}: A != B (parity 1) */
};

struct detent_enc_config {
    struct gpio_dt_spec a;
    struct gpio_dt_spec b;
    int32_t detents;
    uint32_t poll_interval_us;
    uint32_t idle_stop_ticks;
    bool full_step;
    enum detent_rest_mode rest_mode;
};

struct detent_enc_data {
    const struct device *dev;
    struct gpio_callback a_cb;
    struct gpio_callback b_cb;
    struct k_timer poll_timer;
    struct k_work work;

    const struct sensor_trigger *trigger;
    sensor_trigger_handler_t handler;

    uint8_t detent_parity;
    uint8_t detent_state;
    uint8_t last_ab;
    int8_t half_dir;
    int8_t full_acc;
    uint32_t idle_ticks;
    bool polling;

    atomic_t pending_detents;
    int32_t fetched_detents;
};

static inline uint8_t read_ab(const struct detent_enc_config *cfg) {
    uint8_t a = (gpio_pin_get_dt(&cfg->a) > 0) ? 1U : 0U;
    uint8_t b = (gpio_pin_get_dt(&cfg->b) > 0) ? 1U : 0U;
    return (uint8_t)((a << 1) | b);
}

static inline bool is_half_detent(uint8_t ab, uint8_t parity) {
    return ((((ab >> 1) ^ (ab & 1U)) & 1U) == parity);
}

static void sync_initial_state(const struct detent_enc_config *cfg, struct detent_enc_data *data,
                               uint8_t ab) {
    data->last_ab = ab;
    data->half_dir = 0;
    data->full_acc = 0;

    if (cfg->rest_mode == DETENT_REST_AUTO) {
        data->detent_parity = (uint8_t)(((ab >> 1) ^ (ab & 1U)) & 1U);
        data->detent_state = ab;
        return;
    }

    data->detent_parity = (cfg->rest_mode == DETENT_REST_OPPOSITE) ? 1U : 0U;
    if (is_half_detent(ab, data->detent_parity)) {
        data->detent_state = ab;
    } else {
        /* Booted mid-detent (on a crest): wait to land on the first valid rest state */
        data->detent_state = DETENT_STATE_UNSYNCED;
    }
}

/* Matches ZMK ec11.c CW (+1) / CCW (-1) direction convention */
static inline int8_t step_dir(uint8_t from, uint8_t to) {
    switch ((from << 2) | to) {
    case 0b0001:
    case 0b0111:
    case 0b1110:
    case 0b1000:
        return 1;
    case 0b0010:
    case 0b1011:
    case 0b1101:
    case 0b0100:
        return -1;
    default:
        return 0;
    }
}

static void setup_int(const struct device *dev, bool enable) {
    const struct detent_enc_config *cfg = dev->config;
    gpio_flags_t flags = enable ? GPIO_INT_EDGE_BOTH : GPIO_INT_DISABLE;

    if (gpio_pin_interrupt_configure_dt(&cfg->a, flags) < 0) {
        LOG_WRN("Failed to configure encoder A interrupt");
    }
    if (gpio_pin_interrupt_configure_dt(&cfg->b, flags) < 0) {
        LOG_WRN("Failed to configure encoder B interrupt");
    }
}

/* Must be called with IRQ lock held */
static void process_sample_locked(const struct device *dev) {
    const struct detent_enc_config *cfg = dev->config;
    struct detent_enc_data *data = dev->data;
    uint8_t ab = read_ab(cfg);

    if (ab == data->last_ab) {
        if (data->idle_ticks < UINT32_MAX) {
            data->idle_ticks++;
        }
        return;
    }

    uint8_t prev = data->last_ab;
    data->last_ab = ab;
    data->idle_ticks = 0;

    if (cfg->full_step) {
        /* Full-step mode (4 transitions per detent): accumulate quarter steps until rest state */
        if (data->detent_state == DETENT_STATE_UNSYNCED) {
            if (is_half_detent(ab, data->detent_parity)) {
                data->detent_state = ab;
                data->full_acc = 0;
            }
            return;
        }

        int8_t d = step_dir(prev, ab);
        if (d != 0) {
            data->full_acc = (int8_t)CLAMP((int32_t)data->full_acc + d, -8, 8);
        }

        if (ab == data->detent_state) {
            int8_t emit = 0;
            if (data->full_acc >= 3) {
                emit = 1;
            } else if (data->full_acc <= -3) {
                emit = -1;
            }
            data->full_acc = 0;
            if (emit != 0) {
                atomic_add(&data->pending_detents, emit);
                k_work_submit(&data->work);
            }
        }
        return;
    }

    /* Half-step mode (2 transitions per detent): lock onto opposite rest detent */
    if (data->detent_state == DETENT_STATE_UNSYNCED) {
        /* Booted mid-detent (on a crest): silently lock onto the first valid rest detent */
        if (is_half_detent(ab, data->detent_parity)) {
            data->detent_state = ab;
            data->half_dir = 0;
        }
        return;
    }

    if (ab == data->detent_state) {
        /* Returned to the original detent without completing a full pitch */
        data->half_dir = 0;
        return;
    }

    if (!is_half_detent(ab, data->detent_parity)) {
        /* Intermediate state between detents: record travel direction from current detent */
        int8_t d = step_dir(data->detent_state, ab);
        if (d != 0) {
            data->half_dir = d;
        }
        return;
    }

    /* Landed on the opposite physical detent */
    int8_t emit = data->half_dir;
    data->detent_state = ab;
    data->half_dir = 0;

    if (emit != 0) {
        atomic_add(&data->pending_detents, emit);
        k_work_submit(&data->work);
    }
}

static void start_polling_locked(const struct device *dev) {
    const struct detent_enc_config *cfg = dev->config;
    struct detent_enc_data *data = dev->data;

    if (!data->polling) {
        setup_int(dev, false);
        data->polling = true;
        data->idle_ticks = 0;
        k_timer_start(&data->poll_timer, K_USEC(cfg->poll_interval_us),
                      K_USEC(cfg->poll_interval_us));
    }
}

static void detent_enc_a_cb(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(pins);
    struct detent_enc_data *data = CONTAINER_OF(cb, struct detent_enc_data, a_cb);

    unsigned int key = irq_lock();
    process_sample_locked(data->dev);
    start_polling_locked(data->dev);
    irq_unlock(key);
}

static void detent_enc_b_cb(const struct device *port, struct gpio_callback *cb, uint32_t pins) {
    ARG_UNUSED(port);
    ARG_UNUSED(pins);
    struct detent_enc_data *data = CONTAINER_OF(cb, struct detent_enc_data, b_cb);

    unsigned int key = irq_lock();
    process_sample_locked(data->dev);
    start_polling_locked(data->dev);
    irq_unlock(key);
}

static void detent_enc_poll_timer_cb(struct k_timer *timer) {
    struct detent_enc_data *data = CONTAINER_OF(timer, struct detent_enc_data, poll_timer);
    const struct detent_enc_config *cfg = data->dev->config;

    unsigned int key = irq_lock();
    process_sample_locked(data->dev);

    if (data->idle_ticks >= cfg->idle_stop_ticks) {
        k_timer_stop(&data->poll_timer);
        data->polling = false;
        setup_int(data->dev, true);

        /* Catch any edge that happened right before interrupts were re-enabled */
        if (read_ab(cfg) != data->last_ab) {
            process_sample_locked(data->dev);
            start_polling_locked(data->dev);
        }
    }
    irq_unlock(key);
}

static void detent_enc_work_cb(struct k_work *work) {
    struct detent_enc_data *data = CONTAINER_OF(work, struct detent_enc_data, work);

    if (data->handler != NULL && data->trigger != NULL && atomic_get(&data->pending_detents) != 0) {
        data->handler(data->dev, data->trigger);
    }
}

static int detent_enc_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
                                  sensor_trigger_handler_t handler) {
    const struct detent_enc_config *cfg = dev->config;
    struct detent_enc_data *data = dev->data;

    unsigned int key = irq_lock();
    k_timer_stop(&data->poll_timer);
    data->polling = false;
    setup_int(dev, false);

    data->trigger = trig;
    data->handler = handler;

    sync_initial_state(cfg, data, read_ab(cfg));
    data->idle_ticks = 0;
    atomic_set(&data->pending_detents, 0);

    if (handler != NULL) {
        setup_int(dev, true);
    }
    irq_unlock(key);

    return 0;
}

static int detent_enc_sample_fetch(const struct device *dev, enum sensor_channel chan) {
    struct detent_enc_data *data = dev->data;

    if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_ROTATION) {
        return -ENOTSUP;
    }

    data->fetched_detents = (int32_t)atomic_set(&data->pending_detents, 0);
    return 0;
}

static int detent_enc_channel_get(const struct device *dev, enum sensor_channel chan,
                                  struct sensor_value *val) {
    const struct detent_enc_config *cfg = dev->config;
    struct detent_enc_data *data = dev->data;

    if (chan != SENSOR_CHAN_ROTATION) {
        return -ENOTSUP;
    }

    int32_t detents = data->fetched_detents;
    data->fetched_detents = 0;

    int32_t dpr = (cfg->detents > 0) ? cfg->detents : 24;
    val->val1 = (detents * 360) / dpr;
    int32_t rem = (detents * 360) % dpr;
    val->val2 = (rem != 0) ? ((rem * 1000000) / dpr) : 0;

    return 0;
}

static const struct sensor_driver_api detent_enc_driver_api = {
    .trigger_set = detent_enc_trigger_set,
    .sample_fetch = detent_enc_sample_fetch,
    .channel_get = detent_enc_channel_get,
};

static int detent_enc_init(const struct device *dev) {
    const struct detent_enc_config *cfg = dev->config;
    struct detent_enc_data *data = dev->data;

    data->dev = dev;

    if (!device_is_ready(cfg->a.port) || !device_is_ready(cfg->b.port)) {
        LOG_ERR("Encoder GPIO port not ready");
        return -ENODEV;
    }

    int rc = gpio_pin_configure_dt(&cfg->a, GPIO_INPUT);
    if (rc < 0) {
        return rc;
    }

    rc = gpio_pin_configure_dt(&cfg->b, GPIO_INPUT);
    if (rc < 0) {
        return rc;
    }

    k_timer_init(&data->poll_timer, detent_enc_poll_timer_cb, NULL);
    k_work_init(&data->work, detent_enc_work_cb);

    gpio_init_callback(&data->a_cb, detent_enc_a_cb, BIT(cfg->a.pin));
    rc = gpio_add_callback(cfg->a.port, &data->a_cb);
    if (rc < 0) {
        return rc;
    }

    gpio_init_callback(&data->b_cb, detent_enc_b_cb, BIT(cfg->b.pin));
    rc = gpio_add_callback(cfg->b.port, &data->b_cb);
    if (rc < 0) {
        return rc;
    }

    sync_initial_state(cfg, data, read_ab(cfg));

    return 0;
}

#define DETENT_ENC_POLL_US(n)                                                                      \
    ((DT_INST_PROP(n, poll_interval_us) >= 100) ? DT_INST_PROP(n, poll_interval_us) : 100U)

#define DETENT_ENC_IDLE_TICKS(n)                                                                   \
    (((uint32_t)DT_INST_PROP(n, idle_timeout_ms) * 1000U) / DETENT_ENC_POLL_US(n))

#define DETENT_ENC_INST(n)                                                                         \
    static struct detent_enc_data detent_enc_data_##n = {};                                        \
    static const struct detent_enc_config detent_enc_cfg_##n = {                                   \
        .a = GPIO_DT_SPEC_INST_GET(n, a_gpios),                                                    \
        .b = GPIO_DT_SPEC_INST_GET(n, b_gpios),                                                    \
        .detents = DT_INST_PROP(n, detents),                                                       \
        .poll_interval_us = DETENT_ENC_POLL_US(n),                                                 \
        .idle_stop_ticks = (DETENT_ENC_IDLE_TICKS(n) > 0U) ? DETENT_ENC_IDLE_TICKS(n) : 1U,        \
        .full_step = (DT_INST_ENUM_IDX(n, mode) == 1),                                             \
        .rest_mode = (enum detent_rest_mode)DT_INST_ENUM_IDX(n, rest_states),                      \
    };                                                                                             \
    DEVICE_DT_INST_DEFINE(n, detent_enc_init, NULL, &detent_enc_data_##n, &detent_enc_cfg_##n,     \
                          POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &detent_enc_driver_api);

DT_INST_FOREACH_STATUS_OKAY(DETENT_ENC_INST)
