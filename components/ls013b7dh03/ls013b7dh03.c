#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "ls013b7dh03.h"

/* ESP-Hosted owns an entire SPI controller, not just one CS line.  The P4
 * board uses SDIO for its on-board ESP32-C6; selecting Hosted SPI controller
 * 1 would collide with this display even though the two devices use different
 * GPIO pins.  Fail at build time instead of silently booting without an LCD. */
#if defined(CONFIG_ESP_HOSTED_SPI_HOST_INTERFACE) && \
    defined(CONFIG_ESP_HOSTED_SPI_CONTROLLER) && \
    CONFIG_ESP_HOSTED_SPI_HOST_INTERFACE && \
    (CONFIG_LS013B7DH03_SPI_HOST == CONFIG_ESP_HOSTED_SPI_CONTROLLER)
#error "LS013B7DH03 and ESP-Hosted cannot use the same SPI controller; use ESP-Hosted SDIO on ESP32-P4"
#endif

#define LS013_WIDTH                 128
#define LS013_HEIGHT                128
#define LS013_BYTES_PER_LINE        (LS013_WIDTH / 8)
#define LS013_FRAMEBUFFER_SIZE      (LS013_HEIGHT * LS013_BYTES_PER_LINE)
/* Command + (address + pixels + 8-bit trailer) per line + one extra final
 * trailer byte. The last line therefore receives the required 16-bit trailer. */
#define LS013_FRAME_PACKET_SIZE     (1 + LS013_HEIGHT * (1 + LS013_BYTES_PER_LINE + 1) + 1)
#define LS013_CMD_WRITE             0x80
#define LS013_CMD_VCOM              0x40
#define LS013_TEST_TASK_STACK       4096
#define LS013_TEST_TASK_PRIORITY    3
#define LS013_SCS_SETUP_US          6
#define LS013_SCS_HOLD_US           2

static const char *TAG = "LS013B7DH03";
static spi_device_handle_t s_spi;
static TaskHandle_t s_test_task;
static esp_timer_handle_t s_pacing_timer;
static volatile bool s_running;
static bool s_vcom;
/* Dynamic task stacks can be allocated from ESP32-P4 SPM (0x301xxxxx).
 * Flash operations disable cache and require the active stack in DRAM
 * (0x4ffxxxxx), so keep both task objects explicitly in .dram1. */
static DRAM_ATTR StackType_t s_test_task_stack[LS013_TEST_TASK_STACK];
static DRAM_ATTR StaticTask_t s_test_task_tcb;
static uint8_t s_framebuffer[LS013_FRAMEBUFFER_SIZE];
static uint8_t s_last_framebuffer[LS013_FRAMEBUFFER_SIZE];
static uint8_t s_tx_packet[LS013_FRAME_PACKET_SIZE];
static bool s_last_frame_valid;
static unsigned s_maintenance_line;

/* Gate addresses are numbered with AG0 first while ESP SPI shifts bit 7
 * first, so address bytes require reversal. Commands are already encoded for
 * MSB-first SPI, and framebuffer pixels are stored leftmost-pixel-in-bit-7. */
static uint8_t reverse_bits(uint8_t value)
{
    value = (uint8_t)((value >> 4) | (value << 4));
    value = (uint8_t)(((value & 0xcc) >> 2) | ((value & 0x33) << 2));
    return (uint8_t)(((value & 0xaa) >> 1) | ((value & 0x55) << 1));
}

/* Convert one physical panel byte from the logical framebuffer. Keeping the
 * rotation here makes it apply equally to the startup test and the UI while
 * preserving the public framebuffer layout. */
