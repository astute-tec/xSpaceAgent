#include "board.h"

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// ---- Waveshare ESP32-S3-Touch-AMOLED-1.75C ----
// 与 M5Stack StopWatch 不同：外设全部直连 GPIO，没有 IO 扩展器和 PMIC。
// 引脚定义与 xSpaceAgent 固件 (firmware/wifi-provision/main/board.h) 一致。
namespace {
constexpr const char *TAG = "board";
constexpr gpio_num_t kI2cSda = GPIO_NUM_15;
constexpr gpio_num_t kI2cScl = GPIO_NUM_14;
constexpr uint8_t kTouchAddr = 0x5A;             // CST9217
constexpr gpio_num_t kTouchRst = GPIO_NUM_2;     // 触摸复位（注意：与 M5 板的 A 键不同）
constexpr gpio_num_t kTouchInt = GPIO_NUM_11;
constexpr gpio_num_t kButtonA = GPIO_NUM_0;      // BOOT 键兼"上面键"

i2c_master_bus_handle_t s_bus = nullptr;
i2c_master_dev_handle_t s_touch = nullptr;

bool init_i2c()
{
    i2c_master_bus_config_t cfg = {};
    cfg.i2c_port = I2C_NUM_0;
    cfg.sda_io_num = kI2cSda;
    cfg.scl_io_num = kI2cScl;
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt = 7;
    cfg.flags.enable_internal_pullup = true;
    return i2c_new_master_bus(&cfg, &s_bus) == ESP_OK;
}

void init_touch()
{
    // 复位脉冲（触摸 RST 低电平有效，微雪板直连 GPIO）
    gpio_config_t io = {};
    io.pin_bit_mask = 1ULL << kTouchRst;
    io.mode = GPIO_MODE_OUTPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io);
    gpio_set_level(kTouchRst, 0);
    vTaskDelay(pdMS_TO_TICKS(10));
    gpio_set_level(kTouchRst, 1);
    vTaskDelay(pdMS_TO_TICKS(60));

    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = kTouchAddr;
    cfg.scl_speed_hz = 400000;
    esp_err_t err = i2c_master_bus_add_device(s_bus, &cfg, &s_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Touch device add failed: %s", esp_err_to_name(err));
        s_touch = nullptr;
    }
}

void init_buttons()
{
    gpio_config_t cfg = {};
    cfg.pin_bit_mask = 1ULL << kButtonA;
    cfg.mode = GPIO_MODE_INPUT;
    cfg.pull_up_en = GPIO_PULLUP_ENABLE;
    cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
    cfg.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&cfg);
}
}  // namespace

bool board_init()
{
    if (!init_i2c()) {
        ESP_LOGE(TAG, "I2C init failed");
        return false;
    }
    init_buttons();
    init_touch();
    return true;
}

i2c_master_bus_handle_t board_i2c_bus()
{
    return s_bus;
}

bool board_touch_read(uint16_t *x, uint16_t *y)
{
    if (s_touch == nullptr || x == nullptr || y == nullptr) {
        return false;
    }
    // ---- CST9217 协议（与 M5 板 CST820 不同！）----
    // 寄存器 16 位：0xD000 数据区。读 8 字节：
    //   [0] p0 状态（低 4 位 == 0x06 才有效）
    //   [1..2] X 高 8/低 8
    //   [3] p1 状态
    //   [4..5] Y 高/低
    //   [6] 固定 ACK 0xAB —— 校验响应有效性
    static const uint8_t reg[2] = {0xD0, 0x00};
    uint8_t buf[8] = {0};
    esp_err_t err = i2c_master_transmit(s_touch, reg, 2, 20);
    if (err != ESP_OK) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
    err = i2c_master_receive(s_touch, buf, sizeof(buf), 20);
    if (err != ESP_OK) {
        return false;
    }
    if (buf[6] != 0xAB) {
        return false;   // ACK 不对 = 控制器还没准备好 / 读错位置
    }
    const uint8_t points = buf[5] & 0x7F;
    const uint8_t status = buf[0] & 0x0F;
    if (points == 0 || status != 0x06) {
        return false;
    }
    *x = static_cast<uint16_t>((buf[1] << 4) | (buf[3] >> 4));
    *y = static_cast<uint16_t>((buf[2] << 4) | (buf[3] & 0x0F));
    // 微雪 BSP：mirror_x=1, mirror_y=1（面板 480 点，分辨率 466）
    *x = static_cast<uint16_t>(479 - *x);
    *y = static_cast<uint16_t>(479 - *y);
    return true;
}
