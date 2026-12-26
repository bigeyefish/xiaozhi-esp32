#include "wifi_board.h"
#include "codecs/box_audio_codec.h"
#include "display/lcd_display.h"
#include "display/emote_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "i2c_device.h"
#include "esp32_camera.h"
#include "mcp_server.h"
#include "power_save_timer.h"
#include "press_to_talk_mcp_tool.h"
#include "workbench_page.h"

#include <atomic>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_lcd_panel_vendor.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_touch_ft5x06.h>
#include <esp_lvgl_port.h>
#include <lvgl.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstdlib>

#define TAG "LichuangDevBoard"

class Pca9557 : public I2cDevice {
public:
    Pca9557(i2c_master_bus_handle_t i2c_bus, uint8_t addr) : I2cDevice(i2c_bus, addr) {
        WriteReg(0x01, 0x03);
        WriteReg(0x03, 0xf8);
    }

    void SetOutputState(uint8_t bit, uint8_t level) {
        uint8_t data = ReadReg(0x01);
        data = (data & ~(1 << bit)) | (level << bit);
        WriteReg(0x01, data);
    }
};

class CustomAudioCodec : public BoxAudioCodec {
private:
    Pca9557* pca9557_;

public:
    CustomAudioCodec(i2c_master_bus_handle_t i2c_bus, Pca9557* pca9557)
        : BoxAudioCodec(i2c_bus, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
                        AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
                        AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, GPIO_NUM_NC,
                        AUDIO_CODEC_ES8311_ADDR, AUDIO_CODEC_ES7210_ADDR, AUDIO_INPUT_REFERENCE,
                        28.0f,  // Physical MIC1 gain
                        2,      // Physical MIC3 is the playback reference input
                        0.0f),
          pca9557_(pca9557) {}

    virtual void EnableOutput(bool enable) override {
        BoxAudioCodec::EnableOutput(enable);
        if (enable) {
            pca9557_->SetOutputState(1, 1);
        } else {
            pca9557_->SetOutputState(1, 0);
        }
    }
};

class LichuangDevBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t i2c_bus_;
    i2c_master_dev_handle_t pca9557_handle_;
    Button boot_button_;
    Display* display_;
    Pca9557* pca9557_;
    Esp32Camera* camera_;
    PowerSaveTimer* power_save_timer_ = nullptr;
    PressToTalkMcpTool* press_to_talk_tool_ = nullptr;
    esp_lcd_touch_handle_t touch_handle_ = nullptr;
    i2c_master_dev_handle_t imu_dev_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    bool display_forced_sleep_ = false;
    std::atomic<bool> workbench_active_{false};
    WorkbenchSnapshot workbench_snap_;

    void InitializePowerSaveTimer() {
        // 10 minutes idle -> turn off LCD backlight while keeping wake word detection active (cpu_max_freq = -1).
        power_save_timer_ = new PowerSaveTimer(-1, 600, -1);
        power_save_timer_->OnEnterSleepMode([this]() {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(0);
        });
        power_save_timer_->OnExitSleepMode([this]() {
            if (display_forced_sleep_) {
                return;
            }
            GetDisplay()->SetPowerSaveMode(false);
            GetBacklight()->RestoreBrightness();
        });
        power_save_timer_->SetEnabled(true);
    }

    esp_err_t ImuRead(uint8_t reg, uint8_t* data, size_t len) {
        return i2c_master_transmit_receive(imu_dev_, &reg, 1, data, len, 50);
    }

    esp_err_t ImuWrite(uint8_t reg, uint8_t val) {
        const uint8_t buf[] = {reg, val};
        return i2c_master_transmit(imu_dev_, buf, sizeof(buf), 50);
    }

    bool ReadImuAccelMg(int& x_mg, int& y_mg, int& z_mg) {
        if (imu_dev_ == nullptr) {
            return false;
        }
        uint8_t raw[6] = {};
        if (ImuRead(0x35, raw, sizeof(raw)) != ESP_OK) {
            return false;
        }
        auto decode = [](const uint8_t* p) -> int16_t {
            return static_cast<int16_t>(static_cast<uint16_t>(p[0]) |
                                        (static_cast<uint16_t>(p[1]) << 8));
        };
        // +/-8g range -> 4096 LSB/g
        x_mg = static_cast<int>(decode(raw)) * 1000 / 4096;
        y_mg = static_cast<int>(decode(raw + 2)) * 1000 / 4096;
        z_mg = static_cast<int>(decode(raw + 4)) * 1000 / 4096;
        return true;
    }

    void InitializeImu() {
        for (uint8_t addr : {uint8_t{0x6A}, uint8_t{0x6B}}) {
            if (i2c_master_probe(i2c_bus_, addr, 50) != ESP_OK) {
                continue;
            }
            i2c_device_config_t cfg = {};
            cfg.device_address = addr;
            cfg.scl_speed_hz = 400000;
            if (i2c_master_bus_add_device(i2c_bus_, &cfg, &imu_dev_) != ESP_OK) {
                imu_dev_ = nullptr;
                continue;
            }
            uint8_t who_am_i = 0;
            if (ImuRead(0x00, &who_am_i, 1) == ESP_OK && who_am_i == 0x05) {
                // QMI8658: auto-increment, +/-8g @ 250Hz, accel enabled
                if (ImuWrite(0x02, 0x60) == ESP_OK &&
                    ImuWrite(0x03, 0x25) == ESP_OK &&
                    ImuWrite(0x08, 0x01) == ESP_OK) {
                    vTaskDelay(pdMS_TO_TICKS(20));
                    int x = 0, y = 0, z = 0;
                    if (ReadImuAccelMg(x, y, z)) {
                        ESP_LOGI(TAG, "QMI8658 initialized at 0x%02X (accel x=%d y=%d z=%d mg)",
                                 addr, x, y, z);
                    } else {
                        ESP_LOGI(TAG, "QMI8658 initialized at 0x%02X", addr);
                    }
                    return;
                }
            }
            i2c_master_bus_rm_device(imu_dev_);
            imu_dev_ = nullptr;
        }
        ESP_LOGW(TAG, "QMI8658 IMU not found, face-down detection disabled");
    }

    static void SensorsTaskEntry(void* arg) {
        static_cast<LichuangDevBoard*>(arg)->SensorsTaskLoop();
        vTaskDelete(nullptr);
    }

    void SetWorkbenchActive(bool active) {
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        bool prev = workbench_active_.exchange(active);
        if (prev == active) {
            return;
        }
        if (active) {
            ESP_LOGI(TAG, "Switching display -> Workbench page");
            emote::SetExternalRenderActive(true);
            vTaskDelay(pdMS_TO_TICKS(40));
            RenderWorkbenchNow(true);
        } else {
            ESP_LOGI(TAG, "Switching display -> Emote page");
            emote::SetExternalRenderActive(false);
            if (display_ != nullptr) {
                static_cast<emote::EmoteDisplay*>(display_)->RefreshAll();
            }
        }
#else
        (void)active;
#endif
    }

    void RenderWorkbenchNow(bool fetch_remote) {
#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        if (!workbench_active_.load() || panel_ == nullptr) {
            return;
        }
        auto* ch = Application::GetInstance().GetCompanionChannel();
        if (fetch_remote && ch != nullptr) {
            ch->FetchWorkbenchSnapshot(workbench_snap_);
        }
        potato_workbench::RenderState st;
        st.online = (ch != nullptr && ch->IsChannelOnline());
        auto* codec = GetAudioCodec();
        st.volume = (codec != nullptr) ? codec->output_volume() : 0;
        auto* bl = GetBacklight();
        st.brightness = (bl != nullptr) ? static_cast<int>(bl->brightness()) : 0;
        st.snapshot = workbench_snap_;
        potato_workbench::Render(panel_, st);
#else
        (void)fetch_remote;
