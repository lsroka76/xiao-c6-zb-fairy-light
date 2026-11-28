#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "esp_zigbee_core.h"

#define TAG                  "ZB_LED_MOSFET"
#define HA_LIGHT_ENDPOINT    1

// Seeed Studio XIAO ESP32-C6 pinout
#define PIN_LED_GATE         GPIO_NUM_21  // XIAO D3 -> 100 Ohm -> N-MOSFET Gate (+ 1 MOhm to GND)
#define PIN_PAIR_BTN         GPIO_NUM_9   // XIAO B (BOOT) button (active LOW)
#define PIN_RF_SW_PWR        GPIO_NUM_3   // Internal RF switch power (LOW = ON)
#define PIN_RF_ANT_SEL       GPIO_NUM_14  // LOW = onboard ceramic, HIGH = external u.FL

// Timing parameters
#define ZB_POLL_INTERVAL_MS  4000         // 4 s MAC Data Request poll interval
#define JOIN_GRACE_US        15000000     // Stay awake 15 s after fresh join for ZCL interview
#define REBOOT_GRACE_US      3000000      // Stay awake 3 s after rejoin on reboot
#define PAIR_HOLD_TICKS      30           // 30 * 100 ms = 3.0 s continuous hold to factory reset

// ZCL Basic Cluster strings: leading byte MUST be exact hex character count (max 32)
static char s_manufacturer_name[] = "\x06" "@Vajera";        // 6 chars
static char s_model_identifier[]  = "\x0D" "ZBFairyLight1"; // 13 chars

// Static handles & state (zero runtime heap allocation)
static esp_timer_handle_t   s_sleep_timer  = NULL;
static esp_pm_lock_handle_t s_btn_pm_lock  = NULL;
static bool                 s_led_on       = false;
static bool                 s_btn_watching = false;
static volatile bool        s_allow_sleep  = false;

static void allow_sleep_cb(void *arg) {
    (void)arg;
    s_allow_sleep = true;
    ESP_LOGI(TAG, "Grace period elapsed; light sleep armed");
}

static void arm_sleep_after(uint64_t delay_us) {
    s_allow_sleep = false;
    (void)esp_timer_stop(s_sleep_timer);
    ESP_ERROR_CHECK(esp_timer_start_once(s_sleep_timer, delay_us));
}

static void sleep_timer_init(void) {
    const esp_timer_create_args_t sleep_args = {
        .callback        = allow_sleep_cb,
        .arg             = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name            = "sleep_arm"
    };
    ESP_ERROR_CHECK(esp_timer_create(&sleep_args, &s_sleep_timer));
}

static void xiao_rf_switch_init(void) {
    const gpio_config_t rf_cfg = {
        .pin_bit_mask = (1ULL << PIN_RF_SW_PWR) | (1ULL << PIN_RF_ANT_SEL),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&rf_cfg));
    gpio_set_level(PIN_RF_SW_PWR, 0);  // Power ON FM8625H RF switch (no hold: saves 330 uA in sleep)
    gpio_set_level(PIN_RF_ANT_SEL, 0); // 0 = onboard ceramic antenna, 1 = external u.FL
}

static void led_init(void) {
    // Release any pad hold left over from a prior soft reset before reconfiguring
    ESP_ERROR_CHECK(gpio_hold_dis(PIN_LED_GATE));

    const gpio_config_t io_cfg = {
        .pin_bit_mask = (1ULL << PIN_LED_GATE),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, // External 1 MOhm pull-down keeps gate LOW at boot
        .intr_type    = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_cfg));
    gpio_set_level(PIN_LED_GATE, 0);
    ESP_ERROR_CHECK(gpio_hold_en(PIN_LED_GATE));
    s_led_on = false;
}

static void led_set(bool on) {
    if (on == s_led_on) {
        return;
    }

    ESP_ERROR_CHECK(gpio_hold_dis(PIN_LED_GATE));
    gpio_set_level(PIN_LED_GATE, on ? 1 : 0);
    ESP_ERROR_CHECK(gpio_hold_en(PIN_LED_GATE));
    s_led_on = on;
    ESP_LOGI(TAG, "LEDs -> %s", on ? "ON" : "OFF");
}

static void pair_btn_init(void) {
    const gpio_config_t btn_cfg = {
        .pin_bit_mask = (1ULL << PIN_PAIR_BTN),
        .mode         = GPIO_MODE_INPUT,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&btn_cfg));
    ESP_ERROR_CHECK(esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "pair_btn", &s_btn_pm_lock));
}

static void pair_btn_poll_cb(uint8_t ticks) {
    if (gpio_get_level(PIN_PAIR_BTN) == 0) {
        if (++ticks >= PAIR_HOLD_TICKS) {
            ESP_LOGW(TAG, "BOOT held 3 s: erasing Zigbee NVRAM and restarting to pair");
            led_set(false);
            esp_zb_factory_reset();
            esp_restart(); // Fallback in case factory reset does not reboot automatically
        }
        esp_zb_scheduler_alarm(pair_btn_poll_cb, ticks, 100);
    } else {
        s_btn_watching = false;
        ESP_ERROR_CHECK(esp_pm_lock_release(s_btn_pm_lock));
    }
}

static void bdb_start_top_level_commissioning_cb(uint8_t mode_mask) {
    ESP_RETURN_ON_FALSE(esp_zb_bdb_start_top_level_commissioning(mode_mask) == ESP_OK, ,
                        TAG, "Commissioning start failed");
}

