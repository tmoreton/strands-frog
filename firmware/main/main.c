#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "board_ui.h"
#include "bsp/esp-bsp.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/rtc_io.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "voice_client.h"
#include "wifi_setup.h"

#define CONNECTED BIT0
#define RELEASED BIT1
#define TOP_HELD BIT2
#define SAMPLE_RATE 16000
#define CHUNK_FRAMES (SAMPLE_RATE / 50)
#define MAX_FRAMES (SAMPLE_RATE * 10)
#define MIN_FRAMES (SAMPLE_RATE / 4)
#define SPEECH_VISUAL_DELAY_US 55000
#define DEFAULT_SPEAKER_VOLUME 55
#define TOP_BUTTON_GPIO GPIO_NUM_3
#define SETUP_BUTTON_GPIO GPIO_NUM_0
#define BUTTON_POLL_MS 10
#define BUTTON_DEBOUNCE_SAMPLES 3
#define TOP_HOLD_MS 350
#define SETUP_HOLD_MS 3000
#define BATTERY_POLL_MS 5000
#define POWER_POLL_MS 1000
#define DIM_AFTER_MS 30000
#define SLEEP_AFTER_MS 120000
#define WIFI_CONNECT_TIMEOUT_US 15000000
#define AXP2101_ADDRESS 0x34
#define SECONDS_PER_DAY 86400
#define CLOCK_LIMIT 4102444800ULL

_Static_assert(STRANDS_BUILD_EPOCH >= 1700000000 && STRANDS_BUILD_EPOCH < CLOCK_LIMIT,
               "Build epoch must be a current Unix timestamp");

static const char *TAG = "strands_button";
static const char *SETTINGS_NAMESPACE = "frog_starter";
ESP_EVENT_DEFINE_BASE(FROG_NETWORK_EVENT);
enum { NETWORK_RETRY, NETWORK_TIMEOUT };

typedef enum {
    TURN_IDLE,
    TURN_RECORDING_TOP,
    TURN_TOP_TAP_CANCELLED,
    TURN_PROCESSING,
    TURN_STANDBY,
    TURN_CONFIGURING,
} turn_state_t;

typedef struct {
    bool pressed;
    unsigned different_samples;
} button_state_t;

// ESP32-S3 integers are little-endian, as required by PCM WAV.
typedef struct {
    char riff[4];
    uint32_t riff_size;
    char wave[4];
    char fmt[4];
    uint32_t fmt_size;
    uint16_t format;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char data[4];
    uint32_t data_size;
} wav_header_t;
_Static_assert(sizeof(wav_header_t) == 44, "WAV header must be 44 bytes");

static esp_netif_t *wifi_netif;
static bool wifi_retry_pending;
static unsigned wifi_retry_delay_seconds = 2;
static EventGroupHandle_t device_events;
static esp_timer_handle_t reconnect_timer;
static esp_timer_handle_t connect_timeout_timer;
static TaskHandle_t voice_task;
static atomic_int turn_state;
static atomic_uint speaker_volume = DEFAULT_SPEAKER_VOLUME;
static esp_codec_dev_handle_t microphone;
static esp_codec_dev_handle_t speaker;
static uint64_t clock_floor;
static uint64_t saved_clock_floor;

static bool connected(void)
{
    return (xEventGroupGetBits(device_events) & CONNECTED) != 0;
}

static void configure_power_saving(void)
{
    const esp_pm_config_t config = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 80,
        .light_sleep_enable = false,
    };
    ESP_ERROR_CHECK(esp_pm_configure(&config));
}

static bool apply_clock_floor(void)
{
    time_t floor = (time_t)clock_floor;
    if (time(NULL) >= floor) {
        return true;
    }
    const struct timeval time_at_floor = {.tv_sec = floor};
    return settimeofday(&time_at_floor, NULL) == 0;
}

static void seed_tls_clock(void)
{
    clock_floor = STRANDS_BUILD_EPOCH;
    nvs_handle_t handle;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        uint64_t previous = 0;
        if (nvs_get_u64(handle, "clock_floor", &previous) == ESP_OK &&
            previous >= 1700000000 && previous < CLOCK_LIMIT) {
            saved_clock_floor = previous;
            if (previous > clock_floor) {
                clock_floor = previous;
            }
        }
        nvs_close(handle);
    }
    if (!apply_clock_floor()) {
        ESP_LOGW(TAG, "Couldn't seed the secure connection clock");
    }
}