#endif
    }

    void SensorsTaskLoop() {
        constexpr int kPollMs = 40;
        constexpr int kImuEveryTicks = 2;       // 80ms (responsive for shake & posture)
        constexpr int kPostureDebounce = 10;    // 800ms stable
        constexpr int kShakeDeltaMg = 1400;     // |dx|+|dy|+|dz| threshold per 80ms sample
        constexpr int64_t kShakeWindowMs = 500;
        constexpr int64_t kShakeCooldownMs = 2500;
        constexpr int kPokeTaps = 3;
        constexpr int64_t kTapGapMs = 400;
        constexpr int64_t kLongPressMs = 700;
        constexpr int kStrokePx = 24;
        constexpr int kSwipePx = 55;
        constexpr int64_t kWorkbenchRenderMs = 1000;
        constexpr int64_t kWorkbenchFetchMs = 5000;

        int tick = 0;
        bool face_down = false;
        int posture_streak = 0;
        bool has_prev_imu = false;
        int prev_x = 0, prev_y = 0, prev_z = 0;
        int shake_hits = 0;
        int64_t shake_window_start_ms = 0;
        int64_t last_shake_ms = 0;

        int64_t last_wb_render_ms = 0;
        int64_t last_wb_fetch_ms = 0;

        bool touching = false;
        int start_x = 0, start_y = 0, last_x = 0, curr_x = 0, curr_y = 0;
        int64_t down_ms = 0;
        bool moved = false;
        bool long_press_fired = false;
        int direction = 0;
        int turns = 0;
        int taps = 0;
        int64_t tap_deadline_ms = 0;

        auto emit_touch = [](const char* gesture) {
            Application::GetInstance().Schedule([gesture]() {
                Application::GetInstance().OnTouchGesture(gesture);
            });
        };

        while (true) {
            vTaskDelay(pdMS_TO_TICKS(kPollMs));
            int64_t now_ms = esp_timer_get_time() / 1000;

            // Auto-exit workbench page when voice interaction or notification starts.
            if (workbench_active_.load() &&
                Application::GetInstance().GetDeviceState() != kDeviceStateIdle) {
                SetWorkbenchActive(false);
            }

            // 1. QMI8658 posture + shake check (80ms)
            if (imu_dev_ != nullptr && (++tick % kImuEveryTicks == 0)) {
                int x = 0, y = 0, z = 0;
                if (ReadImuAccelMg(x, y, z)) {
                    bool flat_down = (z < -750 && std::abs(x) < 400 && std::abs(y) < 400);
                    bool clearly_up = (z > -450);
                    bool candidate = face_down ? !clearly_up : flat_down;
                    if (candidate != face_down) {
                        if (++posture_streak >= kPostureDebounce) {
                            face_down = candidate;
                            posture_streak = 0;
                            ESP_LOGI(TAG, "Posture -> %s (x=%d y=%d z=%d mg)",
                                     face_down ? "face_down" : "face_up", x, y, z);
                            if (face_down) {
                                touching = false;
                                taps = 0;
                                tap_deadline_ms = 0;
                                if (workbench_active_.load()) {
                                    SetWorkbenchActive(false);
                                }
                            }
                            bool next_state = face_down;
                            Application::GetInstance().Schedule([next_state]() {
                                Application::GetInstance().OnPostureChanged(next_state);
                            });
                        }
                    } else {
                        posture_streak = 0;
                    }

                    // Shake detection (suppressed while face-down)
                    if (has_prev_imu && !face_down) {
                        int delta = std::abs(x - prev_x) + std::abs(y - prev_y) + std::abs(z - prev_z);
                        if (delta >= kShakeDeltaMg) {
                            if (shake_hits == 0 || (now_ms - shake_window_start_ms > kShakeWindowMs)) {
                                shake_hits = 1;
                                shake_window_start_ms = now_ms;
                            } else {
                                ++shake_hits;
                            }
                            if (shake_hits >= 2 && (now_ms - last_shake_ms >= kShakeCooldownMs)) {
                                shake_hits = 0;
                                last_shake_ms = now_ms;
                                ESP_LOGI(TAG, "Shake detected (delta=%d mg)", delta);
                                if (workbench_active_.load()) {
                                    SetWorkbenchActive(false);
                                }
                                emit_touch("shake");
                            }
                        } else if (shake_hits > 0 && (now_ms - shake_window_start_ms > kShakeWindowMs)) {
                            shake_hits = 0;
                        }
                    }
                    prev_x = x;
                    prev_y = y;
                    prev_z = z;
                    has_prev_imu = true;
                }
            }

            // Periodic workbench refresh while active and not face-down.
            if (workbench_active_.load() && !face_down) {
                bool need_fetch = (now_ms - last_wb_fetch_ms >= kWorkbenchFetchMs);
                if (need_fetch || (now_ms - last_wb_render_ms >= kWorkbenchRenderMs)) {
                    RenderWorkbenchNow(need_fetch);
                    last_wb_render_ms = now_ms;
                    if (need_fetch) {
                        last_wb_fetch_ms = now_ms;
                    }
                }
            }

            // 2. FT5x06 touch gesture recognizer (40ms, suppressed while face-down)
            if (touch_handle_ == nullptr || face_down) {
                continue;
            }
            esp_lcd_touch_point_data_t points[2] = {};
            uint8_t count = 0;
            bool pressed = false;
            int px = 0, py = 0;
            if (esp_lcd_touch_read_data(touch_handle_) == ESP_OK &&
                esp_lcd_touch_get_data(touch_handle_, points, &count, 2) == ESP_OK &&
                count > 0) {
                pressed = true;
                px = static_cast<int>(points[0].x);
                py = static_cast<int>(points[0].y);
            }

            if (pressed && !touching) {
                touching = true;
                start_x = last_x = curr_x = px;
                start_y = curr_y = py;
                down_ms = now_ms;
                moved = false;
                long_press_fired = false;
                direction = 0;
                turns = 0;
                tap_deadline_ms = 0;
            } else if (pressed && touching) {
                int dx = px - last_x;
                curr_x = px;
                curr_y = py;
                int total_dx = std::abs(px - start_x);
                int total_dy = std::abs(py - start_y);
                if (!moved && (total_dx >= kStrokePx || total_dy >= kStrokePx)) {
                    moved = true;
                    taps = 0;
                }
                if (!moved && !long_press_fired && (now_ms - down_ms >= kLongPressMs)) {
                    long_press_fired = true;
                    taps = 0;
                    if (!workbench_active_.load()) {
                        emit_touch("long_press");
                    }
                }
                if (moved) {
                    if (dx * direction > 0) {
                        last_x = px;
                    } else if (std::abs(dx) >= kStrokePx) {
                        if (direction != 0) {
                            ++turns;
                        }
                        direction = (dx > 0) ? 1 : -1;
                        last_x = px;
                        if (turns >= 2) {
                            turns = 0;
                            if (!workbench_active_.load()) {
                                emit_touch("pet");
                            }
                        }
                    }
                }
            } else if (!pressed && touching) {
                touching = false;
                int swipe_dx = std::abs(curr_x - start_x);
                int swipe_dy = std::abs(curr_y - start_y);
                if (moved && !long_press_fired && turns == 0 &&
                    swipe_dx >= kSwipePx && swipe_dx > swipe_dy * 2) {
                    WakeUpDisplay();
                    bool next_wb = !workbench_active_.load();
                    SetWorkbenchActive(next_wb);
                    last_wb_render_ms = now_ms;
                    last_wb_fetch_ms = now_ms;
                } else if (!moved && !long_press_fired && !workbench_active_.load()) {
                    ++taps;
                    if (taps >= kPokeTaps) {
                        taps = 0;
                        tap_deadline_ms = 0;
                        emit_touch("poke");
                    } else {
                        tap_deadline_ms = now_ms + kTapGapMs;
                    }
                }
            } else if (!pressed && taps > 0 && tap_deadline_ms > 0 && now_ms >= tap_deadline_ms) {
                taps = 0;
                tap_deadline_ms = 0;
                if (!workbench_active_.load()) {
                    emit_touch("tap");
                }
            }
        }
    }

    void InitializeSensorsTask() {
        if (imu_dev_ == nullptr && touch_handle_ == nullptr) {
            return;
        }
        xTaskCreate(SensorsTaskEntry, "companion_sns", 6144, this, 2, nullptr);
    }

    void InitializeI2c() {
        // Initialize I2C peripheral
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = (i2c_port_t)1,
            .sda_io_num = AUDIO_CODEC_I2C_SDA_PIN,
            .scl_io_num = AUDIO_CODEC_I2C_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = 1,
            },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));

        // Initialize PCA9557
        pca9557_ = new Pca9557(i2c_bus_, 0x19);
    }

    void InitializeSpi() {
        spi_bus_config_t buscfg = {};
        buscfg.mosi_io_num = GPIO_NUM_40;
        buscfg.miso_io_num = GPIO_NUM_NC;
        buscfg.sclk_io_num = GPIO_NUM_41;
        buscfg.quadwp_io_num = GPIO_NUM_NC;
        buscfg.quadhd_io_num = GPIO_NUM_NC;
        buscfg.max_transfer_sz = DISPLAY_WIDTH * DISPLAY_HEIGHT * sizeof(uint16_t);
        ESP_ERROR_CHECK(spi_bus_initialize(SPI3_HOST, &buscfg, SPI_DMA_CH_AUTO));
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            WakeUpDisplay();
            if (workbench_active_.load()) {
                SetWorkbenchActive(false);
            }
            auto& app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            // In press-to-talk mode the click event is handled by press down/up
            if (!press_to_talk_tool_ || !press_to_talk_tool_->IsPressToTalkEnabled()) {
                app.ToggleChatState();
            }
        });

        boot_button_.OnPressDown([this]() {
            WakeUpDisplay();
            if (press_to_talk_tool_ && press_to_talk_tool_->IsPressToTalkEnabled()) {
                Application::GetInstance().StartListening();
            }
        });
        boot_button_.OnPressUp([this]() {
            if (press_to_talk_tool_ && press_to_talk_tool_->IsPressToTalkEnabled()) {
                Application::GetInstance().StopListening();
            }
        });

