#include "display_ui.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ls013b7dh03.h"

#include "image_sender.h"
#include "transfer_queue.h"
#include "wifi_station.h"

static bool jpeg_file_name(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    return dot && (strcasecmp(dot, ".jpg") == 0 ||
                   strcasecmp(dot, ".jpeg") == 0);
}

static bool raw_file_name(const char *name)
{
    const char *dot = name ? strrchr(name, '.') : NULL;
    return dot && (strcasecmp(dot, ".cr2") == 0 ||
                   strcasecmp(dot, ".cr3") == 0 ||
                   strcasecmp(dot, ".crw") == 0);
}

bool display_ui_transfer_format_matches_filename(const char *filename)
{
    return display_ui_get_transfer_format() == DISPLAY_UI_TRANSFER_RAW
               ? raw_file_name(filename)
               : jpeg_file_name(filename);
}

#if CONFIG_LS013B7DH03_ENABLE && CONFIG_LS013B7DH03_UI_ENABLE

#define UI_WIDTH                 128
#define UI_HEIGHT                128
#define UI_BYTES_PER_LINE        16
#define UI_TASK_STACK            6144
#define UI_TASK_PRIORITY         3
#define UI_POLL_MS               20
#define UI_DEBOUNCE_MS           35
#define UI_REFRESH_MS            500
#define UI_EVENT_COUNT           8
#define UI_NAME_LENGTH           48

static const char *TAG = "DISPLAY_UI";

typedef enum {
    SCREEN_HOME = 0,
    SCREEN_STATUS,
    SCREEN_FORMAT,
} ui_screen_t;

typedef enum {
    KEY_NONE = 0,
    KEY_UP,
    KEY_DOWN,
    KEY_SELECT,
    KEY_BACK,
} ui_key_t;

typedef enum {
    UI_NETWORK_UNKNOWN = 0,
    UI_NETWORK_QUEUED,
    UI_NETWORK_SENDING,
    UI_NETWORK_SENT,
    UI_NETWORK_RETRYING,
} ui_network_state_t;

typedef struct {
    char filename[UI_NAME_LENGTH];
    uint64_t size;
    ui_network_state_t network_state;
} ui_event_t;

typedef struct {
    int gpio;
    bool raw_pressed;
    bool stable_pressed;
    bool long_sent;
    int64_t raw_changed_ms;
    int64_t pressed_ms;
} ui_button_t;

static uint8_t *s_fb;
static TaskHandle_t s_ui_task;
static DRAM_ATTR StackType_t s_ui_task_stack[UI_TASK_STACK];
static DRAM_ATTR StaticTask_t s_ui_task_tcb;
static atomic_bool s_dirty;
static atomic_int s_transfer_format = DISPLAY_UI_TRANSFER_JPEG;
static portMUX_TYPE s_event_lock = portMUX_INITIALIZER_UNLOCKED;
static ui_event_t s_events[UI_EVENT_COUNT];
static unsigned s_event_head;
static unsigned s_event_count;
static unsigned s_home_selection;
static unsigned s_status_selection;
static unsigned s_format_selection;
static ui_screen_t s_screen;