static void remember_https_date(uint64_t date)
{
    if (date <= clock_floor) {
        return;
    }
    clock_floor = date;
    apply_clock_floor();
    if (date / SECONDS_PER_DAY <= saved_clock_floor / SECONDS_PER_DAY) {
        return;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u64(handle, "clock_floor", date);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err == ESP_OK) {
        saved_clock_floor = date;
    } else {
        ESP_LOGW(TAG, "Couldn't persist the secure connection clock: %s", esp_err_to_name(err));
    }
}

static bool begin_recording(void)
{
    int expected = TURN_IDLE;
    if (!connected() ||
        !atomic_compare_exchange_strong(&turn_state, &expected, TURN_RECORDING_TOP)) {
        return false;
    }
    xEventGroupClearBits(device_events, RELEASED | TOP_HELD);
    xTaskNotifyGive(voice_task);
    return true;
}

static void finish_top_capture(turn_state_t next)
{
    int expected = TURN_RECORDING_TOP;
    if (atomic_compare_exchange_strong(&turn_state, &expected, next)) {
        xEventGroupSetBits(device_events, RELEASED);
    }
}

static esp_err_t read_pmu_register(i2c_master_dev_handle_t pmu, uint8_t reg, uint8_t *value)
{
    return i2c_master_transmit_receive(pmu, &reg, 1, value, 1, 50);
}

static void set_power_key_guard(i2c_master_dev_handle_t pmu, bool held, uint8_t *restore)
{
    if (pmu == NULL) {
        return;
    }

    // AXP2101 0x22[1] is the configurable hold-to-off action. 0x10[2]
    // is the separate 16-second PMU cutoff. Never echo command bits 0x10[1:0].
    static const struct {
        uint8_t reg;
        uint8_t enable_bit;
        uint8_t command_bits;
    } controls[] = {
        {0x22, BIT(1), 0},
        {0x10, BIT(2), BIT(1) | BIT(0)},
    };

    for (size_t i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i) {
        uint8_t flag = BIT(i);
        if (!held && !(*restore & flag)) {
            continue;
        }

        uint8_t current;
        esp_err_t err = read_pmu_register(pmu, controls[i].reg, &current);
        if (err == ESP_OK) {
            current &= ~controls[i].command_bits;
            uint8_t updated = held ? current & ~controls[i].enable_bit
                                   : current | controls[i].enable_bit;
            if (updated != current) {
                const uint8_t write[] = {controls[i].reg, updated};
                err = i2c_master_transmit(pmu, write, sizeof(write), 50);
                if (err == ESP_OK && held) {
                    *restore |= flag;
                }
            }
            if (err == ESP_OK && !held) {
                *restore &= ~flag;
            }
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Power-key guard register 0x%02x: %s",
                     controls[i].reg, esp_err_to_name(err));
        }
    }
}