#if CONFIG_USE_DEVICE_AEC
        boot_button_.OnDoubleClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateIdle) {
                app.SetAecMode(app.GetAecMode() == kAecOff ? kAecOnDeviceSide : kAecOff);
            }
        });
#endif
    }

    void InitializeSt7789Display() {
        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_lcd_panel_handle_t panel = nullptr;
        // 液晶屏控制IO初始化
        ESP_LOGD(TAG, "Install panel IO");
        esp_lcd_panel_io_spi_config_t io_config = {};
        io_config.cs_gpio_num = GPIO_NUM_NC;
        io_config.dc_gpio_num = GPIO_NUM_39;
        io_config.spi_mode = 2;
        io_config.pclk_hz = 80 * 1000 * 1000;
        io_config.trans_queue_depth = 10;
        io_config.lcd_cmd_bits = 8;
        io_config.lcd_param_bits = 8;
        ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi(SPI3_HOST, &io_config, &panel_io));

        // 初始化液晶屏驱动芯片ST7789
        ESP_LOGD(TAG, "Install LCD driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel));
        
        esp_lcd_panel_reset(panel);
        pca9557_->SetOutputState(0, 0);

        esp_lcd_panel_init(panel);
        esp_lcd_panel_invert_color(panel, true);
        esp_lcd_panel_swap_xy(panel, DISPLAY_SWAP_XY);
        esp_lcd_panel_mirror(panel, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
        esp_lcd_panel_disp_on_off(panel, true);
        panel_ = panel;

#if CONFIG_USE_EMOTE_MESSAGE_STYLE
        display_ = new emote::EmoteDisplay(panel, panel_io, DISPLAY_WIDTH, DISPLAY_HEIGHT);
#else
        display_ = new SpiLcdDisplay(panel_io, panel,
            DISPLAY_WIDTH, DISPLAY_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY);
#endif
    }

    void InitializeTouch()
    {
        esp_lcd_touch_handle_t tp = nullptr;
        esp_lcd_touch_config_t tp_cfg = {
            .x_max = DISPLAY_HEIGHT,
            .y_max = DISPLAY_WIDTH,
            .rst_gpio_num = GPIO_NUM_NC, // Shared with LCD reset
            .int_gpio_num = GPIO_NUM_NC, 
            .levels = {
                .reset = 0,
                .interrupt = 0,
            },
            .flags = {
                .swap_xy = 1,
                .mirror_x = 1,
                .mirror_y = 0,
            },
        };
        esp_lcd_panel_io_handle_t tp_io_handle = NULL;
        esp_lcd_panel_io_i2c_config_t tp_io_config = {
            .dev_addr = ESP_LCD_TOUCH_IO_I2C_FT5x06_ADDRESS,
            .control_phase_bytes = 1,
            .dc_bit_offset = 0,
            .lcd_cmd_bits = 8,
            .flags =
            {
                .disable_control_phase = 1,
            }
        };
        tp_io_config.scl_speed_hz = 400000;

        if (esp_lcd_new_panel_io_i2c(i2c_bus_, &tp_io_config, &tp_io_handle) != ESP_OK) {
            ESP_LOGW(TAG, "Failed to create touch panel IO, continuing without touch");
            return;
        }
        if (esp_lcd_touch_new_i2c_ft5x06(tp_io_handle, &tp_cfg, &tp) != ESP_OK || tp == nullptr) {
            ESP_LOGW(TAG, "FT5x06 touch controller not found, continuing without touch");
            esp_lcd_panel_io_del(tp_io_handle);
            return;
        }
        touch_handle_ = tp;

        /* Add touch input (for selected screen when LVGL display is present) */
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = lv_display_get_default(), 
            .handle = tp,
        };

        if(touch_cfg.disp) {
            lvgl_port_add_touch(&touch_cfg);
        } else {
            ESP_LOGI(TAG, "FT5x06 touch ready for direct gesture polling");
        }
    }

    void InitializeCamera() {
        // Open camera power
        pca9557_->SetOutputState(2, 0);

        camera_config_t config = {};
        config.ledc_channel = LEDC_CHANNEL_2;
        config.ledc_timer = LEDC_TIMER_2;
        config.pin_d0 = CAMERA_PIN_D0;
        config.pin_d1 = CAMERA_PIN_D1;
        config.pin_d2 = CAMERA_PIN_D2;
        config.pin_d3 = CAMERA_PIN_D3;
        config.pin_d4 = CAMERA_PIN_D4;
        config.pin_d5 = CAMERA_PIN_D5;
        config.pin_d6 = CAMERA_PIN_D6;
        config.pin_d7 = CAMERA_PIN_D7;
        config.pin_xclk = CAMERA_PIN_XCLK;
        config.pin_pclk = CAMERA_PIN_PCLK;
        config.pin_vsync = CAMERA_PIN_VSYNC;
        config.pin_href = CAMERA_PIN_HREF;
        config.pin_sccb_sda = -1;
        config.pin_sccb_scl = CAMERA_PIN_SIOC;
        config.sccb_i2c_port = 1;
        config.pin_pwdn = CAMERA_PIN_PWDN;
        config.pin_reset = CAMERA_PIN_RESET;
        config.xclk_freq_hz = XCLK_FREQ_HZ;
        config.pixel_format = PIXFORMAT_RGB565;
        config.frame_size = FRAMESIZE_QVGA;
        config.jpeg_quality = 12;
        config.fb_count = 1;
        config.fb_location = CAMERA_FB_IN_PSRAM;
        config.grab_mode = CAMERA_GRAB_WHEN_EMPTY;

        camera_ = new Esp32Camera(config);
    }

    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.system.reconfigure_wifi",
            "End this conversation and enter WiFi configuration mode.\n"
            "**CAUTION** You must ask the user to confirm this action.",
            PropertyList(), [this](const PropertyList& properties) {
                EnterWifiConfigMode();
                return true;
            });

        // Allow switching between press-to-talk (长按说话) and click-to-talk (单击唤醒)
        press_to_talk_tool_ = new PressToTalkMcpTool();
        press_to_talk_tool_->Initialize();
    }