static esp_err_t zb_action_handler(esp_zb_core_action_callback_id_t callback_id,
                                   const void *message) {
    if (callback_id == ESP_ZB_CORE_SET_ATTR_VALUE_CB_ID) {
        const esp_zb_zcl_set_attr_value_message_t *msg =
            (const esp_zb_zcl_set_attr_value_message_t *)message;
        if (msg && msg->info.status == ESP_ZB_ZCL_STATUS_SUCCESS &&
            msg->info.dst_endpoint == HA_LIGHT_ENDPOINT &&
            msg->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_ON_OFF &&
            msg->attribute.id == ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID &&
            msg->attribute.data.type == ESP_ZB_ZCL_ATTR_TYPE_BOOL) {
            bool target = *(const bool *)msg->attribute.data.value;
            led_set(target);
        }
    }
    return ESP_OK;
}

void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct) {
    uint32_t *p_sg_p = signal_struct->p_app_signal;
    esp_err_t err_status = signal_struct->esp_err_status;
    esp_zb_app_signal_type_t sig_type = *p_sg_p;

    switch (sig_type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err_status == ESP_OK) {
            if (esp_zb_bdb_is_factory_new()) {
                ESP_LOGI(TAG, "Factory new: starting network steering");
                s_allow_sleep = false;
                esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
            } else {
                ESP_LOGI(TAG, "Rejoined existing network");
                arm_sleep_after(REBOOT_GRACE_US);
            }
        } else {
            ESP_LOGW(TAG, "Init failed (%s), retrying...", esp_err_to_name(err_status));
            esp_zb_scheduler_alarm(bdb_start_top_level_commissioning_cb,
                                   ESP_ZB_BDB_MODE_INITIALIZATION, 1000);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err_status == ESP_OK) {
            ESP_LOGI(TAG, "Joined PAN 0x%04x on CH %u",
                     esp_zb_get_pan_id(), esp_zb_get_current_channel());
            arm_sleep_after(JOIN_GRACE_US);
        } else {
            ESP_LOGW(TAG, "Steering failed (%s), retrying...", esp_err_to_name(err_status));
            esp_zb_scheduler_alarm(bdb_start_top_level_commissioning_cb,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 2000);
        }
        break;

    case ESP_ZB_COMMON_SIGNAL_CAN_SLEEP:
        if (gpio_get_level(PIN_PAIR_BTN) == 0) {
            if (!s_btn_watching) {
                s_btn_watching = true;
                ESP_ERROR_CHECK(esp_pm_lock_acquire(s_btn_pm_lock));
                esp_zb_scheduler_alarm(pair_btn_poll_cb, 0, 100);
            }
            break; // Stay awake while tracking BOOT hold
        }
        if (s_allow_sleep && !s_btn_watching && esp_zb_bdb_dev_joined()) {
            esp_zb_sleep_now();
        }
        break;

    default:
        break;
    }
}

static void esp_zb_task(void *pvParameters) {
    (void)pvParameters;

    esp_zb_cfg_t zb_nwk_cfg = {
        .esp_zb_role         = ESP_ZB_DEVICE_TYPE_ED,
        .install_code_policy = false,
        .nwk_cfg.zed_cfg = {
            .ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_64MIN,
            .keep_alive = ZB_POLL_INTERVAL_MS,
        },
    };

    esp_zb_sleep_enable(true);
    esp_zb_init(&zb_nwk_cfg);

    esp_zb_on_off_light_cfg_t light_cfg = ESP_ZB_DEFAULT_ON_OFF_LIGHT_CONFIG();
    light_cfg.basic_cfg.power_source = 0x03; // Battery power source

    esp_zb_ep_list_t *ep_list = esp_zb_on_off_light_ep_create(HA_LIGHT_ENDPOINT, &light_cfg);

    // Attach custom ManufacturerName and ModelIdentifier to the Basic cluster
    esp_zb_cluster_list_t *cluster_list = esp_zb_ep_list_get_ep(ep_list, HA_LIGHT_ENDPOINT);
    esp_zb_attribute_list_t *basic_cluster = esp_zb_cluster_list_get_cluster(
        cluster_list, ESP_ZB_ZCL_CLUSTER_ID_BASIC, ESP_ZB_ZCL_CLUSTER_SERVER_ROLE);
    ESP_ERROR_CHECK(basic_cluster ? ESP_OK : ESP_FAIL);

    ESP_ERROR_CHECK(esp_zb_basic_cluster_add_attr(
        basic_cluster, ESP_ZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, s_manufacturer_name));
    ESP_ERROR_CHECK(esp_zb_basic_cluster_add_attr(
        basic_cluster, ESP_ZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, s_model_identifier));

    ESP_ERROR_CHECK(esp_zb_device_register(ep_list));
    esp_zb_core_action_handler_register(zb_action_handler);
    ESP_ERROR_CHECK(esp_zb_set_primary_network_channel_set(ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK));

    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_set_node_descriptor_power_source(false); // Advertise non-mains power in Node Descriptor
    esp_zb_stack_main_loop();
}

void app_main(void) {
    ESP_ERROR_CHECK(nvs_flash_init());

    // Configure Automatic Light Sleep
    esp_pm_config_t pm_cfg = {
        .max_freq_mhz       = 80,
        .min_freq_mhz       = 40,
        .light_sleep_enable = true,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&pm_cfg));

    led_init();
    pair_btn_init();
    sleep_timer_init();
    xiao_rf_switch_init();

    esp_zb_platform_config_t platform_cfg = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config  = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    ESP_ERROR_CHECK(esp_zb_platform_config(&platform_cfg));

    xTaskCreate(esp_zb_task, "zb_main", 4096, NULL, 5, NULL);
}