static void glyph_columns(char input, uint8_t out[5])
{
    char c = input;
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    memset(out, 0, 5);
    switch (c) {
    case 'A': { uint8_t v[5]={0x7e,0x11,0x11,0x11,0x7e}; memcpy(out,v,5); break; }
    case 'B': { uint8_t v[5]={0x7f,0x49,0x49,0x49,0x36}; memcpy(out,v,5); break; }
    case 'C': { uint8_t v[5]={0x3e,0x41,0x41,0x41,0x22}; memcpy(out,v,5); break; }
    case 'D': { uint8_t v[5]={0x7f,0x41,0x41,0x22,0x1c}; memcpy(out,v,5); break; }
    case 'E': { uint8_t v[5]={0x7f,0x49,0x49,0x49,0x41}; memcpy(out,v,5); break; }
    case 'F': { uint8_t v[5]={0x7f,0x09,0x09,0x09,0x01}; memcpy(out,v,5); break; }
    case 'G': { uint8_t v[5]={0x3e,0x41,0x49,0x49,0x7a}; memcpy(out,v,5); break; }
    case 'H': { uint8_t v[5]={0x7f,0x08,0x08,0x08,0x7f}; memcpy(out,v,5); break; }
    case 'I': { uint8_t v[5]={0x00,0x41,0x7f,0x41,0x00}; memcpy(out,v,5); break; }
    case 'J': { uint8_t v[5]={0x20,0x40,0x41,0x3f,0x01}; memcpy(out,v,5); break; }
    case 'K': { uint8_t v[5]={0x7f,0x08,0x14,0x22,0x41}; memcpy(out,v,5); break; }
    case 'L': { uint8_t v[5]={0x7f,0x40,0x40,0x40,0x40}; memcpy(out,v,5); break; }
    case 'M': { uint8_t v[5]={0x7f,0x02,0x0c,0x02,0x7f}; memcpy(out,v,5); break; }
    case 'N': { uint8_t v[5]={0x7f,0x04,0x08,0x10,0x7f}; memcpy(out,v,5); break; }
    case 'O': { uint8_t v[5]={0x3e,0x41,0x41,0x41,0x3e}; memcpy(out,v,5); break; }
    case 'P': { uint8_t v[5]={0x7f,0x09,0x09,0x09,0x06}; memcpy(out,v,5); break; }
    case 'Q': { uint8_t v[5]={0x3e,0x41,0x51,0x21,0x5e}; memcpy(out,v,5); break; }
    case 'R': { uint8_t v[5]={0x7f,0x09,0x19,0x29,0x46}; memcpy(out,v,5); break; }
    case 'S': { uint8_t v[5]={0x46,0x49,0x49,0x49,0x31}; memcpy(out,v,5); break; }
    case 'T': { uint8_t v[5]={0x01,0x01,0x7f,0x01,0x01}; memcpy(out,v,5); break; }
    case 'U': { uint8_t v[5]={0x3f,0x40,0x40,0x40,0x3f}; memcpy(out,v,5); break; }
    case 'V': { uint8_t v[5]={0x1f,0x20,0x40,0x20,0x1f}; memcpy(out,v,5); break; }
    case 'W': { uint8_t v[5]={0x7f,0x20,0x18,0x20,0x7f}; memcpy(out,v,5); break; }
    case 'X': { uint8_t v[5]={0x63,0x14,0x08,0x14,0x63}; memcpy(out,v,5); break; }
    case 'Y': { uint8_t v[5]={0x03,0x04,0x78,0x04,0x03}; memcpy(out,v,5); break; }
    case 'Z': { uint8_t v[5]={0x61,0x51,0x49,0x45,0x43}; memcpy(out,v,5); break; }
    case '0': { uint8_t v[5]={0x3e,0x51,0x49,0x45,0x3e}; memcpy(out,v,5); break; }
    case '1': { uint8_t v[5]={0x00,0x42,0x7f,0x40,0x00}; memcpy(out,v,5); break; }
    case '2': { uint8_t v[5]={0x42,0x61,0x51,0x49,0x46}; memcpy(out,v,5); break; }
    case '3': { uint8_t v[5]={0x21,0x41,0x45,0x4b,0x31}; memcpy(out,v,5); break; }
    case '4': { uint8_t v[5]={0x18,0x14,0x12,0x7f,0x10}; memcpy(out,v,5); break; }
    case '5': { uint8_t v[5]={0x27,0x45,0x45,0x45,0x39}; memcpy(out,v,5); break; }
    case '6': { uint8_t v[5]={0x3c,0x4a,0x49,0x49,0x30}; memcpy(out,v,5); break; }
    case '7': { uint8_t v[5]={0x01,0x71,0x09,0x05,0x03}; memcpy(out,v,5); break; }
    case '8': { uint8_t v[5]={0x36,0x49,0x49,0x49,0x36}; memcpy(out,v,5); break; }
    case '9': { uint8_t v[5]={0x06,0x49,0x49,0x29,0x1e}; memcpy(out,v,5); break; }
    case '.': { uint8_t v[5]={0x00,0x60,0x60,0x00,0x00}; memcpy(out,v,5); break; }
    case ':': { uint8_t v[5]={0x00,0x36,0x36,0x00,0x00}; memcpy(out,v,5); break; }
    case '-': { uint8_t v[5]={0x08,0x08,0x08,0x08,0x08}; memcpy(out,v,5); break; }
    case '_': { uint8_t v[5]={0x40,0x40,0x40,0x40,0x40}; memcpy(out,v,5); break; }
    case '/': { uint8_t v[5]={0x20,0x10,0x08,0x04,0x02}; memcpy(out,v,5); break; }
    case '?': { uint8_t v[5]={0x02,0x01,0x51,0x09,0x06}; memcpy(out,v,5); break; }
    case '>': { uint8_t v[5]={0x08,0x14,0x22,0x41,0x00}; memcpy(out,v,5); break; }
    case '<': { uint8_t v[5]={0x00,0x41,0x22,0x14,0x08}; memcpy(out,v,5); break; }
    case '[': { uint8_t v[5]={0x00,0x7f,0x41,0x41,0x00}; memcpy(out,v,5); break; }
    case ']': { uint8_t v[5]={0x00,0x41,0x41,0x7f,0x00}; memcpy(out,v,5); break; }
    case '=': { uint8_t v[5]={0x14,0x14,0x14,0x14,0x14}; memcpy(out,v,5); break; }
    default: break;
    }
}

