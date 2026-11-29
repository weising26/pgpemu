#include <string.h>

#include "driver/i2c.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

#include "oled.h"

#include "font5x7.h"

static const char OLED_TAG[] = "oled";
static const i2c_port_t OLED_I2C = I2C_NUM_0;
static const TickType_t OLED_TIMEOUT = pdMS_TO_TICKS(50);

static bool present = false;
static uint8_t address = 0x3c;
// panel height in pixels: 32 (0.91" module) or 64 (0.96" module), saved in NVS
static uint8_t height = OLED_DEFAULT_HEIGHT;

// up to 8 pages of 128 columns, one bit per pixel (bit 0 = top row of the page)
static uint8_t frame[OLED_ROWS][128];

static bool send(uint8_t control, const uint8_t *data, size_t len)
{
    uint8_t buf[1 + 32];
    while (len > 0)
    {
        size_t n = len > 32 ? 32 : len;
        buf[0] = control;
        memcpy(buf + 1, data, n);
        if (i2c_master_write_to_device(OLED_I2C, address, buf, n + 1, OLED_TIMEOUT) != ESP_OK)
        {
            return false;
        }
        data += n;
        len -= n;
    }
    return true;
}

static bool commands(const uint8_t *cmds, size_t len)
{
    return send(0x00, cmds, len);
}

static void load_height()
{
    nvs_handle_t h;
    if (nvs_open("oled", NVS_READONLY, &h) == ESP_OK)
    {
        uint8_t v = 0;
        if (nvs_get_u8(h, "height", &v) == ESP_OK && (v == 32 || v == 64))
            height = v;
        nvs_close(h);
    }
}

static bool init_panel()
{
    const bool tall = height == 64;
    const uint8_t init_seq[] = {
        0xAE,                    // display off
        0xD5, 0x80,              // clock divide
        0xA8, tall ? 0x3F : 0x1F, // multiplex = height - 1
        0xD3, 0x00,              // display offset 0
        0x40,                    // start line 0
        0x8D, 0x14,              // charge pump on
        0x20, 0x02,              // page addressing
        0xA1,                    // segment remap (column 127 = SEG0)
        0xC8,                    // COM scan descending
        0xDA, tall ? 0x12 : 0x02, // COM pins: alternative for 64, sequential for 32
        0x81, tall ? 0xCF : 0x8F, // contrast
        0xD9, 0xF1,              // pre-charge
        0xDB, 0x40,              // VCOMH
        0xA4,                    // follow RAM
        0xA6,                    // normal (not inverted)
        0xAF,                    // display on
    };
    return commands(init_seq, sizeof(init_seq));
}

bool oled_init(int sda_gpio, int scl_gpio)
{
    present = false;
    if (sda_gpio < 0 || scl_gpio < 0)
    {
        return false;
    }

    i2c_config_t conf = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = sda_gpio,
        .scl_io_num = scl_gpio,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 100000, // 100 kHz: fast enough, safer with long wires
    };
    if (i2c_param_config(OLED_I2C, &conf) != ESP_OK ||
        i2c_driver_install(OLED_I2C, I2C_MODE_MASTER, 0, 0, 0) != ESP_OK)
    {
        ESP_LOGE(OLED_TAG, "i2c setup failed");
        return false;
    }

    load_height();

    // give the display's own power-up time to finish
    vTaskDelay(pdMS_TO_TICKS(100));

    const uint8_t candidates[] = {0x3c, 0x3d};
    for (int i = 0; i < 2 && !present; i++)
    {
        address = candidates[i];
        present = init_panel();
    }

    if (!present)
    {
        ESP_LOGW(OLED_TAG, "no SSD1306 found on SDA=%d SCL=%d (0x3C/0x3D)", sda_gpio, scl_gpio);
        i2c_driver_delete(OLED_I2C);
        return false;
    }

    ESP_LOGI(OLED_TAG, "SSD1306 128x%d found at 0x%02x (serial 'o' switches 32/64)", height, address);
    oled_clear();
    oled_flush();
    oled_selftest();
    return true;
}

void oled_toggle_height()
{
    height = height == 64 ? 32 : 64;
    nvs_handle_t h;
    if (nvs_open("oled", NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_u8(h, "height", height);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(OLED_TAG, "screen is now 128x%d (saved)", height);
    if (present)
    {
        init_panel();
        oled_clear();
        oled_flush();
    }
}

void oled_selftest()
{
    if (!present)
    {
        ESP_LOGW(OLED_TAG, "self-test: no display");
        return;
    }
    // every pixel on for 2 s, ignoring what is in display memory
    static const uint8_t all_on[] = {0xAF, 0xA5};
    static const uint8_t follow_ram[] = {0xA4};
    bool ok = commands(all_on, sizeof(all_on));
    vTaskDelay(pdMS_TO_TICKS(2000));
    ok = commands(follow_ram, sizeof(follow_ram)) && ok;
    ESP_LOGI(OLED_TAG, "self-test: all pixels on for 2 s %s", ok ? "sent" : "FAILED (I2C write error)");
}

void oled_power(bool on)
{
    if (!present)
        return;
    const uint8_t cmd[] = {on ? 0xAF : 0xAE}; // display on / off (sleep)
    if (!commands(cmd, sizeof(cmd)))
        ESP_LOGW(OLED_TAG, "display %s failed", on ? "on" : "off");
}

bool oled_present()
{
    return present;
}

int oled_rows()
{
    return height / 8;
}

void oled_clear()
{
    memset(frame, 0, sizeof(frame));
}

void oled_text(int row, const char *text, bool inverted)
{
    if (row < 0 || row >= oled_rows() || !text)
    {
        return;
    }
    uint8_t *line = frame[row];
    memset(line, inverted ? 0xff : 0x00, 128);

    // 21 characters x 6 pixels = 126 columns, 1 column margin on the left
    int x = 1;
    for (int i = 0; text[i] && i < OLED_COLS; i++)
    {
        unsigned char c = (unsigned char)text[i];
        if (c < 0x20 || c > 0x7e)
        {
            c = '?';
        }
        const uint8_t *glyph = FONT5X7[c - 0x20];
        for (int col = 0; col < 5; col++)
        {
            line[x + col] = inverted ? (uint8_t)~glyph[col] : glyph[col];
        }
        x += 6;
    }
}

void oled_flush()
{
    if (!present)
    {
        return;
    }
    for (int page = 0; page < oled_rows(); page++)
    {
        const uint8_t pos[] = {
            (uint8_t)(0xB0 | page), // page
            0x00,                   // column 0, low nibble
            0x10,                   // column 0, high nibble
        };
        if (!commands(pos, sizeof(pos)) || !send(0x40, frame[page], 128))
        {
            ESP_LOGW(OLED_TAG, "display write failed");
            return;
        }
    }
}