static void load_speaker_volume(void)
{
    nvs_handle_t handle;
    if (nvs_open(SETTINGS_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        uint8_t value;
        if (nvs_get_u8(handle, "speaker_vol", &value) == ESP_OK &&
            (value == 0 || value == DEFAULT_SPEAKER_VOLUME)) {
            atomic_store(&speaker_volume, value);
        }
        nvs_close(handle);
    }
}

static esp_err_t save_speaker_volume(unsigned percent)
{
    if (percent == atomic_load(&speaker_volume)) {
        return ESP_OK;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(SETTINGS_NAMESPACE, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_set_u8(handle, "speaker_vol", (uint8_t)percent);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err == ESP_OK) {
        atomic_store(&speaker_volume, percent);
    } else {
        ESP_LOGW(TAG, "Couldn't save speaker volume: %s", esp_err_to_name(err));
    }
    return err;
}

static void enter_deep_sleep(void)
{
    int expected = TURN_IDLE;
    if (!atomic_compare_exchange_strong(&turn_state, &expected, TURN_STANDBY)) {
        return;
    }

    // PWR drives GPIO3 high and BOOT drives GPIO0 low. Separate RTC wake
    // sources allow the opposite levels while keeping both buttons usable.
    esp_err_t err = esp_sleep_enable_ext0_wakeup(TOP_BUTTON_GPIO, 1);
    if (err == ESP_OK) {
        err = esp_sleep_enable_ext1_wakeup_io(1ULL << SETUP_BUTTON_GPIO, ESP_EXT1_WAKEUP_ANY_LOW);
    }
    if (err == ESP_OK) {
        err = rtc_gpio_pullup_en(SETUP_BUTTON_GPIO);
    }
    if (err == ESP_OK && !board_ui_set_display_off(true)) {
        err = ESP_FAIL;
    }
    if (err == ESP_OK) {
        err = esp_wifi_stop();
        if (err == ESP_ERR_WIFI_NOT_STARTED || err == ESP_ERR_WIFI_NOT_INIT) {
            err = ESP_OK;
        }
        if (err == ESP_OK) {
            if (reconnect_timer != NULL) {
                esp_timer_stop(reconnect_timer);
            }
            if (connect_timeout_timer != NULL) {
                esp_timer_stop(connect_timeout_timer);
            }
            board_ui_prepare_standby();
            ESP_LOGI(TAG, "Entering deep sleep. Tap PWR or BOOT to wake.");
            esp_deep_sleep_start();
        }
        board_ui_set_display_off(false);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Couldn't enter deep sleep: %s", esp_err_to_name(err));
    }
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    atomic_store(&turn_state, TURN_IDLE);
}

static void update_idle_power(i2c_master_dev_handle_t pmu)
{
    if (atomic_load(&turn_state) != TURN_IDLE) {
        board_ui_note_activity();
        return;
    }
    uint32_t inactive = board_ui_inactive_ms();
    board_ui_set_dimmed(inactive >= DIM_AFTER_MS);
    if (inactive < SLEEP_AFTER_MS) {
        return;
    }
    uint8_t status;
    // STATUS1[5] reports VBUS good. Charging can stop while USB is still attached.
    if (pmu != NULL && read_pmu_register(pmu, 0x00, &status) == ESP_OK && !(status & BIT(5))) {
        ESP_LOGI(TAG, "Automatic battery standby after %u idle seconds", (unsigned)(inactive / 1000));
        enter_deep_sleep();
    }
}

static bool update_button(button_state_t *button, bool sample)
{
    if (sample == button->pressed) {
        button->different_samples = 0;
    } else if (++button->different_samples >= BUTTON_DEBOUNCE_SAMPLES) {
        button->pressed = sample;
        button->different_samples = 0;
        return true;
    }
    return false;
}

static void poll_battery(i2c_master_dev_handle_t pmu, unsigned *previous, bool *was_charging)
{
    uint8_t status;
    // AXP2101 STATUS1[3] indicates a battery, STATUS2[6:5] == 01 is charging,
    // and the fuel gauge reports percentage in register A4.
    if (pmu == NULL || read_pmu_register(pmu, 0x00, &status) != ESP_OK) {
        return;
    }
    unsigned percent = 101;
    bool charging = false;
    if (status & BIT(3)) {
        uint8_t gauge;
        if (read_pmu_register(pmu, 0x01, &status) != ESP_OK ||
            read_pmu_register(pmu, 0xa4, &gauge) != ESP_OK) {
            return;
        }
        if (gauge <= 100) {
            percent = gauge;
            charging = (status & (BIT(6) | BIT(5))) == BIT(5);
        }
    }
    if (percent != *previous || charging != *was_charging) {
        *previous = percent;
        *was_charging = charging;
        board_ui_set_battery(percent, charging);
        if (percent <= 100) {
            ESP_LOGI(TAG, "Battery %u%%%s", percent, charging ? " (charging)" : "");
        }
    }
}

static void request_wifi_setup(void)
{
    int expected = TURN_IDLE;
    if (!atomic_compare_exchange_strong(&turn_state, &expected, TURN_CONFIGURING)) {
        return;
    }
    ESP_LOGI(TAG, "DEMO WIFI SETUP");
    esp_err_t err = wifi_setup_request();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Couldn't request Wi-Fi setup: %s", esp_err_to_name(err));
        board_ui_show(BOARD_UI_ERROR, "Couldn't open Wi-Fi setup. Try again.");
        atomic_store(&turn_state, TURN_IDLE);
    }
}

static void button_worker(void *context)
{
    i2c_master_dev_handle_t pmu = context;
    // Startup-held keys must be released before accepting a new gesture.
    button_state_t top = {.pressed = gpio_get_level(TOP_BUTTON_GPIO) != 0};
    button_state_t lower = {.pressed = gpio_get_level(SETUP_BUTTON_GPIO) == 0};
    bool top_candidate = false;
    bool lower_candidate = false;
    bool owns_turn = false;
    bool top_confirmed = false;
    bool sleep_pending = false;
    TickType_t top_pressed_at = 0;
    TickType_t lower_pressed_at = 0;
    TickType_t last_restore = 0;
    TickType_t last_power = xTaskGetTickCount();
    TickType_t last_battery = last_power - pdMS_TO_TICKS(BATTERY_POLL_MS);
    uint8_t restore = 0;
    unsigned previous_battery = 101;
    bool was_charging = false;

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_MS));
        bool top_sample = gpio_get_level(TOP_BUTTON_GPIO) != 0;
        bool lower_sample = gpio_get_level(SETUP_BUTTON_GPIO) == 0;
        bool top_changed = update_button(&top, top_sample);
        bool lower_changed = update_button(&lower, lower_sample);
        bool top_down = top_sample || top.pressed;
        bool lower_down = lower_sample || lower.pressed;
        bool keys_released = !top_down && !lower_down;
        TickType_t now = xTaskGetTickCount();
        if (top_changed || lower_changed) {
            board_ui_note_activity();
        }
        if (!top.pressed && restore && now - last_restore >= pdMS_TO_TICKS(500)) {
            set_power_key_guard(pmu, false, &restore);
            last_restore = xTaskGetTickCount();
        }

        int state = atomic_load(&turn_state);
        if (sleep_pending) {
            // Wait for provisional audio capture and PMU restoration to finish.
            if (state == TURN_IDLE && keys_released && restore == 0) {
                sleep_pending = false;
                enter_deep_sleep();
            }
            continue;
        }
        if (lower_down) {
            top_candidate = false;
        }
        if (top_changed && top.pressed) {
            top_candidate = state == TURN_IDLE && !lower_down;
            top_confirmed = false;
            top_pressed_at = now;
        }
        if (top.pressed && top_candidate && !owns_turn && state == TURN_IDLE && begin_recording()) {
            owns_turn = true;
            ESP_LOGI(TAG, "DEMO TOP PRESSED");
            set_power_key_guard(pmu, true, &restore);
        }
        bool held = now - top_pressed_at >= pdMS_TO_TICKS(TOP_HOLD_MS);
        if (owns_turn && held && !top_confirmed) {
            top_confirmed = true;
            xEventGroupSetBits(device_events, TOP_HELD);
        }
        if (top_changed && !top.pressed) {
            if (owns_turn) {
                owns_turn = false;
                if (held) {
                    ESP_LOGI(TAG, "DEMO TOP RELEASED");
                }
                finish_top_capture(held ? TURN_PROCESSING : TURN_TOP_TAP_CANCELLED);
                set_power_key_guard(pmu, false, &restore);
                last_restore = xTaskGetTickCount();
            }
            if (top_candidate && !held && !lower_down) {
                sleep_pending = true;
            }
            top_candidate = false;
        }
        if (lower_changed && lower.pressed) {
            lower_candidate = state == TURN_IDLE && !top_down;
            lower_pressed_at = now;
        }
        if (top_down || state != TURN_IDLE) {
            lower_candidate = false;
        }
        if (lower_changed && !lower.pressed) {
            if (lower_candidate && !top_down && restore == 0) {
                if (now - lower_pressed_at >= pdMS_TO_TICKS(SETUP_HOLD_MS)) {
                    // GPIO0 is a boot strap. Reboot only after its release.
                    request_wifi_setup();
                } else {
                    unsigned volume = atomic_load(&speaker_volume) == 0 ? DEFAULT_SPEAKER_VOLUME : 0;
                    if (save_speaker_volume(volume) == ESP_OK) {
                        board_ui_set_volume(volume);
                    }
                }
            }
            lower_candidate = false;
        }
        if (keys_released && state == TURN_IDLE && now - last_battery >= pdMS_TO_TICKS(BATTERY_POLL_MS)) {
            poll_battery(pmu, &previous_battery, &was_charging);
            last_battery = xTaskGetTickCount();
        }
        if (keys_released && now - last_power >= pdMS_TO_TICKS(POWER_POLL_MS)) {
            update_idle_power(pmu);
            last_power = xTaskGetTickCount();
        }
    }
}

