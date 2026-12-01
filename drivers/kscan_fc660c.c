#define DT_DRV_COMPAT zmk_kscan_fc660c

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/kscan.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(fc660c_kscan, CONFIG_ZMK_LOG_LEVEL);

#define ROWS 5
#define COLS 16
#define SCAN_STACK_SIZE 1536
#define SCAN_PRIORITY 10

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) == 1, "FC660C needs one scanner");
BUILD_ASSERT(DT_INST_PROP_LEN(0, row_select_gpios) == 3, "FC660C needs three row bits");
BUILD_ASSERT(DT_INST_PROP_LEN(0, col_select_gpios) == 3, "FC660C needs three column bits");
BUILD_ASSERT(DT_INST_PROP_LEN(0, col_enable_gpios) == 2, "FC660C needs two column enables");

struct fc660c_config {
    struct gpio_dt_spec row[3];
    struct gpio_dt_spec col[3];
    struct gpio_dt_spec col_enable[2];
    struct gpio_dt_spec strobe;
    struct gpio_dt_spec hysteresis;
    struct gpio_dt_spec sense;
};

struct fc660c_data {
    struct k_thread thread;
    struct k_sem start;
    struct k_mutex lock;
    kscan_callback_t callback;
    bool enabled;
    bool needs_recovery;
    uint16_t pressed[ROWS];
    int64_t next_timing_warning;
};

K_THREAD_STACK_DEFINE(fc660c_stack, SCAN_STACK_SIZE);

static const uint16_t populated[ROWS] = {
    0xdfff, 0xdfff,
    BIT(1) | BIT(2) | BIT(3) | BIT(7) | BIT(8) | BIT(10) | BIT(12) | BIT(13) |
        BIT(14) | BIT(15),
    0x3ffe,
    0x4fff,
};

static int set_bits(const struct gpio_dt_spec *pins, uint8_t value) {
    for (int bit = 0; bit < 3; bit++) {
        int err = gpio_pin_set_dt(&pins[bit], (value >> bit) & 1);
        if (err < 0) {
            return err;
        }
    }
    return 0;
}

/* Attempt every shutdown operation even if one GPIO fails. */
static int idle_outputs(const struct fc660c_config *cfg) {
    int result = 0;
    int err = gpio_pin_set_dt(&cfg->hysteresis, 0);
    if (err < 0) {
        result = err;
    }
    err = gpio_pin_set_dt(&cfg->strobe, 0);
    if (err < 0 && result == 0) {
        result = err;
    }
    for (int i = 0; i < 2; i++) {
        err = gpio_pin_set_dt(&cfg->col_enable[i], 0);
        if (err < 0 && result == 0) {
            result = err;
        }
    }
    return result;
}

static int sample(const struct device *dev, uint8_t row, uint8_t col) {
    const struct fc660c_config *cfg = dev->config;
    struct fc660c_data *data = dev->data;
    bool previous = (data->pressed[row] & BIT(col)) != 0;
    int value = 0;
    bool valid = false;
    int err;
    if (data->needs_recovery) {
        err = idle_outputs(cfg);
        if (err < 0) {
            return err;
        }
        k_busy_wait(75);
        data->needs_recovery = false;
    }
    err = set_bits(cfg->col, col & 7);
    if (err < 0) {
        goto cleanup;
    }
    err = gpio_pin_set_dt(&cfg->col_enable[col / 8], 1);
    if (err < 0) {
        goto cleanup;
    }
    err = set_bits(cfg->row, row);
    if (err < 0) {
        goto cleanup;
    }
    k_busy_wait(2);
    err = gpio_pin_set_dt(&cfg->hysteresis, previous);
    if (err < 0) {
        goto cleanup;
    }
    k_busy_wait(10);

    uint32_t start = k_cycle_get_32();
    err = gpio_pin_set_dt(&cfg->strobe, 1);
    if (err < 0) {
        goto cleanup;
    }
    k_busy_wait(2);
    value = gpio_pin_get_dt(&cfg->sense);
    uint32_t elapsed = k_cycle_get_32() - start;
    if (value < 0) {
        err = value;
        goto cleanup;
    }
    valid = k_cyc_to_ns_floor64(elapsed) <= 20000;
    k_busy_wait(5);

cleanup:
    {
        int idle_err = idle_outputs(cfg);
        if (idle_err < 0) {
            data->needs_recovery = true;
            LOG_ERR("Failed to idle scanner outputs: %d", idle_err);
            if (err == 0) {
                err = idle_err;
            }
        }
    }
    k_busy_wait(75);
    if (err < 0) {
        return err;
    }
    if (!valid) {
        int64_t now = k_uptime_get();
        if (now >= data->next_timing_warning) {
            LOG_WRN("Discarding comparator samples exceeding 20 us");
            data->next_timing_warning = now + 10000;
        }
        return 0;
    }
    if ((bool)value != previous) {
        if (value) {
            data->pressed[row] |= BIT(col);
        } else {
            data->pressed[row] &= ~BIT(col);
        }
        data->callback(dev, row, col, value != 0);
    }
    return 0;
}

