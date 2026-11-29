#include "board_ui.h"

#include <stdatomic.h>

#include "bsp/display.h"
#include "bsp/esp-bsp.h"
#include "bsp/touch.h"
#include "esp_check.h"
#include "esp_lcd_panel_ops.h"
#include "esp_memory_utils.h"
#include "lvgl.h"

#define LCD_BUFFER_LINES 8
#define AWAKE_BRIGHTNESS 50
#define DIMMED_BRIGHTNESS 15

static const char *TAG = "board_ui";
static lv_display_t *board_display;
static esp_lcd_panel_handle_t display_panel;
static lv_indev_read_cb_t original_touch_read;
static bool display_dimmed;
static bool display_is_off;
static lv_obj_t *frog, *mouth, *status_label, *detail_label, *body, *footer;
static atomic_uint audio_level;
static bool speaking;
static board_ui_state_t active_state;
static unsigned selected_volume, battery_percent = 101;
static bool battery_charging;

static void round_panel_area(lv_area_t *area, void *user_data)
{
    (void)user_data;
    // The CO5300 QSPI panel expects even start coordinates and even dimensions.
    area->x1 &= ~1;
    area->y1 &= ~1;
    area->x2 |= 1;
    area->y2 |= 1;
}

static void set_display_dimmed(bool dimmed)
{
    if (dimmed == display_dimmed) {
        return;
    }
    esp_err_t err = bsp_display_brightness_set(dimmed ? DIMMED_BRIGHTNESS : AWAKE_BRIGHTNESS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Couldn't set display brightness: %s", esp_err_to_name(err));
        return;
    }
    display_dimmed = dimmed;
}

static void read_touch_with_activity(lv_indev_t *indev, lv_indev_data_t *data)
{
    original_touch_read(indev, data);
    if (data->state == LV_INDEV_STATE_PRESSED) {
        set_display_dimmed(false);
    }
}

void board_ui_note_activity(void)
{
    if (bsp_display_lock(250) != ESP_OK) {
        return;
    }
    if (board_display != NULL) {
        lv_display_trigger_activity(board_display);
        set_display_dimmed(false);
    }
    bsp_display_unlock();
}

uint32_t board_ui_inactive_ms(void)
{
    if (bsp_display_lock(250) != ESP_OK) {
        return 0;
    }
    uint32_t inactive = board_display == NULL ? 0 : lv_display_get_inactive_time(board_display);
    bsp_display_unlock();
    return inactive;
}

void board_ui_set_dimmed(bool dimmed)
{
    if (bsp_display_lock(250) != ESP_OK) {
        return;
    }
    if (board_display != NULL) {
        set_display_dimmed(dimmed);
    }
    bsp_display_unlock();
}

esp_err_t board_ui_start_display(void)
{
    const esp_lv_adapter_config_t adapter = ESP_LV_ADAPTER_DEFAULT_CONFIG();
    ESP_RETURN_ON_ERROR(esp_lv_adapter_init(&adapter), TAG, "Initialize LVGL adapter");

    const bsp_display_config_t panel_config = {
        .max_transfer_sz = BSP_LCD_H_RES * LCD_BUFFER_LINES * BSP_LCD_BITS_PER_PIXEL / 8,
    };
    esp_lcd_panel_io_handle_t io;
    ESP_RETURN_ON_ERROR(bsp_display_new(&panel_config, &display_panel, &io), TAG, "Initialize LCD panel");

    // A small internal buffer lets SPI DMA send pixels directly after Wi-Fi starts.
    const esp_lv_adapter_display_config_t display_config = {
        .panel = display_panel,
        .panel_io = io,
        .profile = {
            .interface = ESP_LV_ADAPTER_PANEL_IF_OTHER,
            .rotation = ESP_LV_ADAPTER_ROTATE_0,
            .hor_res = BSP_LCD_H_RES,
            .ver_res = BSP_LCD_V_RES,
            .buffer_height = LCD_BUFFER_LINES,
            .use_psram = false,
            .require_double_buffer = false,
        },
        .tear_avoid_mode = ESP_LV_ADAPTER_TEAR_AVOID_MODE_NONE,
    };
    lv_display_t *display = esp_lv_adapter_register_display(&display_config);
    ESP_RETURN_ON_FALSE(display, ESP_FAIL, TAG, "Register LCD display");
    board_display = display;
    const lv_draw_buf_t *buffer = lv_display_get_buf_active(display);
    ESP_RETURN_ON_FALSE(buffer && esp_ptr_dma_capable(buffer->data), ESP_ERR_NOT_SUPPORTED,
                        TAG, "LCD draw buffer is not SPI DMA capable");
    ESP_RETURN_ON_ERROR(esp_lv_adapter_set_area_rounder_cb(display, round_panel_area, NULL), TAG,
                        "Set LCD area alignment");

    const bsp_display_cfg_t touch_orientation = {
        .touch_flags = {.mirror_x = 1, .mirror_y = 1},
    };
    esp_lcd_touch_handle_t touch;
    ESP_RETURN_ON_ERROR(bsp_touch_new(&touch_orientation, &touch), TAG, "Initialize LCD touch");
    const esp_lv_adapter_touch_config_t touch_config = ESP_LV_ADAPTER_TOUCH_DEFAULT_CONFIG(display, touch);
    lv_indev_t *touch_input = esp_lv_adapter_register_touch(&touch_config);
    ESP_RETURN_ON_FALSE(touch_input, ESP_FAIL, TAG, "Register LCD touch");
    original_touch_read = lv_indev_get_read_cb(touch_input);
    ESP_RETURN_ON_FALSE(original_touch_read, ESP_FAIL, TAG, "Read LCD touch callback");
    lv_indev_set_read_cb(touch_input, read_touch_with_activity);
    ESP_RETURN_ON_ERROR(bsp_display_brightness_set(AWAKE_BRIGHTNESS), TAG, "Initialize LCD brightness");
    ESP_RETURN_ON_ERROR(esp_lv_adapter_start(), TAG, "Start LVGL adapter");
    ESP_LOGI(TAG, "LCD DMA buffer ready (%d lines)", LCD_BUFFER_LINES);
    return ESP_OK;
}