static void start_buttons(void)
{
    // The 1.75C routes its top PWR key through an inverter to active-high GPIO3.
    if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0 ||
        esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1) {
        rtc_gpio_deinit(TOP_BUTTON_GPIO);
        rtc_gpio_deinit(SETUP_BUTTON_GPIO);
    }
    const gpio_config_t input = {
        .pin_bit_mask = 1ULL << TOP_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
    };
    esp_err_t err = gpio_config(&input);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Couldn't configure top button: %s", esp_err_to_name(err));
        return;
    }
    const gpio_config_t setup_input = {
        .pin_bit_mask = 1ULL << SETUP_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    err = gpio_config(&setup_input);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Couldn't configure setup button: %s", esp_err_to_name(err));
        return;
    }

    const i2c_device_config_t pmu_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = AXP2101_ADDRESS,
        .scl_speed_hz = 400000,
    };
    i2c_master_dev_handle_t pmu = NULL;
    err = i2c_master_bus_add_device(bsp_i2c_get_handle(), &pmu_config, &pmu);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Couldn't configure power-key guard: %s", esp_err_to_name(err));
    }
    if (xTaskCreate(button_worker, "buttons", 3072, pmu, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Couldn't start top button task");
        if (pmu != NULL) {
            i2c_master_bus_rm_device(pmu);
        }
    }
}

