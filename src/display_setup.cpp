#include "display_setup.h"

#include <assert.h>
#include <cmath>
#include <cstring>

#include <esp_timer.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_rgb.h>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <esp_log.h>
#include <driver/i2c_master.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <lvgl.h>

#include "app_config.h"
#include "lcd_config.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_gt911.h"
#include "ui/ui.h"
#include "ui_scale_helpers.h"

static esp_lcd_panel_handle_t lcd_handle = nullptr;
static SemaphoreHandle_t sem_frame_buf_complete;
static SemaphoreHandle_t sem_vsync;
static esp_lcd_touch_handle_t touch_handle = NULL;
static i2c_master_bus_handle_t i2c_bus_handle = NULL;
static bool display_backlight_on = false;
static constexpr uint8_t DIM_BRIGHTNESS_PERCENT = 50; // Adjust the dimmed brightness here (0-100).
static_assert(DIM_BRIGHTNESS_PERCENT <= 100, "Dim brightness must be between 0 and 100");
static uint8_t display_brightness_percent = 100;
static constexpr ledc_mode_t BACKLIGHT_SPEED_MODE = LEDC_LOW_SPEED_MODE;
static constexpr ledc_timer_t BACKLIGHT_TIMER = LEDC_TIMER_1;
static constexpr ledc_channel_t BACKLIGHT_CHANNEL = LEDC_CHANNEL_1;
static constexpr uint32_t BACKLIGHT_FULL_DUTY = 1U << 10;

static void applyDisplayBrightness()
{
    const uint32_t duty = display_backlight_on
        ? BACKLIGHT_FULL_DUTY * display_brightness_percent / 100U : 0U;
    ESP_ERROR_CHECK(ledc_set_duty(BACKLIGHT_SPEED_MODE, BACKLIGHT_CHANNEL, duty));
    ESP_ERROR_CHECK(ledc_update_duty(BACKLIGHT_SPEED_MODE, BACKLIGHT_CHANNEL));
    ESP_LOGI("DISPLAY", "Backlight %s; selected brightness %u%%",
             display_backlight_on ? "on" : "off", static_cast<unsigned>(display_brightness_percent));
}

static void initializeDisplayBacklightControl()
{
    // Match Guition's GPIO52, 20 kHz, 10-bit LEDC configuration.
    ledc_timer_config_t timer = {};
    timer.speed_mode = BACKLIGHT_SPEED_MODE;
    timer.timer_num = BACKLIGHT_TIMER;
    timer.duty_resolution = LEDC_TIMER_10_BIT;
    timer.freq_hz = 20000;
    timer.clk_cfg = LEDC_AUTO_CLK;
    ESP_ERROR_CHECK(ledc_timer_config(&timer));

    ledc_channel_config_t channel = {};
    channel.gpio_num = LCD_PIN_NUM_BCKL;
    channel.speed_mode = BACKLIGHT_SPEED_MODE;
    channel.channel = BACKLIGHT_CHANNEL;
    channel.timer_sel = BACKLIGHT_TIMER;
    channel.duty = 0;
    channel.hpoint = 0;
    channel.flags.output_invert = LCD_BCKL_ON_LEVEL == 0;
    ESP_ERROR_CHECK(ledc_channel_config(&channel));
}

static void setDisplayBacklight(bool enabled)
{
    display_backlight_on = enabled;
    applyDisplayBrightness();
}

static void toggleDisplayBacklight()
{
    setDisplayBacklight(!display_backlight_on);
}

static void onDimButtonEvent(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_CLICKED) {
        // main_but_dim acts as a simple backlight toggle for the panel.
        toggleDisplayBacklight();
    }
}

static void onDim50ButtonEvent(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_CLICKED) {
        display_brightness_percent = display_brightness_percent == 100 ? DIM_BRIGHTNESS_PERCENT : 100;
        applyDisplayBrightness();
    }
}

static bool lcdVsyncEvent(esp_lcd_panel_handle_t panel, const esp_lcd_rgb_panel_event_data_t *event_data, void *user_data)
{
    (void)panel;
    (void)event_data;
    (void)user_data;

    BaseType_t high_task_awoken = pdFALSE;
    xSemaphoreGiveFromISR(sem_vsync, &high_task_awoken);
    return high_task_awoken == pdTRUE;
}

