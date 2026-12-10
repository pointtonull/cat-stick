#include "board.h"

#include "bmi270.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "board_lcd.h"
#include "es8311_input_board.h"
#include "stick_s3_board.h"

static const char *TAG = "board";

static const board_button_t s_buttons[] = {
    {STICK_S3_PIN_BUTTON_FRONT, "primary"},
    {STICK_S3_PIN_BUTTON_SIDE, "secondary"},
};

static board_power_event_cb_t s_power_event_cb;
static bmi270_handle_t *s_imu_sensor;

#define BMI270_REG_PWR_CONF 0x7c
#define BMI270_REG_PWR_CTRL 0x7d
#define BMI270_ADV_POWER_SAVE_AND_FIFO_SELF_WAKEUP 0x03
#define BMI270_GYRO_ENABLE BIT(1)
#define BMI270_ACCEL_ENABLE BIT(2)
#define BMI270_IO_TIMEOUT_MS 20

static bool set_imu_enabled(bool enabled, bool include_gyro, uint16_t rate_hz)
{
    if (!s_imu_sensor) {
        return false;
    }
    if (!enabled) {
        const uint8_t power_off[] = {BMI270_REG_PWR_CTRL, 0};
        const uint8_t power_save[] = {BMI270_REG_PWR_CONF, BMI270_ADV_POWER_SAVE_AND_FIFO_SELF_WAKEUP};
        (void)i2c_master_transmit(s_imu_sensor->i2c_handle, power_off, sizeof(power_off), BMI270_IO_TIMEOUT_MS);
        esp_rom_delay_us(450);
        if (i2c_master_transmit(s_imu_sensor->i2c_handle, power_save, sizeof(power_save), BMI270_IO_TIMEOUT_MS) != ESP_OK) {
            return false;
        }
        esp_rom_delay_us(450);
        return true;
    }

    const uint8_t power_active[] = {BMI270_REG_PWR_CONF, 0};
    if (i2c_master_transmit(s_imu_sensor->i2c_handle, power_active, sizeof(power_active), BMI270_IO_TIMEOUT_MS) != ESP_OK) {
        return false;
    }
    esp_rom_delay_us(450);

    const uint8_t acc_odr = rate_hz <= 50 ? BMI270_ACC_ODR_50_HZ : BMI270_ACC_ODR_100_HZ;
    if (bmi270_set_acce_odr(s_imu_sensor, acc_odr) != ESP_OK ||
        bmi270_set_acce_range(s_imu_sensor, BMI270_ACC_RANGE_4_G) != ESP_OK) {
        return false;
    }
    if (include_gyro) {
        const uint8_t gyr_odr = rate_hz <= 50 ? BMI270_GYR_ODR_50_HZ : BMI270_GYR_ODR_100_HZ;
        if (bmi270_set_gyro_odr(s_imu_sensor, gyr_odr) != ESP_OK ||
            bmi270_set_gyro_range(s_imu_sensor, BMI270_GYR_RANGE_2000_DPS) != ESP_OK) {
            return false;
        }
    }

    const uint8_t power[] = {BMI270_REG_PWR_CTRL,
                             (uint8_t)(BMI270_ACCEL_ENABLE | (include_gyro ? BMI270_GYRO_ENABLE : 0))};
    return i2c_master_transmit(s_imu_sensor->i2c_handle, power, sizeof(power), BMI270_IO_TIMEOUT_MS) == ESP_OK;
}

static bool read_imu_samples(bool include_gyro, uint8_t *out_bytes)
{
    const uint8_t acc_x_lsb = 0x0c;
    const size_t read_len = include_gyro ? 12 : 6;
    return i2c_master_transmit_receive(s_imu_sensor->i2c_handle, &acc_x_lsb, 1, out_bytes, read_len,
                                       BMI270_IO_TIMEOUT_MS) == ESP_OK;
}

const board_imu_t *board_imu(void)
{
    static const board_imu_t imu = {
        .has_gyro = true,
        .accel_lsb_per_g = 8192,
        .gyro_lsb_per_dps = 16.384f,
        .max_rate_hz = 100,
        .set_enabled = set_imu_enabled,
        .read_samples = read_imu_samples,
    };
    return s_imu_sensor ? &imu : NULL;
}

