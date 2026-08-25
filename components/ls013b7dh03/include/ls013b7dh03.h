#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the SPI panel, explicitly clear it, then start the test screen. */
esp_err_t ls013b7dh03_init(void);

/** Set the local 128x128 framebuffer to white and transmit it. */
esp_err_t ls013b7dh03_clear(void);

/**
 * Synchronize the local framebuffer and service software-controlled VCOM.
 *
 * Changed pixels are transmitted as a full frame. An unchanged frame uses
 * a rotating one-line write so the panel is maintained without a full-screen
 * rewrite.
 */
esp_err_t ls013b7dh03_flush(void);

/** Stop the test task and release the SPI device and bus. */
esp_err_t ls013b7dh03_deinit(void);

/** Stop the startup test animation while keeping the SPI panel initialized. */
esp_err_t ls013b7dh03_stop_test(void);

/**
 * Return the 2048-byte framebuffer for a UI renderer.
 *
 * Layout is 16 bytes per line, bit 7 is the leftmost pixel, 0 is black and
 * 1 is white. The caller must own rendering after ls013b7dh03_stop_test().
 */
uint8_t *ls013b7dh03_framebuffer(size_t *size);

#ifdef __cplusplus
}
#endif