// Bounce-buffer refill switches the read source at this callback; the other
// framebuffer is then safe for LVGL to reuse.
static bool lcdFrameBufCompleteEvent(esp_lcd_panel_handle_t panel, const esp_lcd_rgb_panel_event_data_t *event_data, void *user_data)
{
    (void)panel;
    (void)event_data;
    (void)user_data;

    BaseType_t high_task_awoken = pdFALSE;
    xSemaphoreGiveFromISR(sem_frame_buf_complete, &high_task_awoken);
    return high_task_awoken == pdTRUE;
}

static void lcdIncreaseLvglTick(void *arg)
{
    (void)arg;
    lv_tick_inc(2);
}

static void lvglFlush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    esp_lcd_panel_handle_t panel_handle = lcd_handle;
    const int offsetx1 = area->x1;
    const int offsetx2 = area->x2;
    const int offsety1 = area->y1;
    const int offsety2 = area->y2;

    // Non-final flushes of a DIRECT-mode refresh already rendered into the same
    // off-screen buffer as the upcoming final flush; only the final one needs to
    // request the physical framebuffer switch.
    if (!lv_display_flush_is_last(disp)) {
        lv_display_flush_ready(disp);
        return;
    }

    // Discard any stale signal from a previous cycle so the wait below only
    // observes the event caused by the draw_bitmap() call that follows.
    xSemaphoreTake(sem_frame_buf_complete, 0);

    // px_map is one of the panel's own framebuffers, so this only flips cur_fb_index;
    // no pixel data is CPU-copied here.
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel_handle, offsetx1, offsety1, offsetx2 + 1, offsety2 + 1, px_map));

    // Wait for scanout to switch buffers before LVGL redraws the other one.
    xSemaphoreTake(sem_frame_buf_complete, portMAX_DELAY);

    lv_display_flush_ready(disp);
}

static void myInputRead(lv_indev_t *indev, lv_indev_data_t *data)
{
    (void)indev;

    esp_lcd_touch_point_data_t points[5] = {};
    uint8_t count = 0;
    if (esp_lcd_touch_get_data(touch_handle, points, &count, 5) == ESP_OK && count > 0) {
        data->point.x = points[0].x;
        data->point.y = points[0].y;
        data->state = LV_INDEV_STATE_PRESSED;
        return;
    }

    data->state = LV_INDEV_STATE_RELEASED;
}

static void i2cInitialize()
{
    i2c_master_bus_config_t i2c_mst_config;
    memset(&i2c_mst_config, 0, sizeof(i2c_mst_config));
    i2c_mst_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_mst_config.i2c_port = static_cast<i2c_port_num_t>(I2C_MASTER_NUM);
    i2c_mst_config.scl_io_num = static_cast<gpio_num_t>(I2C_MASTER_SCL_IO);
    i2c_mst_config.sda_io_num = static_cast<gpio_num_t>(I2C_MASTER_SDA_IO);
    i2c_mst_config.glitch_ignore_cnt = 7;
    i2c_mst_config.flags.enable_internal_pullup = 1;
    ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_mst_config, &i2c_bus_handle));
}

static void touchInitialize()
{
    esp_lcd_panel_io_i2c_config_t tio_cfg;
    esp_lcd_panel_io_handle_t tio_handle;
    esp_lcd_touch_config_t tp_cfg;

    // Guition leaves GT911 reset/interrupt unconnected to the driver.
    // Probe both documented 7-bit addresses before creating the panel IO.
    uint16_t address = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS;
    if (i2c_master_probe(i2c_bus_handle, address, 100) != ESP_OK) {
        address = ESP_LCD_TOUCH_IO_I2C_GT911_ADDRESS_BACKUP;
        ESP_ERROR_CHECK(i2c_master_probe(i2c_bus_handle, address, 100));
    }

    memset(&tio_cfg, 0, sizeof(tio_cfg));
    tio_cfg.dev_addr = address;
    tio_cfg.control_phase_bytes = 1;
    tio_cfg.dc_bit_offset = 0;
    tio_cfg.lcd_cmd_bits = 16;
    tio_cfg.lcd_param_bits = 0;
    tio_cfg.flags.disable_control_phase = 1;
    tio_cfg.flags.dc_low_on_data = 0;
    tio_cfg.on_color_trans_done = NULL;
    tio_cfg.scl_speed_hz = I2C_MASTER_FREQ_HZ;
    tio_cfg.user_ctx = NULL;

    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus_handle, &tio_cfg, &tio_handle));

    memset(&tp_cfg, 0, sizeof(tp_cfg));
    tp_cfg.x_max = LCD_HRES;
    tp_cfg.y_max = LCD_VRES;
    tp_cfg.rst_gpio_num = static_cast<gpio_num_t>(-1);
    tp_cfg.int_gpio_num = static_cast<gpio_num_t>(-1);
    tp_cfg.levels.reset = 0;
    tp_cfg.levels.interrupt = 0;
    tp_cfg.flags.swap_xy = 0;
    tp_cfg.flags.mirror_x = 0;
    tp_cfg.flags.mirror_y = 0;

    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_gt911(tio_handle, &tp_cfg, &touch_handle));

    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, myInputRead);
}