static int open_audio_codec(esp_codec_dev_handle_t codec);

static void init_audio(void)
{
    // Allocate DMA at boot in the shared stereo format so opening either codec doesn't
    // need to grow the buffers after Wi-Fi has taken internal memory.
    const i2s_std_config_t i2s_config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT,
                                                       I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BSP_I2S_MCLK,
            .bclk = BSP_I2S_SCLK,
            .ws = BSP_I2S_LCLK,
            .dout = BSP_I2S_DOUT,
            .din = BSP_I2S_DSIN,
        },
    };
    esp_err_t result = bsp_audio_init(&i2s_config);
    if (result != ESP_OK) {
        ESP_LOGE(TAG, "Couldn't reserve audio DMA: %s", esp_err_to_name(result));
        return;
    }
    microphone = bsp_audio_codec_microphone_init();
    speaker = bsp_audio_codec_speaker_init();
    int mic_result = ESP_CODEC_DEV_NOT_FOUND;
    if (microphone != NULL) {
        mic_result = esp_codec_dev_set_in_gain(microphone, 24.0f);
        if (mic_result == ESP_CODEC_DEV_OK) {
            mic_result = open_audio_codec(microphone);
        }
    }
    int speaker_result = ESP_CODEC_DEV_NOT_FOUND;
    if (speaker != NULL) {
        // Prime the shared DMA format silently. Playback sets its requested volume.
        speaker_result = esp_codec_dev_set_out_vol(speaker, 0);
        if (speaker_result == ESP_CODEC_DEV_OK) {
            speaker_result = open_audio_codec(speaker);
        }
    }

    // The BSP starts both lanes eagerly. Opening first makes close effective,
    // including partially failed opens. Close TX before RX for shared clocks.
    if (speaker != NULL) {
        esp_codec_dev_close(speaker);
    }
    if (microphone != NULL) {
        esp_codec_dev_close(microphone);
    }
    if (mic_result != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Microphone initialization failed (%d)", mic_result);
        esp_codec_dev_delete(microphone);
        microphone = NULL;
    }
    if (speaker_result != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Speaker initialization failed (%d)", speaker_result);
        esp_codec_dev_delete(speaker);
        speaker = NULL;
    }
    if (microphone != NULL && speaker != NULL) {
        ESP_LOGI(TAG, "Audio DMA reserved; microphone and speaker idle");
    }
}

static int open_audio_codec(esp_codec_dev_handle_t codec)
{
    esp_codec_dev_sample_info_t format = {
        .sample_rate = SAMPLE_RATE,
        .bits_per_sample = 16,
        .channel = 2,
    };
    return esp_codec_dev_open(codec, &format);
}

static unsigned audio_level(unsigned magnitude, size_t frames, unsigned noise_floor, unsigned knee)
{
    unsigned mean = magnitude / frames;
    if (mean <= noise_floor) {
        return 0;
    }
    // A soft knee keeps quiet syllables visible without maxing out on every peak.
    unsigned signal = mean - noise_floor;
    return 100 * signal / (signal + knee);
}