static uint8_t output_pixel_byte(unsigned physical_y, unsigned byte_index)
{
#if CONFIG_LS013B7DH03_ROTATION_0
    return s_framebuffer[physical_y * LS013_BYTES_PER_LINE + byte_index];
#else
    uint8_t output = 0;
    for (unsigned bit_index = 0; bit_index < 8; ++bit_index) {
        const unsigned physical_x = byte_index * 8 + bit_index;
        unsigned source_x;
        unsigned source_y;
#if CONFIG_LS013B7DH03_ROTATION_90
        source_x = physical_y;
        source_y = LS013_HEIGHT - 1U - physical_x;
#elif CONFIG_LS013B7DH03_ROTATION_180
        source_x = LS013_WIDTH - 1U - physical_x;
        source_y = LS013_HEIGHT - 1U - physical_y;
#elif CONFIG_LS013B7DH03_ROTATION_270
        source_x = LS013_WIDTH - 1U - physical_y;
        source_y = physical_x;
#else
#error "Select one LS013B7DH03 display rotation"
#endif
        const uint8_t source = s_framebuffer[source_y * LS013_BYTES_PER_LINE + source_x / 8U];
        if ((source & (uint8_t)(0x80U >> (source_x & 7U))) != 0) {
            output |= (uint8_t)(0x80U >> bit_index);
        }
    }
    return output;
#endif
}

static void pixel_set(int x, int y, bool black)
{
    if ((unsigned)x >= LS013_WIDTH || (unsigned)y >= LS013_HEIGHT) {
        return;
    }
    uint8_t *byte = &s_framebuffer[y * LS013_BYTES_PER_LINE + x / 8];
    const uint8_t bit = (uint8_t)(0x80U >> (x & 7));
    if (black) {
        *byte &= (uint8_t)~bit;
    } else {
        *byte |= bit;
    }
}

static void line_h(int x, int y, int length, bool black)
{
    for (int i = 0; i < length; ++i) pixel_set(x + i, y, black);
}

static void line_v(int x, int y, int length, bool black)
{
    for (int i = 0; i < length; ++i) pixel_set(x, y + i, black);
}

static void rect(int x, int y, int width, int height, bool black)
{
    line_h(x, y, width, black); line_h(x, y + height - 1, width, black);
    line_v(x, y, height, black); line_v(x + width - 1, y, height, black);
}

static void fill_rect(int x, int y, int width, int height, bool black)
{
    for (int row = 0; row < height; ++row) line_h(x, y + row, width, black);
}

