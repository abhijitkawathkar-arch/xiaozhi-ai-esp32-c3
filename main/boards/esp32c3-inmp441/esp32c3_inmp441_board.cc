
/**
 * AI Desk Buddy - Custom ESP32-C3 Super Mini
 *
 * Components:
 * ESP32-C3 Super Mini (4MB)
 * INMP441 I2S Microphone
 * MAX98357A I2S Amplifier
 * SSD1306 OLED 128x64
 * TTP223 Capacitive Touch Sensor
 *
 * Custom Wiring:
 * GPIO 2 - BCLK (shared by mic and speaker)
 * GPIO 1 - WS/LRC (shared by mic and speaker)
 * GPIO 8 - INMP441 SD (Mic Data In)
 * GPIO 3 - MAX98357A DIN (Speaker Data Out)
 * GPIO 9 - BOOT button (Push-to-talk)
 * GPIO 4 - OLED SDA
 * GPIO 5 - OLED SCL
 * GPIO 6 - TTP223 Touch Sensor (Active HIGH)
 *
 * Power:
 * OLED VCC    - 3.3V
 * INMP441 VDD - 3.3V
 * INMP441 L/R - GND
 * MAX98357A VIN - 5V
 * MAX98357A SD  - 3.3V
 * TTP223 VCC    - 3.3V
 * All GND connections common
 */

#include "wifi_board.h"
#include "codecs/no_audio_codec.h"
#include "display/oled_display.h"
#include "application.h"
#include "button.h"
#include "config.h"
#include "buddy_mobile.h"

#include <esp_log.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_ssd1306.h>
#include <driver/i2c_master.h>

#define TAG "Esp32c3Inmp441Board"
#define TOUCH_BUTTON_GPIO GPIO_NUM_6

class Esp32c3Inmp441Board : public WifiBoard {
private:
    Button boot_button_;
    Button touch_button_;

    i2c_master_bus_handle_t i2c_bus_ = nullptr;

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {
            .i2c_port = I2C_NUM_0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags = {
                .enable_internal_pullup = true,
            },
        };

        ESP_ERROR_CHECK(
            i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_)
        );

        ESP_LOGI(
            TAG,
            "I2C bus initialized (SDA: %d, SCL: %d)",
            DISPLAY_SDA_PIN,
            DISPLAY_SCL_PIN
        );
    }

    void InitializeButtons() {

        // ========================================
        // TTP223 Capacitive Touch Sensor
        // GPIO6 - Active HIGH
        // Touch and release to toggle conversation
        // ========================================

touch_button_.OnClick([this]() {
    auto& app = Application::GetInstance();
    auto state = app.GetDeviceState();

    if (state == kDeviceStateIdle) {
        ESP_LOGI(TAG, "Touch: Automatic listening");
        app.ToggleChatState();

    } else if (state == kDeviceStateListening) {
        ESP_LOGI(TAG, "Touch: Stop listening");
        app.StopListening();

    } else if (state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Touch: Interrupt speaking");
        app.ToggleChatState();
    }
});


        // ========================================
        // Original BOOT button
        // Press and hold to speak
        // Release to stop listening
        // ========================================

        boot_button_.OnPressDown([this]() {
            Application::GetInstance().StartListening();
        });

        boot_button_.OnPressUp([this]() {
            Application::GetInstance().StopListening();
        });

        // Click during startup to enter WiFi config

        boot_button_.OnClick([this]() {

            auto& app = Application::GetInstance();

            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
            }
        });

        ESP_LOGI(TAG, "BOOT button initialized");
        ESP_LOGI(TAG, "TTP223 touch sensor initialized");
    }