static const char *record_voice(uint8_t *wav, size_t *wav_bytes)
{
    const char *too_short = "Hold the top button a little longer while you speak.";
    if (atomic_load(&turn_state) != TURN_RECORDING_TOP) {
        return too_short;
    }

    if (microphone == NULL) {
        return "Couldn't start the microphone.";
    }
    if (open_audio_codec(microphone) != ESP_CODEC_DEV_OK) {
        esp_codec_dev_close(microphone);
        return "Couldn't open the microphone.";
    }

    ESP_LOGI(TAG, "DEMO VOICE RECORDING");
    // The ES7210 exposes both microphones as interleaved 16-bit I2S slots.
    int16_t stereo[CHUNK_FRAMES * 2];
    int16_t *mono = (int16_t *)(wav + sizeof(wav_header_t));
    size_t frames = 0;
    int peak = 0;
    int read_result = ESP_CODEC_DEV_OK;
    bool listening = false;
    while (frames < MAX_FRAMES && atomic_load(&turn_state) == TURN_RECORDING_TOP) {
        read_result = esp_codec_dev_read(microphone, stereo, sizeof(stereo));
        if (read_result != ESP_CODEC_DEV_OK) {
            break;
        }
        unsigned magnitude = 0;
        for (size_t i = 0; i < CHUNK_FRAMES; ++i) {
            int sample = (stereo[2 * i] + stereo[2 * i + 1]) / 2;
            mono[frames++] = (int16_t)sample;
            int amplitude = abs(sample);
            magnitude += (unsigned)amplitude;
            if (amplitude > peak) {
                peak = amplitude;
            }
        }
        if (!listening && (xEventGroupGetBits(device_events) & TOP_HELD)) {
            board_ui_show(BOARD_UI_LISTENING, NULL);
            listening = true;
        }
        board_ui_set_audio_level(audio_level(magnitude, CHUNK_FRAMES, 36, 240));
    }
    esp_codec_dev_close(microphone);
    board_ui_set_audio_level(0);

    ESP_LOGI(TAG, "Captured %u ms of audio, peak %d",
             (unsigned)(frames * 1000 / SAMPLE_RATE), peak);
    if (read_result != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Microphone read failed (%d)", read_result);
        return "Microphone read failed. Try again.";
    }
    if (frames < MIN_FRAMES) {
        return too_short;
    }
    if (peak < 16) {
        return "No voice picked up. Try speaking closer.";
    }

    const uint32_t pcm_bytes = frames * sizeof(*mono);
    const wav_header_t header = {
        .riff = "RIFF",
        .riff_size = sizeof(header) - 8 + pcm_bytes,
        .wave = "WAVE",
        .fmt = "fmt ",
        .fmt_size = 16,
        .format = 1,
        .channels = 1,
        .sample_rate = SAMPLE_RATE,
        .byte_rate = SAMPLE_RATE * sizeof(*mono),
        .block_align = sizeof(*mono),
        .bits_per_sample = 16,
        .data = "data",
        .data_size = pcm_bytes,
    };
    memcpy(wav, &header, sizeof(header));
    *wav_bytes = sizeof(header) + pcm_bytes;
    return NULL;
}

static void show_speech_level(const int16_t *pcm, size_t frames, int64_t visual_start)
{
    int64_t elapsed = esp_timer_get_time() - visual_start;
    if (visual_start == 0 || elapsed < 0) {
        return;
    }
    size_t offset = (size_t)(elapsed * SAMPLE_RATE / 1000000);
    if (offset >= frames) {
        board_ui_set_audio_level(0);
        return;
    }
    size_t count = frames - offset < CHUNK_FRAMES ? frames - offset : CHUNK_FRAMES;
    unsigned magnitude = 0;
    for (size_t i = 0; i < count; ++i) {
        magnitude += (unsigned)abs((int)pcm[offset + i]);
    }
    board_ui_set_audio_level(audio_level(magnitude, count, 80, 620));
}