static void scan_thread(void *arg, void *unused1, void *unused2) {
    const struct device *dev = arg;
    struct fc660c_data *data = dev->data;
    ARG_UNUSED(unused1);
    ARG_UNUSED(unused2);

    while (true) {
        k_sem_take(&data->start, K_FOREVER);
        while (true) {
            int err = 0;
            for (uint8_t col = 0; col < COLS && err == 0; col++) {
                for (uint8_t row = 0; row < ROWS && err == 0; row++) {
                    if (!(populated[row] & BIT(col))) {
                        continue;
                    }
                    k_mutex_lock(&data->lock, K_FOREVER);
                    if (!data->enabled) {
                        err = -ECANCELED;
                    } else {
                        err = sample(dev, row, col);
                    }
                    k_mutex_unlock(&data->lock);
                }
            }
            if (err == -ECANCELED) {
                break;
            }
            if (err < 0) {
                LOG_ERR("Matrix scan failed: %d", err);
                k_sleep(K_MSEC(100));
            } else {
                k_sleep(K_MSEC(2));
            }
        }
    }
}

static int fc660c_configure(const struct device *dev, kscan_callback_t callback) {
    struct fc660c_data *data = dev->data;
    if (!callback) {
        return -EINVAL;
    }
    k_mutex_lock(&data->lock, K_FOREVER);
    if (data->enabled) {
        k_mutex_unlock(&data->lock);
        return -EBUSY;
    }
    data->callback = callback;
    k_mutex_unlock(&data->lock);
    return 0;
}

static int fc660c_enable(const struct device *dev) {
    struct fc660c_data *data = dev->data;
    k_mutex_lock(&data->lock, K_FOREVER);
    if (!data->callback) {
        k_mutex_unlock(&data->lock);
        return -EINVAL;
    }
    data->enabled = true;
    k_sem_give(&data->start);
    k_mutex_unlock(&data->lock);
    return 0;
}

static int fc660c_disable(const struct device *dev) {
    struct fc660c_data *data = dev->data;
    k_mutex_lock(&data->lock, K_FOREVER);
    data->enabled = false;
    k_mutex_unlock(&data->lock);
    return 0;
}

static int configure_pin(const struct gpio_dt_spec *pin, gpio_flags_t flags) {
    if (!gpio_is_ready_dt(pin)) {
        LOG_ERR("GPIO device not ready");
        return -ENODEV;
    }
    int err = gpio_pin_configure_dt(pin, flags);
    if (err < 0) {
        LOG_ERR("Failed to configure GPIO pin %u: %d", pin->pin, err);
    }
    return err;
}

static int fc660c_init(const struct device *dev) {
    const struct fc660c_config *cfg = dev->config;
    struct fc660c_data *data = dev->data;
    int err = configure_pin(&cfg->strobe, GPIO_OUTPUT_INACTIVE);
    if (err < 0) {
        return err;
    }
    err = configure_pin(&cfg->hysteresis, GPIO_OUTPUT_INACTIVE);
    if (err < 0) {
        return err;
    }
    for (int i = 0; i < 2; i++) {
        err = configure_pin(&cfg->col_enable[i], GPIO_OUTPUT_INACTIVE);
        if (err < 0) {
            return err;
        }
    }
    for (int i = 0; i < 3; i++) {
        err = configure_pin(&cfg->row[i], GPIO_OUTPUT_INACTIVE);
        if (err < 0) {
            return err;
        }
        err = configure_pin(&cfg->col[i], GPIO_OUTPUT_INACTIVE);
        if (err < 0) {
            return err;
        }
    }
    err = configure_pin(&cfg->sense, GPIO_INPUT);
    if (err < 0) {
        return err;
    }

    k_mutex_init(&data->lock);
    k_sem_init(&data->start, 0, 1);
    k_thread_create(&data->thread, fc660c_stack, K_THREAD_STACK_SIZEOF(fc660c_stack),
                    scan_thread, (void *)dev, NULL, NULL, SCAN_PRIORITY, 0, K_NO_WAIT);
    return 0;
}

static const struct fc660c_config config = {
    .row = {GPIO_DT_SPEC_INST_GET_BY_IDX(0, row_select_gpios, 0),
            GPIO_DT_SPEC_INST_GET_BY_IDX(0, row_select_gpios, 1),
            GPIO_DT_SPEC_INST_GET_BY_IDX(0, row_select_gpios, 2)},
    .col = {GPIO_DT_SPEC_INST_GET_BY_IDX(0, col_select_gpios, 0),
            GPIO_DT_SPEC_INST_GET_BY_IDX(0, col_select_gpios, 1),
            GPIO_DT_SPEC_INST_GET_BY_IDX(0, col_select_gpios, 2)},
    .col_enable = {GPIO_DT_SPEC_INST_GET_BY_IDX(0, col_enable_gpios, 0),
                   GPIO_DT_SPEC_INST_GET_BY_IDX(0, col_enable_gpios, 1)},
    .strobe = GPIO_DT_SPEC_INST_GET(0, strobe_gpios),
    .hysteresis = GPIO_DT_SPEC_INST_GET(0, hysteresis_gpios),
    .sense = GPIO_DT_SPEC_INST_GET(0, sense_gpios),
};

static struct fc660c_data data;

static const struct kscan_driver_api api = {
    .config = fc660c_configure,
    .enable_callback = fc660c_enable,
    .disable_callback = fc660c_disable,
};

DEVICE_DT_INST_DEFINE(0, fc660c_init, NULL, &data, &config, POST_KERNEL,
                      CONFIG_KSCAN_INIT_PRIORITY, &api);