bool board_ui_set_display_off(bool off)
{
    if (display_panel == NULL) {
        return false;
    }
    if (off == display_is_off) {
        return true;
    }

    if (off) {
        esp_err_t err = esp_lv_adapter_pause(500);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Couldn't pause display updates: %s", esp_err_to_name(err));
            return false;
        }
        // The panel IO drains any queued pixel transfers before sending the off command.
        err = esp_lcd_panel_disp_on_off(display_panel, false);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Couldn't turn off the display: %s", esp_err_to_name(err));
            err = esp_lv_adapter_resume();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Couldn't restore display updates: %s", esp_err_to_name(err));
            }
            return false;
        }
    } else {
        esp_err_t err = esp_lcd_panel_disp_on_off(display_panel, true);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Couldn't turn on the display: %s", esp_err_to_name(err));
            return false;
        }
        err = esp_lv_adapter_resume();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Couldn't resume display updates: %s", esp_err_to_name(err));
            err = esp_lcd_panel_disp_on_off(display_panel, false);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Couldn't turn the display off again: %s", esp_err_to_name(err));
            }
            return false;
        }
    }

    display_is_off = off;
    return true;
}

void board_ui_prepare_standby(void)
{
    esp_err_t err = esp_lcd_panel_disp_sleep(display_panel, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Couldn't put the display controller in standby: %s", esp_err_to_name(err));
    }
}

// One code-drawn sprite: no frame sheets, theme assets, or animation engine.
static const char *pixels[] = {
    "....GGG......GGG....", "...GWWWG....GWWWG...",
    "...GWKWG....GWKWG...", "..GGWWWGGGGGGWWWGG..",
    "..GGGGGGGGGGGGGGGG..", ".GGGLLGGGGGGGGLLGGG.",
    ".GGGGGGGGGGGGGGGGGG.", ".GPPGGGGGGGGGGGGPPG.",
    ".GGGGGGGGGGGGGGGGGG.", "..GGGGKKKKKKKKGGGG..",
    "..GGGGGLLLLLLGGGGG..", "...GGGLLLLLLLLGGG...",
    "..GGGGLLLLLLLLGGGG..", ".GGGGGLLLLLLLLGGGGG.",
    ".GGGG..........GGGG.", "GGGGGG........GGGGGG",
};

static lv_obj_t *block(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, lv_color_hex(color), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font)
{
    lv_obj_t *obj = lv_label_create(parent);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(0xE4F2E9), 0);
    lv_obj_set_style_text_align(obj, LV_TEXT_ALIGN_CENTER, 0);
    return obj;
}

