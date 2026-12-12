// SPDX-License-Identifier: MIT

/*
 * The SK6812 chain on each half, behind a switched rail. Two users share it:
 *
 * - the cagime_led_test behavior, a momentary red test that turns itself off
 *   after TEST_DURATION_MS, and
 * - the cagime_status_leds LED device, whose red, green and blue children
 *   zmk-rgbled-widget switches on and off.
 *
 * While a test is running it overrides the status color. Every channel is
 * clamped to max-channel-value, and the rail is switched off whenever nothing
 * is lit.
 */

#include <drivers/behavior.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/led.h>
#include <zephyr/drivers/led_strip.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zmk/events/activity_state_changed.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#define LED_TEST DT_NODELABEL(cagime_led_test)
#define LED_STRIP DT_PHANDLE(LED_TEST, strip)
#define MAX_CHANNEL DT_PROP(LED_TEST, max_channel_value)
#define TEST_DURATION_MS 10000

#define STATUS_LEDS DT_NODELABEL(cagime_status_leds)
#define STATUS_CHANNELS 3

BUILD_ASSERT(MAX_CHANNEL > 0 && MAX_CHANNEL <= UINT8_MAX);

static const struct gpio_dt_spec power = GPIO_DT_SPEC_GET(LED_TEST, power_gpios);
static const struct device *const strip = DEVICE_DT_GET(LED_STRIP);
static bool power_ready;
static bool powered;

/* Guarded by led_lock. */
static bool test_active;
static uint8_t test_red;
static int64_t test_expires_at;
static uint8_t status_mask; /* BIT(0) red, BIT(1) green, BIT(2) blue */

K_MUTEX_DEFINE(led_lock);

static void power_off(void) {
    if (powered) {
        int err = gpio_pin_set_dt(&power, 0);
        if (err < 0) {
            LOG_ERR("CaGiMe LED power off failed: %d", err);
            return;
        }
        powered = false;
    }
}

static int write_color(struct led_rgb color) {
    struct led_rgb pixels[DT_PROP(LED_STRIP, chain_length)];

    for (size_t i = 0; i < ARRAY_SIZE(pixels); i++) {
        pixels[i] = color;
    }

    return led_strip_update_rgb(strip, pixels, ARRAY_SIZE(pixels));
}

/* Show the current state. Call with led_lock held. */
static int render(void) {
    struct led_rgb color = {0};

    if (test_active) {
        color.r = test_red;
    } else {
        color.r = (status_mask & BIT(0)) ? MAX_CHANNEL : 0;
        color.g = (status_mask & BIT(1)) ? MAX_CHANNEL : 0;
        color.b = (status_mask & BIT(2)) ? MAX_CHANNEL : 0;
    }

    if (color.r == 0 && color.g == 0 && color.b == 0) {
        power_off();
        return 0;
    }

    if (!power_ready || !device_is_ready(strip)) {
        return -ENODEV;
    }

    if (!powered) {
        int err = gpio_pin_set_dt(&power, 1);
        if (err < 0) {
            return err;
        }
        powered = true;

        /* Let the switched rail settle and latch an all-zero frame first. */
        k_msleep(2);
        err = write_color((struct led_rgb){0});
        if (err < 0) {
            power_off();
            return err;
        }
    }

    int err = write_color(color);
    if (err < 0) {
        power_off();
    }
    return err;
}

static void expire_test(struct k_work *work) {
    k_mutex_lock(&led_lock, K_FOREVER);
    if (test_active && k_uptime_get() >= test_expires_at) {
        test_active = false;
        render();
    }
    k_mutex_unlock(&led_lock);
}

K_WORK_DELAYABLE_DEFINE(led_timeout, expire_test);

static int start_test(uint8_t red) {
    test_active = true;
    test_red = red;
    test_expires_at = k_uptime_get() + TEST_DURATION_MS;

    int err = render();
    if (err < 0) {
        test_active = false;
        render();
        return err;
    }

    err = k_work_reschedule(&led_timeout, K_TIMEOUT_ABS_MS(test_expires_at));
    if (err < 0) {
        test_active = false;
        render();
        return err;
    }
    return 0;
}

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    int err = 0;

    k_mutex_lock(&led_lock, K_FOREVER);
    if (binding->param1 == 0) {
        test_active = false;
        err = render();
    } else {
        /* Clamp every write. Only the red channel is exposed, with no stored state. */
        err = start_test(MIN(binding->param1, MAX_CHANNEL));
    }
    k_mutex_unlock(&led_lock);
    return err;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_activity(const zmk_event_t *event) {
    if (as_zmk_activity_state_changed(event)->state != ZMK_ACTIVITY_ACTIVE) {
        /* End a running test; the status color stays with its owner. */
        k_mutex_lock(&led_lock, K_FOREVER);
        if (test_active) {
            test_active = false;
            render();
        }
        k_mutex_unlock(&led_lock);
    }
    return ZMK_EV_EVENT_BUBBLE;
}

ZMK_LISTENER(cagime_led, on_activity);
ZMK_SUBSCRIPTION(cagime_led, zmk_activity_state_changed);

static int init_led_power(void) {
    if (!gpio_is_ready_dt(&power)) {
        return -ENODEV;
    }

    int err = gpio_pin_configure_dt(&power, GPIO_OUTPUT_INACTIVE);
    power_ready = (err == 0);
    return err;
}

SYS_INIT(init_led_power, POST_KERNEL, 0);

static const struct behavior_driver_api led_test_api = {
    .locality = BEHAVIOR_LOCALITY_EVENT_SOURCE,
    .binding_pressed = on_pressed,
    .binding_released = on_released,
};

BEHAVIOR_DT_DEFINE(LED_TEST, NULL, NULL, NULL, NULL, POST_KERNEL, 95, &led_test_api);

#if DT_NODE_HAS_STATUS_OKAY(STATUS_LEDS) && IS_ENABLED(CONFIG_LED)

BUILD_ASSERT(DT_CHILD_NUM(STATUS_LEDS) == STATUS_CHANNELS,
             "cagime_status_leds needs red, green and blue children");

static int status_set(uint32_t led, bool on) {
    if (led >= STATUS_CHANNELS) {
        return -EINVAL;
    }

    k_mutex_lock(&led_lock, K_FOREVER);
    if (on) {
        status_mask |= BIT(led);
    } else {
        status_mask &= ~BIT(led);
    }
    int err = render();
    k_mutex_unlock(&led_lock);
    return err;
}

static int status_on(const struct device *dev, uint32_t led) { return status_set(led, true); }

static int status_off(const struct device *dev, uint32_t led) { return status_set(led, false); }

static int status_set_brightness(const struct device *dev, uint32_t led, uint8_t value) {
    return status_set(led, value > 0);
}

static DEVICE_API(led, status_led_api) = {
    .on = status_on,
    .off = status_off,
    .set_brightness = status_set_brightness,
};

DEVICE_DT_DEFINE(STATUS_LEDS, NULL, NULL, NULL, NULL, POST_KERNEL, CONFIG_LED_INIT_PRIORITY,
                 &status_led_api);

#endif