static bool play_speech(const int16_t *mono, size_t frames, unsigned volume)
{
    if (open_audio_codec(speaker) != ESP_CODEC_DEV_OK ||
        esp_codec_dev_set_out_vol(speaker, volume) != ESP_CODEC_DEV_OK) {
        esp_codec_dev_close(speaker);
        return false;
    }

    board_ui_set_audio_level(0);
    board_ui_set_speaking(true);
    ESP_LOGI(TAG, "DEMO SPEECH START");
    int16_t stereo[CHUNK_FRAMES * 2];
    int result = ESP_CODEC_DEV_OK;
    int64_t visual_start = 0;
    for (size_t written = 0; written < frames;) {
        size_t chunk = frames - written > CHUNK_FRAMES ? CHUNK_FRAMES : frames - written;
        for (size_t i = 0; i < chunk; ++i) {
            stereo[2 * i] = stereo[2 * i + 1] = mono[written + i];
        }
        result = esp_codec_dev_write(speaker, stereo, chunk * 2 * sizeof(*stereo));
        if (result != ESP_CODEC_DEV_OK) {
            break;
        }
        if (written == 0) {
            // Writes feed the 90 ms DMA ring ahead of the speaker. Allow for the
            // first write and the next display refresh when estimating audible time.
            visual_start = esp_timer_get_time() + SPEECH_VISUAL_DELAY_US;
        }
        written += chunk;
        show_speech_level(mono, frames, visual_start);
    }
    // The BSP's six 240-frame DMA buffers can hold up to 90 ms of queued sound.
    for (unsigned elapsed = 0; elapsed < 120; elapsed += 20) {
        show_speech_level(mono, frames, visual_start);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    esp_codec_dev_close(speaker);
    board_ui_set_audio_level(0);
    board_ui_set_speaking(false);
    return result == ESP_CODEC_DEV_OK;
}

static void voice_worker(void *context)
{
    (void)context;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        size_t wav_bytes = 0;
        uint8_t *wav = heap_caps_malloc(sizeof(wav_header_t) + MAX_FRAMES * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        const char *problem = wav == NULL ? "Couldn't allocate the recording buffer."
                                          : record_voice(wav, &wav_bytes);
        if (problem != NULL) {
            // Even an early codec failure must distinguish a tap from a real hold.
            xEventGroupWaitBits(device_events, TOP_HELD | RELEASED, pdFALSE, pdFALSE, portMAX_DELAY);
        }
        if (atomic_load(&turn_state) == TURN_TOP_TAP_CANCELLED) {
            free(wav);
            atomic_store(&turn_state, TURN_IDLE);
            continue;
        }
        if (problem == NULL && atomic_load(&turn_state) == TURN_RECORDING_TOP) {
            board_ui_show(BOARD_UI_RELEASE, NULL);
            xEventGroupWaitBits(device_events, RELEASED, pdFALSE, pdTRUE, portMAX_DELAY);
        }
        finish_top_capture(TURN_PROCESSING);

        unsigned volume = atomic_load(&speaker_volume);
        bool want_speech = volume != 0 && speaker != NULL;
        voice_response_t response = {0};
        if (problem == NULL && connected()) {
            board_ui_show(BOARD_UI_THINKING, NULL);
            if (apply_clock_floor()) {
                voice_client_request(wav, wav_bytes, want_speech, &response);
                remember_https_date(response.https_date);
            } else {
                problem = "Couldn't set the clock for a secure connection.";
            }
        }
        free(wav);
        bool ok = response.reply != NULL;
        if (ok) {
            board_ui_show(BOARD_UI_REPLY, response.reply);
            if (response.stream != NULL) {
                size_t frames = 0;
                int16_t *pcm = voice_client_read_speech(&response, &frames);
                bool played = pcm != NULL && play_speech(pcm, frames, volume);
                free(pcm);
                ESP_LOGI(TAG, "DEMO SPEECH %s", played ? "OK" : "ERROR");
            }
        } else {
            if (problem == NULL && !connected()) {
                problem = "Wi-Fi disconnected. Try again once it's back.";
            } else if (problem == NULL) {
                problem = response.error != NULL ? response.error
                                                 : "Couldn't reach the voice service. Try again.";
            }
            board_ui_show(BOARD_UI_ERROR, problem);
        }
        voice_client_close(&response);
        atomic_store(&turn_state, TURN_IDLE);
        ESP_LOGI(TAG, "DEMO VOICE %s", ok ? "OK" : "ERROR");
    }
}

static void retry_wifi(void *context)
{
    (void)context;
    if (esp_event_post(FROG_NETWORK_EVENT, NETWORK_RETRY, NULL, 0, 0) != ESP_OK) {
        esp_timer_start_once(reconnect_timer, 1000000);
    }
}

static void wifi_connect_timeout(void *context)
{
    (void)context;
    if (esp_event_post(FROG_NETWORK_EVENT, NETWORK_TIMEOUT, NULL, 0, 0) != ESP_OK) {
        esp_timer_start_once(connect_timeout_timer, 1000000);
    }
}

static void schedule_wifi_retry(void)
{
    esp_timer_stop(connect_timeout_timer);
    esp_timer_stop(reconnect_timer);
    wifi_retry_pending = true;
    if (atomic_load(&turn_state) == TURN_IDLE) {
        board_ui_show(BOARD_UI_CONNECTING, NULL);
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(reconnect_timer,
                                      (uint64_t)wifi_retry_delay_seconds * 1000000));
    wifi_retry_delay_seconds = wifi_retry_delay_seconds < 30 ? wifi_retry_delay_seconds * 2 : 60;
}

static void disconnect_and_retry(void)
{
    esp_err_t err = esp_wifi_disconnect();
    if (err == ESP_OK || err == ESP_ERR_WIFI_NOT_CONNECT) {
        schedule_wifi_retry();
    } else {
        ESP_LOGW(TAG, "Couldn't leave Wi-Fi: %s", esp_err_to_name(err));
        esp_timer_stop(connect_timeout_timer);
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(connect_timeout_timer, 1000000));
    }
}