static void pixel(int x, int y, bool white)
{
    if ((unsigned)x >= UI_WIDTH || (unsigned)y >= UI_HEIGHT) return;
    uint8_t *p = &s_fb[y * UI_BYTES_PER_LINE + x / 8];
    const uint8_t mask = (uint8_t)(0x80U >> (x & 7));
    if (white) *p |= mask; else *p &= (uint8_t)~mask;
}

static void fill_rect(int x, int y, int width, int height, bool white)
{
    for (int yy = y; yy < y + height; ++yy) {
        for (int xx = x; xx < x + width; ++xx) pixel(xx, yy, white);
    }
}

static void rect(int x, int y, int width, int height, bool white)
{
    fill_rect(x, y, width, 1, white);
    fill_rect(x, y + height - 1, width, 1, white);
    fill_rect(x, y, 1, height, white);
    fill_rect(x + width - 1, y, 1, height, white);
}

static void text_at(int x, int y, const char *text, bool white)
{
    while (text && *text && x + 5 <= UI_WIDTH) {
        uint8_t columns[5];
        glyph_columns(*text++, columns);
        for (int col = 0; col < 5; ++col) {
            for (int row = 0; row < 7; ++row) {
                if (columns[col] & (1U << row)) pixel(x + col, y + row, white);
            }
        }
        x += 6;
    }
}

static void selected_text(int y, const char *text, bool selected)
{
    if (selected) fill_rect(1, y - 1, 126, 9, true);
    text_at(3, y, text, !selected);
}

static void format_bytes(uint64_t bytes, char *out, size_t out_size)
{
    static const uint64_t K = 1024ULL;
    static const uint64_t M = 1024ULL * 1024ULL;
    static const uint64_t G = 1024ULL * 1024ULL * 1024ULL;
    if (bytes >= G) snprintf(out, out_size, "%llu.%lluG", (unsigned long long)(bytes / G),
                             (unsigned long long)((bytes % G) * 10 / G));
    else if (bytes >= M) snprintf(out, out_size, "%llu.%lluM", (unsigned long long)(bytes / M),
                                  (unsigned long long)((bytes % M) * 10 / M));
    else if (bytes >= K) snprintf(out, out_size, "%lluK", (unsigned long long)(bytes / K));
    else snprintf(out, out_size, "%lluB", (unsigned long long)bytes);
}