static esp_err_t init_imu_sensor(i2c_master_bus_handle_t bus)
{
    const bmi270_driver_config_t config = {
        .addr = BMI270_I2C_ADDRESS_L,
        .interface = BMI270_USE_I2C,
        .i2c_bus = bus,
    };
    bmi270_handle_t *sensor;
    ESP_RETURN_ON_ERROR(i2c_master_probe(bus, config.addr, BMI270_IO_TIMEOUT_MS), TAG, "probe BMI270");
    ESP_RETURN_ON_ERROR(bmi270_create(&config, &sensor), TAG, "initialize BMI270");

    esp_err_t ret;
    ESP_GOTO_ON_ERROR(bmi270_set_acce_odr(sensor, BMI270_ACC_ODR_100_HZ), cleanup, TAG, "set BMI270 sample rate");
    ESP_GOTO_ON_ERROR(bmi270_set_acce_range(sensor, BMI270_ACC_RANGE_4_G), cleanup, TAG, "set BMI270 range");
    ESP_GOTO_ON_ERROR(bmi270_stop(sensor), cleanup, TAG, "put BMI270 sensors in standby");
    const uint8_t power_save[] = {BMI270_REG_PWR_CONF, BMI270_ADV_POWER_SAVE_AND_FIFO_SELF_WAKEUP};
    ESP_GOTO_ON_ERROR(i2c_master_transmit(sensor->i2c_handle, power_save, sizeof(power_save), BMI270_IO_TIMEOUT_MS),
                      cleanup, TAG, "enable BMI270 power save");
    s_imu_sensor = sensor;
    ESP_LOGI(TAG, "BMI270 6-axis IMU ready");
    return ESP_OK;

cleanup:
    (void)bmi270_delete(sensor);
    return ret;
}

/* Pick-up wake probe (VoiceStick ADR-030): the BMI270 any-motion feature drives INT1, which is wired to PM1 pin 4,
 * which raises the PM1's IRQ line (GPIO13). Register numbers are from Bosch's BMI270_SensorAPI. */
#define BMI270_REG_INT_STATUS_0 0x1c
#define BMI270_REG_FEAT_PAGE 0x2f
#define BMI270_REG_FEATURES 0x30
#define BMI270_REG_INT1_IO_CTRL 0x53
#define BMI270_REG_INT_LATCH 0x55
#define BMI270_REG_INT1_MAP_FEAT 0x56
#define BMI270_FEAT_BLOCK_LEN 16
#define BMI270_ANY_MOTION_OFFSET 0x0c /* in feature page 1: word 0 = duration | axes, word 1 = threshold | enable */
#define BMI270_ANY_MOTION_INT BIT(6)

static esp_err_t imu_write_reg(uint8_t reg, uint8_t value)
{
    const uint8_t data[] = {reg, value};
    return i2c_master_transmit(s_imu_sensor->i2c_handle, data, sizeof(data), BMI270_IO_TIMEOUT_MS);
}

static esp_err_t imu_read_regs(uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(s_imu_sensor->i2c_handle, &reg, 1, data, len, BMI270_IO_TIMEOUT_MS);
}

/* threshold in 0.488 mg steps (0xAA = 83 mg), duration in 20 ms steps. */
static esp_err_t imu_arm_any_motion(uint16_t threshold, uint16_t duration)
{
    ESP_RETURN_ON_ERROR(imu_write_reg(BMI270_REG_PWR_CONF, 0), TAG, "BMI270 power save off");
    esp_rom_delay_us(1000);
    uint8_t block[BMI270_FEAT_BLOCK_LEN];
    ESP_RETURN_ON_ERROR(imu_write_reg(BMI270_REG_FEAT_PAGE, 1), TAG, "BMI270 feature page 1");
    ESP_RETURN_ON_ERROR(imu_read_regs(BMI270_REG_FEATURES, block, sizeof(block)), TAG, "read feature page 1");
    const uint16_t word0 = (uint16_t)((duration & 0x1fff) | (7u << 13)); /* x, y and z */
    uint16_t word1 = (uint16_t)(block[BMI270_ANY_MOTION_OFFSET + 2] | (block[BMI270_ANY_MOTION_OFFSET + 3] << 8));
    word1 = (uint16_t)((word1 & ~0x07ffu) | (threshold & 0x07ff) | 0x8000u); /* enable */
    block[BMI270_ANY_MOTION_OFFSET] = (uint8_t)word0;
    block[BMI270_ANY_MOTION_OFFSET + 1] = (uint8_t)(word0 >> 8);
    block[BMI270_ANY_MOTION_OFFSET + 2] = (uint8_t)word1;
    block[BMI270_ANY_MOTION_OFFSET + 3] = (uint8_t)(word1 >> 8);
    uint8_t out[1 + BMI270_FEAT_BLOCK_LEN] = {BMI270_REG_FEATURES};
    memcpy(out + 1, block, sizeof(block));
    ESP_RETURN_ON_ERROR(i2c_master_transmit(s_imu_sensor->i2c_handle, out, sizeof(out), BMI270_IO_TIMEOUT_MS),
                        TAG, "write feature page 1");
    ESP_RETURN_ON_ERROR(imu_write_reg(BMI270_REG_INT1_IO_CTRL, 0x0a), TAG, "INT1: output, active high, push-pull");
    ESP_RETURN_ON_ERROR(imu_write_reg(BMI270_REG_INT_LATCH, 0), TAG, "INT1 not latched");
    ESP_RETURN_ON_ERROR(imu_write_reg(BMI270_REG_INT1_MAP_FEAT, BMI270_ANY_MOTION_INT), TAG, "any-motion to INT1");
    ESP_RETURN_ON_ERROR(bmi270_set_acce_odr(s_imu_sensor, BMI270_ACC_ODR_50_HZ), TAG, "BMI270 50 Hz");
    ESP_RETURN_ON_ERROR(imu_write_reg(BMI270_REG_PWR_CTRL, BMI270_ACCEL_ENABLE), TAG, "BMI270 accelerometer on");
    return imu_write_reg(BMI270_REG_PWR_CONF, BMI270_ADV_POWER_SAVE_AND_FIFO_SELF_WAKEUP);
}