public:
    LichuangDevBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        InitializeI2c();
        InitializeSpi();
        InitializeSt7789Display();
        InitializeTouch();
        InitializeImu();
        InitializeButtons();
        InitializeCamera();
        InitializeTools();
        InitializePowerSaveTimer();
        InitializeSensorsTask();

        GetBacklight()->RestoreBrightness();
    }

    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        WifiBoard::SetPowerSaveLevel(level);
        if (level != PowerSaveLevel::LOW_POWER && !display_forced_sleep_) {
            WakeUpDisplay();
        }
    }

    virtual void WakeUpDisplay() override {
        display_forced_sleep_ = false;
        if (power_save_timer_ != nullptr) {
            power_save_timer_->WakeUp();
        }
        GetDisplay()->SetPowerSaveMode(false);
        GetBacklight()->RestoreBrightness();
    }

    virtual void SetDisplaySleep(bool sleep) override {
        display_forced_sleep_ = sleep;
        if (sleep) {
            GetDisplay()->SetPowerSaveMode(true);
            GetBacklight()->SetBrightness(0);
        } else {
            WakeUpDisplay();
        }
    }

    virtual AudioCodec* GetAudioCodec() override {
        static CustomAudioCodec audio_codec(
            i2c_bus_, 
            pca9557_);
        return &audio_codec;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }
    
    virtual Backlight* GetBacklight() override {
        static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN, DISPLAY_BACKLIGHT_OUTPUT_INVERT);
        return &backlight;
    }

    virtual Camera* GetCamera() override {
        return camera_;
    }
};

DECLARE_BOARD(LichuangDevBoard);