static void progress_bar(int y, uint64_t used, uint64_t total)
{
    rect(3, y, 122, 7, true);
    if (total == 0) return;
    unsigned filled = (unsigned)((used * 118ULL) / total);
    if (filled > 118) filled = 118;
    fill_rect(5, y + 2, (int)filled, 3, true);
}

static const char *network_state_name(ui_network_state_t state)
{
    switch (state) {
    case UI_NETWORK_QUEUED: return "QUEUE";
    case UI_NETWORK_SENDING: return "SEND";
    case UI_NETWORK_SENT: return "SENT";
    case UI_NETWORK_RETRYING: return "RETRY";
    default: return "--";
    }
}

static bool event_snapshot(unsigned index, ui_event_t *event, unsigned *count)
{
    bool found = false;
    taskENTER_CRITICAL(&s_event_lock);
    if (count) *count = s_event_count;
    if (event && index < s_event_count) {
        const unsigned slot = (s_event_head + UI_EVENT_COUNT - index) % UI_EVENT_COUNT;
        *event = s_events[slot];
        found = true;
    }
    taskEXIT_CRITICAL(&s_event_lock);
    return found;
}

void display_ui_notify_file(const char *filename,
                            uint64_t size,
                            display_ui_file_state_t state)
{
    if (!filename || filename[0] == '\0') return;
    taskENTER_CRITICAL(&s_event_lock);
    unsigned slot = UI_EVENT_COUNT;
    for (unsigned i = 0; i < s_event_count; ++i) {
        const unsigned candidate = (s_event_head + UI_EVENT_COUNT - i) % UI_EVENT_COUNT;
        if (strncmp(s_events[candidate].filename, filename, UI_NAME_LENGTH) == 0) {
            slot = candidate;
            break;
        }
    }
    if (slot == UI_EVENT_COUNT) {
        s_event_head = s_event_count == 0 ? 0 : (s_event_head + 1) % UI_EVENT_COUNT;
        slot = s_event_head;
        if (s_event_count < UI_EVENT_COUNT) ++s_event_count;
        memset(&s_events[slot], 0, sizeof(s_events[slot]));
    }
    strlcpy(s_events[slot].filename, filename, sizeof(s_events[slot].filename));
    s_events[slot].size = size;
    switch (state) {
    case DISPLAY_UI_FILE_RECEIVED:
        if (s_events[slot].network_state == UI_NETWORK_UNKNOWN) {
            s_events[slot].network_state = UI_NETWORK_QUEUED;
        }
        break;
    case DISPLAY_UI_FILE_SENDING:
        if (s_events[slot].network_state != UI_NETWORK_SENT) {
            s_events[slot].network_state = UI_NETWORK_SENDING;
        }
        break;
    case DISPLAY_UI_FILE_SENT:
        s_events[slot].network_state = UI_NETWORK_SENT;
        break;
    case DISPLAY_UI_FILE_ERROR:
        if (s_events[slot].network_state != UI_NETWORK_SENT) {
            s_events[slot].network_state = UI_NETWORK_RETRYING;
        }
        break;
    default:
        break;
    }
    taskEXIT_CRITICAL(&s_event_lock);
    atomic_store_explicit(&s_dirty, true, memory_order_release);
}

static void render_header(const char *title)
{
    memset(s_fb, 0x00, UI_HEIGHT * UI_BYTES_PER_LINE);
    text_at(3, 2, title, true);
    fill_rect(1, 11, 126, 1, true);
}