/* Logs the IMU's own any-motion flag beside the PM1's pin 4 level, whenever either changes. */
static void motion_probe_task(void *arg)
{
    (void)arg;
    int last = -1;
    for (;;) {
        uint8_t status = 0;
        uint8_t levels = 0;
        if (imu_read_regs(BMI270_REG_INT_STATUS_0, &status, 1) == ESP_OK &&
            stick_s3_board_gpio_in(&levels) == ESP_OK) {
            const int now = ((status & BMI270_ANY_MOTION_INT) ? 1 : 0) | ((levels & BIT(4)) ? 2 : 0);
            if (now != last) {
                ESP_LOGI(TAG, "motion probe: imu any-motion=%d pm1 pin4=%d (int_status0=0x%02x gpio_in=0x%02x)",
                         now & 1, (now >> 1) & 1, status, levels);
                last = now;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void start_motion_probe(void)
{
    esp_err_t err = imu_arm_any_motion(0xAA, 2);
    if (err == ESP_OK) {
        err = stick_s3_board_imu_irq(true);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "motion probe not armed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "motion probe armed: any-motion 83 mg 40 ms -> INT1 -> PM1 pin 4 -> IRQ");
    xTaskCreate(motion_probe_task, "motion_probe", 3072, NULL, 3, NULL);
}

const char *board_hardware_name(void)
{
    return "stick_s3";
}

size_t board_buttons(const board_button_t **buttons)
{
    *buttons = s_buttons;
    return sizeof(s_buttons) / sizeof(s_buttons[0]);
}

esp_err_t board_init(void)
{
    ESP_RETURN_ON_ERROR(stick_s3_board_init(), TAG, "initialize StickS3 board");
    i2c_master_bus_handle_t bus = stick_s3_board_i2c_bus();
    if (bus) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(init_imu_sensor(bus));
        if (s_imu_sensor) {
            start_motion_probe();
        }
    }
    return ESP_OK;
}

es8311_input_board_t board_es8311_input_config(void)
{
    return (es8311_input_board_t){
        .i2c_port = STICK_S3_I2C_PORT,
        .bus = stick_s3_board_i2c_bus(),
        .i2s_port = I2S_NUM_1,
        .pins = {
            .mclk = STICK_S3_PIN_ES8311_MCLK,
            .bclk = STICK_S3_PIN_ES8311_BCLK,
            .ws = STICK_S3_PIN_ES8311_LRCK,
            .dout = STICK_S3_PIN_ES8311_DIN,
            .din = STICK_S3_PIN_ES8311_DOUT,
        },
        .gain_db = 36.0f,
        .speaker_enable = stick_s3_board_speaker_amp,
    };
}

static esp_err_t new_st7789(esp_lcd_panel_io_handle_t io, esp_lcd_panel_handle_t *panel)
{
    const esp_lcd_panel_dev_config_t config = {
        .reset_gpio_num = STICK_S3_PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    return esp_lcd_new_panel_st7789(io, &config, panel);
}

board_lcd_t board_lcd_config(void)
{
    return (board_lcd_t){
        .host = SPI2_HOST,
        .sck = STICK_S3_PIN_LCD_SCK,
        .mosi = STICK_S3_PIN_LCD_MOSI,
        .cs = STICK_S3_PIN_LCD_CS,
        .dc = STICK_S3_PIN_LCD_DC,
        .backlight = STICK_S3_PIN_LCD_BL,
        .width = 135,
        .height = 240,
        .gap_x = 52,
        .gap_y = 40,
        .invert_colors = true,
        .new_panel = new_st7789,
    };
}

static void IRAM_ATTR pmic_irq_isr(void *arg)
{
    (void)arg;
    gpio_intr_disable(STICK_S3_PIN_PMIC_IRQ);
    if (s_power_event_cb) {
        s_power_event_cb();
    }
}

esp_err_t board_power_events_init(board_power_event_cb_t callback)
{
    s_power_event_cb = callback;

    gpio_config_t irq_config = {
        .pin_bit_mask = 1ULL << STICK_S3_PIN_PMIC_IRQ,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&irq_config);
    if (err != ESP_OK) {
        return err;
    }

    err = gpio_wakeup_enable(STICK_S3_PIN_PMIC_IRQ, GPIO_INTR_LOW_LEVEL);
    if (err != ESP_OK) {
        return err;
    }

    err = gpio_install_isr_service(0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    err = gpio_isr_handler_add(STICK_S3_PIN_PMIC_IRQ, pmic_irq_isr, NULL);
    if (err != ESP_OK) {
        return err;
    }

    err = gpio_set_intr_type(STICK_S3_PIN_PMIC_IRQ, GPIO_INTR_LOW_LEVEL);
    if (err != ESP_OK) {
        return err;
    }
    return gpio_intr_enable(STICK_S3_PIN_PMIC_IRQ);
}

void board_power_events_rearm(void)
{
    uint8_t sys_status = 0;
    esp_err_t err = stick_s3_board_clear_power_irqs(&sys_status);
    if (err == ESP_OK && sys_status) {
        ESP_LOGI(TAG, "PMIC sys irq=0x%02x", sys_status);
    }
    gpio_intr_enable(STICK_S3_PIN_PMIC_IRQ);
}

esp_err_t board_battery_level(int *level_percent)
{
    return stick_s3_board_battery_level(level_percent);
}

esp_err_t board_battery_charging(bool *charging)
{
    return stick_s3_board_battery_charging(charging);
}

esp_err_t board_usb_powered(bool *usb_powered)
{
    return stick_s3_board_usb_powered(usb_powered);
}

bool board_battery_critical(void)
{
    /* The M5PM1 PMIC cuts power itself. */
    return false;
}

esp_err_t board_prepare_deep_sleep(bool usb_wake_only)
{
    /* The PMIC handles USB insertion; both buttons wake the stick (VoiceStick ADR-030). */
    (void)usb_wake_only;
    const gpio_num_t front = STICK_S3_PIN_BUTTON_FRONT;
    const gpio_num_t side = STICK_S3_PIN_BUTTON_SIDE;
    if (!esp_sleep_is_valid_wakeup_gpio(front) || !esp_sleep_is_valid_wakeup_gpio(side)) {
        ESP_LOGE(TAG, "GPIO%d or GPIO%d cannot wake from deep sleep", front, side);
        return ESP_ERR_NOT_SUPPORTED;
    }

    stick_s3_board_prepare_deep_sleep();

    /* Clear any stale wakeup source bits left over from light sleep / esp_pm
       configuration (e.g. gpio_wakeup_enable on the PMIC IRQ line). Without
       this the chip can wake immediately from an unrelated trigger. */
    (void)esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);

    /* Keep RTC peripherals powered so the internal pull-up on the wake pins
       remains effective in deep sleep; combined with the explicit RTC pull-ups
       below this prevents a pin from floating low and self-waking. */
    (void)esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
    (void)rtc_gpio_pulldown_dis(front);
    (void)rtc_gpio_pullup_en(front);
    (void)rtc_gpio_pulldown_dis(side);
    (void)rtc_gpio_pullup_en(side);

    /* Wait for the wake pins to settle high (button release bounce, parasitic
       capacitance, etc.). If the front one stays low we would just wake up
       immediately after esp_deep_sleep_start(), so abort and retry later. A side
       button still low (pressed against a pocket, say) is left out of the mask
       instead: it must not keep the stick from sleeping. */
    int wait_ms = 0;
    while ((gpio_get_level(front) == 0 || gpio_get_level(side) == 0) && wait_ms < 200) {
        vTaskDelay(pdMS_TO_TICKS(10));
        wait_ms += 10;
    }
    if (gpio_get_level(front) == 0) {
        ESP_LOGW(TAG, "front button still low after %d ms, abort deep sleep", wait_ms);
        return ESP_ERR_INVALID_STATE;
    }
    uint64_t wake_mask = 1ULL << front;
    if (gpio_get_level(side) == 0) {
        ESP_LOGW(TAG, "side button still low after %d ms, it will not wake the stick", wait_ms);
    } else {
        wake_mask |= 1ULL << side;
    }

    esp_err_t err = esp_sleep_enable_ext1_wakeup_io(wake_mask, ESP_EXT1_WAKEUP_ANY_LOW);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "enable deep sleep wake failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_LOGI(TAG, "deep sleep armed (wait_ms=%d), wake on GPIO mask 0x%llx low",
             wait_ms, (unsigned long long)wake_mask);
    return ESP_OK;
}