/* Compact 3x5 digit glyphs: bits run left-to-right in each row. */
static const uint8_t s_digits[10][5] = {
    {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
    {7,4,7,1,7}, {7,4,7,5,7}, {7,1,2,2,2}, {7,5,7,5,7}, {7,5,7,1,7},
};

static void draw_digit(int x, int y, unsigned digit, bool black)
{
    if (digit > 9) return;
    for (int row = 0; row < 5; ++row) {
        for (int col = 0; col < 3; ++col) {
            if (s_digits[digit][row] & (1U << (2 - col))) pixel_set(x + col, y + row, black);
        }
    }
}

static void draw_fps(unsigned fps)
{
    static const uint8_t label[3][5] = {
        {7,4,6,4,4}, /* F */ {6,5,6,4,4}, /* P */ {7,4,7,1,7}, /* S */
    };
    for (int glyph = 0; glyph < 3; ++glyph) {
        for (int row = 0; row < 5; ++row) {
            for (int col = 0; col < 3; ++col) {
                if (label[glyph][row] & (1U << (2 - col))) pixel_set(5 + glyph * 4 + col, 6 + row, false);
            }
        }
    }
    draw_digit(20, 6, (fps / 10) % 10, false);
    draw_digit(24, 6, fps % 10, false);
}

static esp_err_t transmit_packet(size_t length)
{
    spi_transaction_t transaction = {
        .length = length * 8,
        .tx_buffer = s_tx_packet,
    };
    /* Sharp requires SCS high at least 6 us before the first SCLK edge and
     * held high for 2 us after the final edge. ESP-IDF's automatic CS does
     * not provide these delays by default, so control active-high SCS here. */
    esp_err_t err = gpio_set_level(CONFIG_LS013B7DH03_GPIO_CS, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SCS assert failed: %s", esp_err_to_name(err));
        return err;
    }
    esp_rom_delay_us(LS013_SCS_SETUP_US);
    err = spi_device_polling_transmit(s_spi, &transaction);
    esp_rom_delay_us(LS013_SCS_HOLD_US);
    const esp_err_t cs_err = gpio_set_level(CONFIG_LS013B7DH03_GPIO_CS, 0);
    if (cs_err != ESP_OK) {
        ESP_LOGE(TAG, "SCS deassert failed: %s", esp_err_to_name(cs_err));
        if (err == ESP_OK) err = cs_err;
    }
    if (err != ESP_OK) ESP_LOGE(TAG, "SPI frame transmit failed: %s", esp_err_to_name(err));
    return err;
}

esp_err_t ls013b7dh03_flush(void)
{
    if (!s_spi) return ESP_ERR_INVALID_STATE;

    const bool frame_changed =
        !s_last_frame_valid ||
        memcmp(s_framebuffer, s_last_framebuffer, sizeof(s_framebuffer)) != 0;
    const bool next_vcom = !s_vcom;
    size_t out = 0;

    /* M0/M1/M2 mode bits occupy the first serial clocks. These command
     * constants are consequently already ordered for an MSB-first SPI port;
     * only line addresses and pixel bytes require bit reversal. */
    s_tx_packet[out++] =
        (uint8_t)(LS013_CMD_WRITE | (next_vcom ? LS013_CMD_VCOM : 0));

    if (frame_changed) {
        for (unsigned line = 0; line < LS013_HEIGHT; ++line) {
            s_tx_packet[out++] = reverse_bits((uint8_t)(line + 1));
            for (unsigned byte = 0; byte < LS013_BYTES_PER_LINE; ++byte) {
                /* The local framebuffer stores the leftmost pixel in bit 7.
                 * ESP SPI also shifts bit 7 first, so pixel bytes must be sent
                 * directly. Reversing them mirrors each 8-pixel block and
                 * moves an x=0 border to x=7. */
                s_tx_packet[out++] = output_pixel_byte(line, byte);
            }
            /* Write-multiple-lines requires an 8-bit trailer after every line. */
            s_tx_packet[out++] = 0;
        }
        /* The last line requires a 16-bit trailer, so append one more byte. */
        s_tx_packet[out++] = 0;
    } else {
        /* This panel/board combination does not retain a visible image after
         * a standalone Hold transaction. Keep using the proven WRITE mode,
         * but refresh only one unchanged physical line per VCOM service.
         * Rotating the line also refreshes all pixel memory every 64 seconds
         * at the UI's 500 ms service interval without a full-screen rewrite. */
        const unsigned line = s_maintenance_line;
        s_tx_packet[out++] = reverse_bits((uint8_t)(line + 1));
        for (unsigned byte = 0; byte < LS013_BYTES_PER_LINE; ++byte) {
            s_tx_packet[out++] = output_pixel_byte(line, byte);
        }
        s_tx_packet[out++] = 0;
        s_tx_packet[out++] = 0;
    }

    const esp_err_t err = transmit_packet(out);
    if (err == ESP_OK) {
        s_vcom = next_vcom;
        if (frame_changed) {
            memcpy(s_last_framebuffer, s_framebuffer, sizeof(s_framebuffer));
            s_last_frame_valid = true;
            s_maintenance_line = 0;
        } else {
            s_maintenance_line = (s_maintenance_line + 1U) % LS013_HEIGHT;
        }
    }
    return err;
}

esp_err_t ls013b7dh03_clear(void)
{
    memset(s_framebuffer, 0xff, sizeof(s_framebuffer));
    return ls013b7dh03_flush();
}

static void draw_test_screen(uint32_t frame, unsigned measured_fps)
{
    memset(s_framebuffer, 0x00, sizeof(s_framebuffer)); /* black background */
    rect(0, 0, LS013_WIDTH, LS013_HEIGHT, false);
    rect(2, 2, LS013_WIDTH - 4, LS013_HEIGHT - 4, false);
    draw_fps(measured_fps);

    for (int y = 20; y < 68; y += 6) {
        for (int x = 6; x < 54; x += 6) {
            if (((x / 6) + (y / 6)) & 1) fill_rect(x, y, 6, 6, false);
        }
    }
    const int box_x = 64 + (int)(frame % 48);
    const int box_y = 84 + (int)((frame / 2) % 30);
    fill_rect(box_x, box_y, 12, 12, false);
    rect(box_x, box_y, 12, 12, true);
}

/* esp_timer callbacks run in task context, so the normal task-notification
 * API is safe here. Blocking on this notification leaves CPU0's IDLE task
 * time to reset the task watchdog between display frames. */
static void pacing_timer_callback(void *arg)
{
    (void)arg;
    if (s_running && s_test_task) {
        xTaskNotifyGive(s_test_task);
    }
}

static void test_task(void *arg)
{
    (void)arg;
    uint32_t frame = 0;
    int64_t last_frame_start = esp_timer_get_time();
    int64_t fps_report_start = last_frame_start;
    unsigned report_frames = 0;
    unsigned measured_fps = 0;

    while (s_running) {
        /* The periodic esp_timer is the frame pacer. Clear any accumulated
         * notifications instead of trying to catch up after a delayed frame. */
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_running) break;
        const int64_t frame_start = esp_timer_get_time();
        const int64_t previous_period = frame_start - last_frame_start;
        last_frame_start = frame_start;
        if (previous_period > 0) measured_fps = (unsigned)(1000000LL / previous_period);
        draw_test_screen(frame++, measured_fps);
        (void)ls013b7dh03_flush();
        ++report_frames;

        if (report_frames >= CONFIG_LS013B7DH03_TARGET_FPS) {
            const int64_t report_elapsed_us = esp_timer_get_time() - fps_report_start;
            const unsigned fps_x100 = report_elapsed_us > 0 ?
                (unsigned)((int64_t)report_frames * 100000000LL / report_elapsed_us) : 0;
            ESP_LOGI(TAG, "FPS measured=%u.%02u target=%d period_us=%lld", fps_x100 / 100,
                     fps_x100 % 100, CONFIG_LS013B7DH03_TARGET_FPS,
                     (long long)(report_elapsed_us / report_frames));
            fps_report_start = esp_timer_get_time();
            report_frames = 0;
        }
    }
    s_test_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t ls013b7dh03_init(void)
{
    if (s_spi) return ESP_OK;
    const spi_bus_config_t bus_config = {
        .sclk_io_num = CONFIG_LS013B7DH03_GPIO_SCLK,
        .mosi_io_num = CONFIG_LS013B7DH03_GPIO_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LS013_FRAME_PACKET_SIZE,
    };
    esp_err_t err = spi_bus_initialize((spi_host_device_t)CONFIG_LS013B7DH03_SPI_HOST,
                                       &bus_config, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI bus init (host=%d SCLK=%d MOSI=%d) failed: %s",
                 CONFIG_LS013B7DH03_SPI_HOST, CONFIG_LS013B7DH03_GPIO_SCLK,
                 CONFIG_LS013B7DH03_GPIO_MOSI, esp_err_to_name(err));
        return err;
    }
    const gpio_config_t cs_config = {
        .pin_bit_mask = 1ULL << CONFIG_LS013B7DH03_GPIO_CS,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&cs_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SCS GPIO%d configuration failed: %s",
                 CONFIG_LS013B7DH03_GPIO_CS, esp_err_to_name(err));
        spi_bus_free((spi_host_device_t)CONFIG_LS013B7DH03_SPI_HOST);
        return err;
    }
    err = gpio_set_level(CONFIG_LS013B7DH03_GPIO_CS, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SCS GPIO%d idle-low setup failed: %s",
                 CONFIG_LS013B7DH03_GPIO_CS, esp_err_to_name(err));
        spi_bus_free((spi_host_device_t)CONFIG_LS013B7DH03_SPI_HOST);
        return err;
    }
    const spi_device_interface_config_t device_config = {
        .clock_speed_hz = CONFIG_LS013B7DH03_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    err = spi_bus_add_device((spi_host_device_t)CONFIG_LS013B7DH03_SPI_HOST, &device_config, &s_spi);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI device add (CS=%d clock=%d Hz) failed: %s", CONFIG_LS013B7DH03_GPIO_CS,
                 CONFIG_LS013B7DH03_SPI_CLOCK_HZ, esp_err_to_name(err));
        spi_bus_free((spi_host_device_t)CONFIG_LS013B7DH03_SPI_HOST);
        return err;
    }
    err = ls013b7dh03_clear();
    if (err != ESP_OK) {
        (void)ls013b7dh03_deinit();
        return err;
    }
    s_running = true;
    s_test_task = xTaskCreateStaticPinnedToCore(test_task, "ls013_test", LS013_TEST_TASK_STACK,
                                                NULL, LS013_TEST_TASK_PRIORITY,
                                                s_test_task_stack, &s_test_task_tcb, 0);
    if (!s_test_task) {
        s_running = false;
        ESP_LOGE(TAG, "Test task creation failed");
        (void)ls013b7dh03_deinit();
        return ESP_ERR_NO_MEM;
    }
    const esp_timer_create_args_t pacing_timer_config = {
        .callback = pacing_timer_callback,
        .arg = NULL,
        .name = "ls013_pace",
    };
    err = esp_timer_create(&pacing_timer_config, &s_pacing_timer);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Frame pacing timer creation failed: %s", esp_err_to_name(err));
        (void)ls013b7dh03_deinit();
        return err;
    }
    err = esp_timer_start_periodic(s_pacing_timer,
                                   1000000ULL / CONFIG_LS013B7DH03_TARGET_FPS);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Frame pacing timer start failed: %s", esp_err_to_name(err));
        (void)ls013b7dh03_deinit();
        return err;
    }
    ESP_LOGI(TAG, "Ready: SPI%d SCLK=%d MOSI=%d CS=%d, %d Hz, target %d FPS, rotation=%d; serial VCOM bit enabled",
             CONFIG_LS013B7DH03_SPI_HOST, CONFIG_LS013B7DH03_GPIO_SCLK,
             CONFIG_LS013B7DH03_GPIO_MOSI, CONFIG_LS013B7DH03_GPIO_CS,
             CONFIG_LS013B7DH03_SPI_CLOCK_HZ, CONFIG_LS013B7DH03_TARGET_FPS,
             CONFIG_LS013B7DH03_ROTATION_DEGREES);
    return ESP_OK;
}