static void render_home(void)
{
    render_header("CAMERA TETHER");
    selected_text(20, "STATUS", s_home_selection == 0);
    char line[22];
    snprintf(line, sizeof(line), "FORMAT %s",
             display_ui_get_transfer_format() == DISPLAY_UI_TRANSFER_RAW
                 ? "RAW"
                 : "JPEG");
    selected_text(34, line, s_home_selection == 1);
    ui_event_t event;
    if (event_snapshot(0, &event, NULL)) {
        text_at(3, 52, "LAST", true);
        text_at(3, 63, event.filename, true);
        snprintf(line, sizeof(line), "NET:%s",
                 network_state_name(event.network_state));
        text_at(3, 74, line, true);
    } else {
        text_at(3, 64, "WAITING FOR PHOTO", true);
    }
    char ip_address[16];
    tether_wifi_get_ip(ip_address, sizeof(ip_address));
    snprintf(line, sizeof(line), "IP %s", ip_address);
    text_at(3, 91, line, true);
    snprintf(line, sizeof(line), "QUEUE %u", (unsigned)transfer_queue_waiting_count());
    text_at(3, 103, line, true);
    text_at(3, 117, "SEL=OPEN", true);
}

static void render_status(void)
{
    render_header("STATUS");
    ui_event_t event;
    unsigned event_count = 0;
    bool have_event = event_snapshot(s_status_selection, &event, &event_count);
    char line[40];
    if (have_event) {
        snprintf(line, sizeof(line), "FILE %u/%u NET:%s",
                 s_status_selection + 1, event_count,
                 network_state_name(event.network_state));
        text_at(3, 15, line, true);
        text_at(3, 25, event.filename, true);
        char size[12];
        format_bytes(event.size, size, sizeof(size));
        snprintf(line, sizeof(line), "%s  SRC:PSRAM", size);
        text_at(3, 35, line, true);
    } else {
        text_at(3, 20, "NO FILE HISTORY", true);
    }

    const uint64_t cache_used = transfer_cache_used_bytes();
    const uint64_t cache_total = transfer_cache_limit();
    char used_text[12], total_text[12];
    format_bytes(cache_used, used_text, sizeof(used_text));
    format_bytes(cache_total, total_text, sizeof(total_text));
    snprintf(line, sizeof(line), "CACHE %s/%s", used_text, total_text);
    text_at(3, 48, line, true);
    progress_bar(57, cache_used, cache_total);

    const uint64_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    const uint64_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const uint64_t psram_used = psram_total >= psram_free ? psram_total - psram_free : 0;
    format_bytes(psram_used, used_text, sizeof(used_text));
    format_bytes(psram_total, total_text, sizeof(total_text));
    snprintf(line, sizeof(line), "PSRAM %s/%s", used_text, total_text);
    text_at(3, 67, line, true);
    progress_bar(76, psram_used, psram_total);

    const uint64_t psram_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    format_bytes(psram_largest, used_text, sizeof(used_text));
    snprintf(line, sizeof(line), "LARGEST FREE %s", used_text);
    text_at(3, 88, line, true);

    snprintf(line, sizeof(line), "Q:%u TX:%s",
             (unsigned)transfer_queue_waiting_count(),
             image_sender_busy() ? "ON" : "OFF");
    text_at(3, 106, line, true);
    text_at(3, 118, "HOLD=BACK", true);
}

static void render_format(void)
{
    render_header("IMAGE FORMAT");
    selected_text(24, "JPEG", s_format_selection == DISPLAY_UI_TRANSFER_JPEG);
    selected_text(38, "RAW", s_format_selection == DISPLAY_UI_TRANSFER_RAW);
    text_at(3, 61, "TRANSFER SELECTED", true);
    text_at(3, 72, "FORMAT ONLY", true);
    text_at(3, 106, "SEL=APPLY", true);
    text_at(3, 118, "HOLD=BACK", true);
}

