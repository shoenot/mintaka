#include "pixel_screen.h"
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <qp.h>
#include "raw_hid.h"
#include "pfft.qgf.h"
#include "firmware.qgf.h"
#include QMK_KEYBOARD_H

#define OLED_HEIGHT 64
#define OLED_WIDTH 128
#define OLED_I2C_ADDRESS 0x3c
#define FRAMEBUFFER_SIZE (OLED_WIDTH * OLED_HEIGHT / 8) // 1024 bytes
#define HID_PAYLOAD_SIZE 31 // 32-byte report minus 1 command byte
#define HID_CMD_START 0x01
#define HID_CMD_DATA 0x02
#define HID_CMD_SCREEN_REQ 0x03 // device → host: request a specific screen
#define NUM_SCREENS 4
#define HID_TIMEOUT 5000
#define DISPLAY_TIMEOUT 3600000

/*
 * Framebuffer format: row-major, 1 bit per pixel, MSB = leftmost pixel.
 * 128 pixels / 8 = 16 bytes per row, 64 rows = 1024 bytes total.
 * This matches PIL's packed "1" mode output directly.
 */
static uint8_t framebuffer[FRAMEBUFFER_SIZE] = {0};
static uint8_t temp_framebuffer[FRAMEBUFFER_SIZE] = {0};
static uint16_t fb_write_offset = 0;
static int encoder_index = 0;

static painter_device_t oled_display;
static painter_image_handle_t boot_splash;
static painter_image_handle_t firmware_splash;
static uint32_t hid_timer;
static uint32_t display_timer;
static bool display_updated = false;
static bool display_timed_out = false;
static bool manual_off = false;
static bool frame_ready = false;

static void show_splash(void);
static void render_framebuffer(void);

void initialize_screen(void) {
    boot_splash = qp_load_image_mem(gfx_pfft);
    firmware_splash = qp_load_image_mem(gfx_firmware);
    oled_display = qp_sh1106_make_i2c_device(OLED_WIDTH, OLED_HEIGHT, OLED_I2C_ADDRESS);
    qp_init(oled_display, QP_ROTATION_180);
    qp_power(oled_display, 1);
    show_splash();
}

static void show_splash(void) {
    qp_clear(oled_display);
    qp_drawimage(oled_display, 0, 0, boot_splash);
    memset(framebuffer, 0, FRAMEBUFFER_SIZE);
    memset(temp_framebuffer, 0, FRAMEBUFFER_SIZE);
    fb_write_offset = 0;
}

// Writes the full framebuffer to the display pixel-by-pixel.
// Sets every pixel explicitly (on or off) to avoid needing qp_clear, which
// would cause a brief flash of black between frames.
static void render_framebuffer(void) {
    hid_timer = timer_read32();
    if (display_timed_out) return;

    for (uint16_t byte_idx = 0; byte_idx < FRAMEBUFFER_SIZE; byte_idx++) {
        uint8_t byte_val = framebuffer[byte_idx];
        uint16_t base_pixel = byte_idx * 8;
        uint16_t y = base_pixel / OLED_WIDTH;
        uint16_t base_x = base_pixel % OLED_WIDTH;
        for (uint8_t bit = 0; bit < 8; bit++) {
            uint8_t val = (byte_val & (0x80 >> bit)) ? 255 : 0;
            qp_setpixel(oled_display, base_x + bit, y, val, val, val);
        }
    }
    qp_flush(oled_display);
}

/*
 * HID protocol for pixel data:
 *
 * Each 32-byte HID report: [cmd, payload (31 bytes)]
 *
 *   cmd = 0x01: Start of frame. Resets the write offset and clears the temp buffer.
 *   cmd = 0x02: Continuation. Appends payload to the temp buffer.
 *
 * The host sends ceil(1024/31) = 34 reports per frame. The first report uses
 * cmd 0x01, the remaining 33 use cmd 0x02. Once all 1024 bytes are received,
 * the temp buffer is copied to the main framebuffer and rendered.
 */
void process_hid_data(uint8_t *data, uint8_t length) {
    uint8_t cmd = data[0];

    if (cmd == HID_CMD_START) {
        memset(temp_framebuffer, 0, FRAMEBUFFER_SIZE);
        fb_write_offset = 0;
        display_updated = false;
    }

    if (fb_write_offset >= FRAMEBUFFER_SIZE) return;

    uint16_t remaining = FRAMEBUFFER_SIZE - fb_write_offset;
    uint16_t to_copy = (HID_PAYLOAD_SIZE < remaining) ? HID_PAYLOAD_SIZE : remaining;
    memcpy(temp_framebuffer + fb_write_offset, data + 1, to_copy);
    fb_write_offset += to_copy;

    if (fb_write_offset >= FRAMEBUFFER_SIZE) {
        memcpy(framebuffer, temp_framebuffer, FRAMEBUFFER_SIZE);
        display_updated = true;
        frame_ready = true;
    }
}

void enc_counter(bool reverse) {
    if (!reverse) {
        if (encoder_index < (NUM_SCREENS - 1)) {
            encoder_index++;
        }
    } else {
        if (encoder_index > 0) {
            encoder_index--;
        }
    }
}

void check_hid_timeout(void) {
    // Render deferred frames here (main loop) instead of inside the HID
    // callback, so USB processing isn't blocked during the ~28ms render.
    if (frame_ready) {
        render_framebuffer();
        frame_ready = false;
    }

    if (display_updated && timer_elapsed32(hid_timer) > HID_TIMEOUT) {
        show_splash();
        display_updated = false;
    }
}

void start_display_timer(void) {
    display_timer = timer_read32();
}

void check_display_timeout(void) {
    if (timer_elapsed32(display_timer) > DISPLAY_TIMEOUT) {
        qp_power(oled_display, 0);
        display_timed_out = true;
    }
}

void manual_display_toggle(void) {
    if (!manual_off) {
        qp_power(oled_display, 0);
        display_timed_out = true;
        manual_off = true;
    } else {
        qp_power(oled_display, 1);
        display_timed_out = false;
        manual_off = false;
    }
}

void wake_from_timeout(void) {
    if (!manual_off) {
        qp_power(oled_display, 1);
        display_timed_out = false;
    }
}

// Sends current screen index and layer to the host so it can render
// the appropriate screen. Called by the keymap after encoder turns
// and layer toggles.
void update_screen(void) {
    uint8_t report[32] = {0};
    report[0] = HID_CMD_SCREEN_REQ;
    report[1] = (uint8_t)encoder_index;
    report[2] = (uint8_t)get_highest_layer(layer_state);
    raw_hid_send(report, 32);
}

void shutdown_screen(bool jump_to_bootloader) {
    if (jump_to_bootloader) {
        qp_clear(oled_display);
        qp_drawimage(oled_display, 0, 0, firmware_splash);
    }
    qp_flush(oled_display);
}