void initializeDisplaySystem()
{
    i2cInitialize();

    sem_frame_buf_complete = xSemaphoreCreateBinary();
    assert(sem_frame_buf_complete);
    sem_vsync = xSemaphoreCreateBinary();
    assert(sem_vsync);

    initializeDisplayBacklightControl();

    esp_lcd_panel_handle_t panel_handle = NULL;
    esp_lcd_rgb_panel_config_t panel_config;
    memset(&panel_config, 0, sizeof(esp_lcd_rgb_panel_config_t));

    panel_config.data_width = 16;
    panel_config.num_fbs = 2;
    panel_config.clk_src = LCD_CLK_SRC_DEFAULT;
    panel_config.disp_gpio_num = (gpio_num_t)-1;
    panel_config.pclk_gpio_num = (gpio_num_t)LCD_PIN_NUM_CLK;
    panel_config.vsync_gpio_num = (gpio_num_t)LCD_PIN_NUM_VSYNC;
    panel_config.hsync_gpio_num = (gpio_num_t)LCD_PIN_NUM_HSYNC;
    panel_config.de_gpio_num = (gpio_num_t)LCD_PIN_NUM_DE;
    panel_config.data_gpio_nums[0] = (gpio_num_t)LCD_PIN_NUM_D00;
    panel_config.data_gpio_nums[1] = (gpio_num_t)LCD_PIN_NUM_D01;
    panel_config.data_gpio_nums[2] = (gpio_num_t)LCD_PIN_NUM_D02;
    panel_config.data_gpio_nums[3] = (gpio_num_t)LCD_PIN_NUM_D03;
    panel_config.data_gpio_nums[4] = (gpio_num_t)LCD_PIN_NUM_D04;
    panel_config.data_gpio_nums[5] = (gpio_num_t)LCD_PIN_NUM_D05;
    panel_config.data_gpio_nums[6] = (gpio_num_t)LCD_PIN_NUM_D06;
    panel_config.data_gpio_nums[7] = (gpio_num_t)LCD_PIN_NUM_D07;
    panel_config.data_gpio_nums[8] = (gpio_num_t)LCD_PIN_NUM_D08;
    panel_config.data_gpio_nums[9] = (gpio_num_t)LCD_PIN_NUM_D09;
    panel_config.data_gpio_nums[10] = (gpio_num_t)LCD_PIN_NUM_D10;
    panel_config.data_gpio_nums[11] = (gpio_num_t)LCD_PIN_NUM_D11;
    panel_config.data_gpio_nums[12] = (gpio_num_t)LCD_PIN_NUM_D12;
    panel_config.data_gpio_nums[13] = (gpio_num_t)LCD_PIN_NUM_D13;
    panel_config.data_gpio_nums[14] = (gpio_num_t)LCD_PIN_NUM_D14;
    panel_config.data_gpio_nums[15] = (gpio_num_t)LCD_PIN_NUM_D15;

    memset(&panel_config.timings, 0, sizeof(esp_lcd_rgb_timing_t));
    panel_config.timings.pclk_hz = LCD_PIXEL_CLOCK_HZ;
    panel_config.timings.h_res = LCD_HRES;
    panel_config.timings.v_res = LCD_VRES;
    panel_config.timings.hsync_back_porch = LCD_HSYNC_BACK_PORCH;
    panel_config.timings.hsync_front_porch = LCD_HSYNC_FRONT_PORCH;
    panel_config.timings.hsync_pulse_width = LCD_HSYNC_PULSE_WIDTH;
    panel_config.timings.vsync_back_porch = LCD_VSYNC_BACK_PORCH;
    panel_config.timings.vsync_front_porch = LCD_VSYNC_FRONT_PORCH;
    panel_config.timings.vsync_pulse_width = LCD_VSYNC_PULSE_WIDTH;
    panel_config.timings.flags.pclk_active_neg = true;
    panel_config.timings.flags.hsync_idle_low = false;
    panel_config.timings.flags.pclk_idle_high = LCD_CLK_IDLE_HIGH;
    panel_config.timings.flags.de_idle_high = LCD_DE_IDLE_HIGH;
    panel_config.timings.flags.vsync_idle_low = false;
    panel_config.flags.bb_invalidate_cache = true;
    panel_config.flags.disp_active_low = false;
    panel_config.flags.double_fb = true;
    panel_config.flags.no_fb = false;
    panel_config.flags.refresh_on_demand = false;
    panel_config.flags.fb_in_psram = true;
    // Keep the verified bounce-buffer handoff used by this application.
    // Ten lines per buffer leave internal RAM available for Wi-Fi and HTTPS.
    panel_config.bounce_buffer_size_px = LCD_HRES * 10;
    panel_config.dma_burst_size = 64;

    ESP_ERROR_CHECK(esp_lcd_new_rgb_panel(&panel_config, &panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_handle));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_handle));
    lcd_handle = panel_handle;

    #if LCD_PIN_NUM_BCKL >= 0
    setDisplayBacklight(true);
    #endif

    lv_init();
    lv_display_t *display = lv_display_create(LCD_HRES, LCD_VRES);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);

    // LVGL renders full frames straight into the RGB panel's own two framebuffers, so
    // esp_lcd_panel_draw_bitmap() can hand off via cur_fb_index instead of a CPU copy
    // into whichever buffer the DMA is currently scanning out (see lvglFlush()).
    void *buf1 = NULL;
    void *buf2 = NULL;
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_get_frame_buffer(panel_handle, 2, &buf1, &buf2));
    const size_t draw_buffer_sz = LCD_HRES * LCD_VRES * sizeof(uint16_t);

    assert(buf1);
    assert(buf2);
    lv_display_set_buffers(display, buf1, buf2, draw_buffer_sz, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(display, lvglFlush);

    esp_lcd_rgb_panel_event_callbacks_t cbs;
    memset(&cbs, 0, sizeof(esp_lcd_rgb_panel_event_callbacks_t));
    cbs.on_vsync = lcdVsyncEvent;
    cbs.on_frame_buf_complete = lcdFrameBufCompleteEvent;
    ESP_ERROR_CHECK(esp_lcd_rgb_panel_register_event_callbacks(panel_handle, &cbs, display));

    esp_timer_create_args_t lvgl_tick_timer_args;
    memset(&lvgl_tick_timer_args, 0, sizeof(esp_timer_create_args_t));
    lvgl_tick_timer_args.callback = &lcdIncreaseLvglTick;
    lvgl_tick_timer_args.name = "lvgl_tick";
    esp_timer_handle_t lvgl_tick_timer = NULL;
    ESP_ERROR_CHECK(esp_timer_create(&lvgl_tick_timer_args, &lvgl_tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(lvgl_tick_timer, 2 * 1000));

    ui_init();
    if (objects.main_but_dim != NULL) {
        lv_obj_add_event_cb(objects.main_but_dim, onDimButtonEvent, LV_EVENT_CLICKED, NULL);
    }
    if (objects.main_but_dim50 != NULL) {
        lv_obj_add_event_cb(objects.main_but_dim50, onDim50ButtonEvent, LV_EVENT_CLICKED, NULL);
    }
    configureScaleBandsFromThresholds();
    syncArcRangesFromScales();
    applyAllScaleLabels();
    initEngineRpmDotAnimation();
    initArcSmoothingAnimation();
    touchInitialize();
}

void readTouchInput()
{
    // Cap GT911 I2C polling well above human touch response so the main loop
    // isn't forced to do an I2C transaction on every tick.
    static constexpr int64_t TOUCH_POLL_INTERVAL_US = 50 * 1000;
    static int64_t last_poll_time_us = 0;

    if (touch_handle == NULL) {
        return;
    }

    const int64_t now_us = esp_timer_get_time();
    if (now_us - last_poll_time_us < TOUCH_POLL_INTERVAL_US) {
        return;
    }
    last_poll_time_us = now_us;

    esp_lcd_touch_read_data(touch_handle);
}