esp_err_t ls013b7dh03_stop_test(void)
{
    s_running = false;
    if (s_pacing_timer) {
        (void)esp_timer_stop(s_pacing_timer);
    }
    if (s_test_task) {
        xTaskNotifyGive(s_test_task);
        for (unsigned i = 0; s_test_task && i < 10; ++i) {
            vTaskDelay(1);
        }
        if (s_test_task) {
            ESP_LOGE(TAG, "Test task did not stop before SPI deinitialization");
            return ESP_ERR_TIMEOUT;
        }
    }
    if (s_pacing_timer) {
        esp_err_t timer_err = esp_timer_delete(s_pacing_timer);
        if (timer_err != ESP_OK) {
            ESP_LOGE(TAG, "Frame pacing timer delete failed: %s", esp_err_to_name(timer_err));
            return timer_err;
        }
        s_pacing_timer = NULL;
    }
    return ESP_OK;
}

uint8_t *ls013b7dh03_framebuffer(size_t *size)
{
    if (size) {
        *size = sizeof(s_framebuffer);
    }
    return s_spi ? s_framebuffer : NULL;
}

esp_err_t ls013b7dh03_deinit(void)
{
    esp_err_t err = ls013b7dh03_stop_test();
    if (err != ESP_OK) {
        return err;
    }
    if (!s_spi) return ESP_OK;
    err = spi_bus_remove_device(s_spi);
    if (err != ESP_OK) ESP_LOGE(TAG, "SPI device remove failed: %s", esp_err_to_name(err));
    s_spi = NULL;
    const esp_err_t bus_err = spi_bus_free((spi_host_device_t)CONFIG_LS013B7DH03_SPI_HOST);
    if (bus_err != ESP_OK) ESP_LOGE(TAG, "SPI bus free failed: %s", esp_err_to_name(bus_err));
    (void)gpio_reset_pin(CONFIG_LS013B7DH03_GPIO_CS);
    s_last_frame_valid = false;
    s_maintenance_line = 0;
    s_vcom = false;
    return err != ESP_OK ? err : bus_err;
}