static void network_event(void *context, esp_event_base_t base, int32_t id, void *data)
{
    (void)context;
    if (atomic_load(&turn_state) == TURN_STANDBY) {
        return;
    }
    if ((base == WIFI_EVENT && id == WIFI_EVENT_STA_START) ||
        (base == FROG_NETWORK_EVENT && id == NETWORK_RETRY && wifi_retry_pending)) {
        if (!connected()) {
            wifi_retry_pending = false;
            esp_err_t err = esp_wifi_connect();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Couldn't connect to Wi-Fi: %s", esp_err_to_name(err));
                disconnect_and_retry();
            } else {
                esp_timer_stop(connect_timeout_timer);
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(connect_timeout_timer, WIFI_CONNECT_TIMEOUT_US));
            }
        }
    } else if (base == FROG_NETWORK_EVENT && id == NETWORK_TIMEOUT) {
        if (!connected() && !wifi_retry_pending) {
            disconnect_and_retry();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        if (!wifi_retry_pending) {
            const wifi_event_sta_disconnected_t *event = data;
            ESP_LOGI(TAG, "Wi-Fi disconnected (reason %u)", (unsigned)event->reason);
            xEventGroupClearBits(device_events, CONNECTED);
            schedule_wifi_retry();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        esp_netif_ip_info_t ip;
        if (!wifi_retry_pending && esp_netif_get_ip_info(wifi_netif, &ip) == ESP_OK && ip.ip.addr == 0) {
            xEventGroupClearBits(device_events, CONNECTED);
            disconnect_and_retry();
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        esp_netif_ip_info_t ip;
        wifi_ap_record_t ap;
        if (wifi_retry_pending || esp_netif_get_ip_info(wifi_netif, &ip) != ESP_OK ||
            ip.ip.addr == 0 || esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
            return;
        }
        xEventGroupSetBits(device_events, CONNECTED);
        wifi_retry_delay_seconds = 2;
        esp_timer_stop(reconnect_timer);
        esp_timer_stop(connect_timeout_timer);
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_sntp_start());
        if (atomic_load(&turn_state) == TURN_IDLE) {
            board_ui_show(BOARD_UI_READY, NULL);
        }
        ESP_LOGI(TAG, "DEMO WIFI READY");
    }
}

static esp_err_t start_wifi(wifi_config_t *station)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    wifi_netif = esp_netif_create_default_wifi_sta();
    ESP_ERROR_CHECK(wifi_netif != NULL ? ESP_OK : ESP_FAIL);
    esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("time.cloudflare.com");
    time_config.start = false;
    time_config.wait_for_sync = false;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&time_config));
    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init_config));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(FROG_NETWORK_EVENT, ESP_EVENT_ANY_ID, network_event, NULL));
    const esp_timer_create_args_t retry = {.callback = retry_wifi, .name = "wifi_retry"};
    const esp_timer_create_args_t timeout = {.callback = wifi_connect_timeout, .name = "wifi_timeout"};
    ESP_ERROR_CHECK(esp_timer_create(&retry, &reconnect_timer));
    ESP_ERROR_CHECK(esp_timer_create(&timeout, &connect_timeout_timer));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    station->sta.threshold.authmode = station->sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, station);
    if (err != ESP_OK) {
        return err;
    }
    board_ui_show(BOARD_UI_CONNECTING, NULL);
    return esp_wifi_start();
}

void app_main(void)
{
    ESP_LOGI(TAG, "Boot reset reason %d, wakeup cause %d",
             (int)esp_reset_reason(), (int)esp_sleep_get_wakeup_cause());
    configure_power_saving();
    ESP_ERROR_CHECK(nvs_flash_init());
    load_speaker_volume();
    device_events = xEventGroupCreate();
    ESP_ERROR_CHECK(device_events != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(board_ui_start_display());
    board_ui_init(atomic_load(&speaker_volume));
    wifi_config_t station = {0};
    esp_err_t err = wifi_setup_load(&station);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "Opening Wi-Fi setup (%s)", esp_err_to_name(err));
        err = wifi_setup_start();
        if (err != ESP_OK) {
            board_ui_show(BOARD_UI_ERROR, "Couldn't start Wi-Fi setup.");
        }
        start_buttons();
        return;
    }
    init_audio();
    ESP_ERROR_CHECK(xTaskCreate(voice_worker, "voice_worker", 8192, NULL, 4, &voice_task) ==
                            pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    seed_tls_clock();
    err = start_wifi(&station);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Couldn't start Wi-Fi: %s", esp_err_to_name(err));
        board_ui_show(BOARD_UI_ERROR, "Couldn't join Wi-Fi. Hold the lower button to set it up.");
    }
    start_buttons();
}