public:

    Esp32c3Inmp441Board() :
        boot_button_(BOOT_BUTTON_GPIO),
        touch_button_(TOUCH_BUTTON_GPIO, true) {

        ESP_LOGI(TAG, "Initializing Custom AI Desk Buddy");

        ESP_LOGI(
            TAG,
            "BCLK: GPIO %d",
            AUDIO_I2S_GPIO_BCLK
        );

        ESP_LOGI(
            TAG,
            "WS: GPIO %d",
            AUDIO_I2S_GPIO_WS
        );

        ESP_LOGI(
            TAG,
            "DIN: GPIO %d (Microphone)",
            AUDIO_I2S_GPIO_DIN
        );

        ESP_LOGI(
            TAG,
            "DOUT: GPIO %d (Speaker)",
            AUDIO_I2S_GPIO_DOUT
        );

        ESP_LOGI(
            TAG,
            "BOOT Button: GPIO %d",
            BOOT_BUTTON_GPIO
        );

        ESP_LOGI(
            TAG,
            "Touch Sensor: GPIO %d",
            TOUCH_BUTTON_GPIO
        );

        ESP_LOGI(
            TAG,
            "OLED: SDA=%d, SCL=%d (%dx%d)",
            DISPLAY_SDA_PIN,
            DISPLAY_SCL_PIN,
            DISPLAY_WIDTH,
            DISPLAY_HEIGHT
        );

        InitializeI2c();
        InitializeButtons();
    }

    virtual void StartNetwork() override {
        WifiBoard::StartNetwork();
        BuddyMobile::Start();
    }
    virtual AudioCodec* GetAudioCodec() override {

        // Shared I2S bus for microphone and speaker

        static NoAudioCodecDuplex audio_codec(
            AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK,
            AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT,
            AUDIO_I2S_GPIO_DIN
        );

        return &audio_codec;
    }

    virtual Display* GetDisplay() override {

        static Display* display = nullptr;

        if (display == nullptr) {

            // Try SSD1306 at 0x3C and 0x3D

            uint8_t i2c_addresses[] = {
                0x3C,
                0x3D
            };

            esp_lcd_panel_io_handle_t panel_io = nullptr;
            esp_lcd_panel_handle_t panel = nullptr;

            for (int i = 0; i < 2; i++) {

                uint8_t addr = i2c_addresses[i];

                ESP_LOGI(
                    TAG,
                    "Trying OLED at I2C address 0x%02X",
                    addr
                );

                esp_lcd_panel_io_i2c_config_t io_config = {
                    .dev_addr = addr,
                    .on_color_trans_done = nullptr,
                    .user_ctx = nullptr,
                    .control_phase_bytes = 1,
                    .dc_bit_offset = 6,
                    .lcd_cmd_bits = 8,
                    .lcd_param_bits = 8,
                    .flags = {
                        .dc_low_on_data = false,
                        .disable_control_phase = false,
                    },
                    .scl_speed_hz = 400000,
                };

                if (esp_lcd_new_panel_io_i2c(
                        i2c_bus_,
                        &io_config,
                        &panel_io
                    ) != ESP_OK) {

                    continue;
                }

                esp_lcd_panel_dev_config_t panel_config = {
                    .reset_gpio_num = GPIO_NUM_NC,
                    .bits_per_pixel = 1,
                    .flags = {
                        .reset_active_high = false,
                    },
                    .vendor_config = nullptr,
                };

                if (esp_lcd_new_panel_ssd1306(
                        panel_io,
                        &panel_config,
                        &panel
                    ) != ESP_OK) {

                    esp_lcd_panel_io_del(panel_io);
                    panel_io = nullptr;

                    continue;
                }

                if (esp_lcd_panel_reset(panel) != ESP_OK ||
                    esp_lcd_panel_init(panel) != ESP_OK ||
                    esp_lcd_panel_disp_on_off(
                        panel, true
                    ) != ESP_OK) {

                    esp_lcd_panel_del(panel);
                    esp_lcd_panel_io_del(panel_io);

                    panel = nullptr;
                    panel_io = nullptr;

                    continue;
                }

                ESP_LOGI(
                    TAG,
                    "OLED initialized at address 0x%02X",
                    addr
                );

                display = new OledDisplay(
                    panel_io,
                    panel,
                    DISPLAY_WIDTH,
                    DISPLAY_HEIGHT,
                    DISPLAY_MIRROR_X,
                    DISPLAY_MIRROR_Y
                );

                BuddyMobile::RegisterOled(panel_io);
                break;
            }

            if (display == nullptr) {

                ESP_LOGW(
                    TAG,
                    "OLED not found, continuing without display"
                );

                static NoDisplay no_display;
                display = &no_display;
            }
        }

        return display;
    }
};

DECLARE_BOARD(Esp32c3Inmp441Board);