static void refresh_footer(void)
{
    if (battery_percent <= 100) {
        lv_label_set_text_fmt(footer, "%s  |  %u%%%s", selected_volume ? "Voice on" : "Muted",
                              battery_percent, battery_charging ? " +" : "");
    } else {
        lv_label_set_text_static(footer, selected_volume ? "Voice on" : "Muted");
    }
}

// Only the small mouth changes, and only when audio crosses the open threshold.
static void update_mouth(lv_timer_t *timer)
{
    (void)timer;
    bool open = (active_state == BOARD_UI_LISTENING || speaking) && atomic_load(&audio_level) >= 12;
    int height = open ? 20 : 10;
    if (lv_obj_get_height(mouth) != height) {
        lv_obj_set_height(mouth, height);
    }
}

void board_ui_init(unsigned volume)
{
    bsp_display_lock(UINT32_MAX);
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    selected_volume = volume;
    frog = lv_obj_create(screen);
    lv_obj_remove_style_all(frog);
    lv_obj_remove_flag(frog, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(frog, 200, 160);
    for (unsigned y = 0; y < sizeof(pixels) / sizeof(pixels[0]); ++y) {
        for (unsigned x = 0; pixels[y][x];) {
            char color = pixels[y][x];
            unsigned start = x++;
            while (pixels[y][x] && pixels[y][x] == color) { ++x; }
            if (color == '.') { continue; }
            uint32_t rgb = color == 'G' ? 0x67C94C : color == 'L' ? 0xB6E78C :
                           color == 'W' ? 0xF5FAE9 : color == 'P' ? 0xEF91A0 : 0x163A2B;
            block(frog, start * 10, y * 10, (x - start) * 10, 10, rgb);
        }
    }
    mouth = block(frog, 60, 90, 80, 10, 0x163A2B);
    status_label = label(screen, &lv_font_montserrat_22);
    body = lv_obj_create(screen);
    lv_obj_remove_style_all(body);
    lv_obj_set_width(body, 300);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_AUTO);
    detail_label = label(body, &lv_font_montserrat_18);
    lv_obj_set_width(detail_label, lv_pct(100));
    lv_label_set_long_mode(detail_label, LV_LABEL_LONG_WRAP);
    footer = label(screen, &lv_font_montserrat_18);
    lv_obj_align(footer, LV_ALIGN_TOP_MID, 0, 400);
    lv_obj_set_style_text_color(footer, lv_color_hex(0x8DAB97), 0);
    refresh_footer();
    lv_timer_create(update_mouth, 100, NULL);
    bsp_display_unlock();
    board_ui_show(BOARD_UI_CONNECTING, NULL);
}

void board_ui_show(board_ui_state_t state, const char *detail)
{
    static const char *titles[] = {"Wi-Fi setup", "Connecting...", "", "Listening...",
                                    "Release the button", "Thinking...", "", "Try again"};
    if ((unsigned)state >= sizeof(titles) / sizeof(titles[0]) || bsp_display_lock(UINT32_MAX) != ESP_OK) {
        return;
    }
    active_state = state;
    speaking = false;
    atomic_store(&audio_level, 0);
    lv_obj_set_height(mouth, 10);
    bool compact = state == BOARD_UI_SETUP || state == BOARD_UI_REPLY || state == BOARD_UI_ERROR;
    lv_obj_align(frog, LV_ALIGN_TOP_MID, 0, state == BOARD_UI_READY ? 145 : compact ? 45 : 110);
    lv_obj_align(status_label, LV_ALIGN_TOP_MID, 0, compact ? 214 : 290);
    lv_label_set_text_static(status_label, titles[state]);
    lv_obj_set_size(body, 300, compact ? 145 : 60);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, compact ? 244 : 325);
    lv_label_set_text(detail_label, detail ? detail : "");
    lv_obj_set_style_text_align(detail_label, state == BOARD_UI_REPLY ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
    bsp_display_unlock();
}

void board_ui_set_volume(unsigned volume)
{
    if (bsp_display_lock(250) == ESP_OK) {
        selected_volume = volume;
        refresh_footer();
        bsp_display_unlock();
    }
}

void board_ui_set_battery(unsigned percent, bool charging)
{
    if (bsp_display_lock(250) == ESP_OK) {
        battery_percent = percent;
        battery_charging = charging;
        refresh_footer();
        bsp_display_unlock();
    }
}

void board_ui_set_audio_level(unsigned level)
{
    atomic_store(&audio_level, level);
}

void board_ui_set_speaking(bool value)
{
    if (bsp_display_lock(250) == ESP_OK) {
        speaking = value;
        bsp_display_unlock();
    }
}