static void render(void)
{
    switch (s_screen) {
    case SCREEN_HOME: render_home(); break;
    case SCREEN_STATUS: render_status(); break;
    case SCREEN_FORMAT: render_format(); break;
    }
    esp_err_t err = ls013b7dh03_flush();
    if (err != ESP_OK) ESP_LOGE(TAG, "UI flush failed: %s", esp_err_to_name(err));
}

static bool button_level_pressed(int level)
{
#if CONFIG_LS013B7DH03_BUTTON_ACTIVE_LOW
    return level == 0;
#else
    return level != 0;
#endif
}

static ui_key_t poll_button(ui_button_t *button, ui_key_t short_key, int64_t now_ms)
{
    const bool raw = button_level_pressed(gpio_get_level(button->gpio));
    if (raw != button->raw_pressed) {
        button->raw_pressed = raw;
        button->raw_changed_ms = now_ms;
    }
    if (raw != button->stable_pressed && now_ms - button->raw_changed_ms >= UI_DEBOUNCE_MS) {
        button->stable_pressed = raw;
        if (raw) {
            button->pressed_ms = now_ms;
            button->long_sent = false;
            if (short_key != KEY_SELECT) return short_key;
        } else if (short_key == KEY_SELECT && !button->long_sent) {
            return KEY_SELECT;
        }
    }
    if (short_key == KEY_SELECT && button->stable_pressed && !button->long_sent &&
        now_ms - button->pressed_ms >= CONFIG_LS013B7DH03_BUTTON_LONG_PRESS_MS) {
        button->long_sent = true;
        return KEY_BACK;
    }
    return KEY_NONE;
}

static void handle_key(ui_key_t key)
{
    if (key == KEY_NONE) return;
    switch (s_screen) {
    case SCREEN_HOME:
        if (key == KEY_UP || key == KEY_DOWN) {
            s_home_selection = (s_home_selection + 1U) % 2U;
        }
        else if (key == KEY_SELECT) {
            if (s_home_selection == 0) s_screen = SCREEN_STATUS;
            else {
                s_format_selection = (unsigned)display_ui_get_transfer_format();
                s_screen = SCREEN_FORMAT;
            }
        }
        break;
    case SCREEN_STATUS: {
        unsigned count = 0;
        (void)event_snapshot(0, NULL, &count);
        if (key == KEY_UP && s_status_selection > 0) --s_status_selection;
        else if (key == KEY_DOWN && s_status_selection + 1 < count) ++s_status_selection;
        else if (key == KEY_BACK) s_screen = SCREEN_HOME;
        break;
    }
    case SCREEN_FORMAT:
        if (key == KEY_UP || key == KEY_DOWN) {
            s_format_selection =
                s_format_selection == DISPLAY_UI_TRANSFER_JPEG
                    ? DISPLAY_UI_TRANSFER_RAW
                    : DISPLAY_UI_TRANSFER_JPEG;
        } else if (key == KEY_BACK) {
            s_screen = SCREEN_HOME;
        } else if (key == KEY_SELECT) {
            atomic_store_explicit(
                &s_transfer_format, (int)s_format_selection,
                memory_order_release);
            ESP_LOGI(TAG, "Transfer image format selected: %s",
                     s_format_selection == DISPLAY_UI_TRANSFER_RAW
                         ? "RAW"
                         : "JPEG");
            s_screen = SCREEN_HOME;
        }
        break;
    }
    atomic_store_explicit(&s_dirty, true, memory_order_release);
}

static void ui_task(void *arg)
{
    (void)arg;
    ui_button_t up = {.gpio = CONFIG_LS013B7DH03_BUTTON_UP_GPIO};
    ui_button_t down = {.gpio = CONFIG_LS013B7DH03_BUTTON_DOWN_GPIO};
    ui_button_t select = {.gpio = CONFIG_LS013B7DH03_BUTTON_SELECT_GPIO};
    const int64_t initial_ms = esp_timer_get_time() / 1000;
    ui_button_t *buttons[] = {&up, &down, &select};
    for (unsigned i = 0; i < 3; ++i) {
        buttons[i]->raw_pressed = button_level_pressed(gpio_get_level(buttons[i]->gpio));
        buttons[i]->stable_pressed = buttons[i]->raw_pressed;
        buttons[i]->raw_changed_ms = initial_ms;
        buttons[i]->pressed_ms = initial_ms;
    }
    int64_t last_render_ms = 0;
    while (true) {
        const int64_t now_ms = esp_timer_get_time() / 1000;
        ui_key_t key = poll_button(&up, KEY_UP, now_ms);
        if (key == KEY_NONE) key = poll_button(&down, KEY_DOWN, now_ms);
        if (key == KEY_NONE) key = poll_button(&select, KEY_SELECT, now_ms);
        handle_key(key);
        /* Every screen must service the panel's software-controlled VCOM.
         * The driver converts an unchanged render into a rotating one-line
         * write, avoiding a visible full-screen refresh. */
        bool periodic = now_ms - last_render_ms >= UI_REFRESH_MS;
        if (atomic_exchange_explicit(&s_dirty, false, memory_order_acq_rel) || periodic) {
            render();
            last_render_ms = now_ms;
        }
        vTaskDelay(pdMS_TO_TICKS(UI_POLL_MS));
    }
}

esp_err_t display_ui_start(void)
{
    if (s_ui_task) return ESP_OK;
    esp_err_t err = ls013b7dh03_stop_test();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Cannot take over display: %s", esp_err_to_name(err));
        return err;
    }
    size_t framebuffer_size = 0;
    s_fb = ls013b7dh03_framebuffer(&framebuffer_size);
    if (!s_fb || framebuffer_size != UI_HEIGHT * UI_BYTES_PER_LINE) return ESP_ERR_INVALID_STATE;
    const gpio_config_t input_config = {
        .pin_bit_mask = (1ULL << CONFIG_LS013B7DH03_BUTTON_UP_GPIO) |
                        (1ULL << CONFIG_LS013B7DH03_BUTTON_DOWN_GPIO) |
                        (1ULL << CONFIG_LS013B7DH03_BUTTON_SELECT_GPIO),
        .mode = GPIO_MODE_INPUT,
#if CONFIG_LS013B7DH03_BUTTON_ACTIVE_LOW
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
#else
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
#endif
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&input_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Button GPIO configuration failed: %s", esp_err_to_name(err));
        return err;
    }
    s_screen = SCREEN_HOME;
    atomic_store_explicit(&s_dirty, true, memory_order_release);
    s_ui_task = xTaskCreateStaticPinnedToCore(ui_task, "display_ui", UI_TASK_STACK, NULL,
                                              UI_TASK_PRIORITY, s_ui_task_stack,
                                              &s_ui_task_tcb, 0);
    if (!s_ui_task) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "UI ready: DOWN=%d SELECT=%d UP=%d active-%s",
             CONFIG_LS013B7DH03_BUTTON_DOWN_GPIO, CONFIG_LS013B7DH03_BUTTON_SELECT_GPIO,
             CONFIG_LS013B7DH03_BUTTON_UP_GPIO,
#if CONFIG_LS013B7DH03_BUTTON_ACTIVE_LOW
             "low"
#else
             "high"
#endif
    );
    return ESP_OK;
}

display_ui_transfer_format_t display_ui_get_transfer_format(void)
{
    return (display_ui_transfer_format_t)atomic_load_explicit(
        &s_transfer_format, memory_order_acquire);
}

#else

esp_err_t display_ui_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

display_ui_transfer_format_t display_ui_get_transfer_format(void)
{
    return DISPLAY_UI_TRANSFER_JPEG;
}

void display_ui_notify_file(const char *filename,
                            uint64_t size,
                            display_ui_file_state_t state)
{
    (void)filename;
    (void)size;
    (void)state;
}

#endif
