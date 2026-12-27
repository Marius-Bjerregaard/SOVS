/*
 * The module over USB (target_usb.c). Used only by target.c, from its job task.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_loader_io.h"

// Starts the USB host and opens the module's USB-UART chip. ESP_ERR_NOT_FOUND
// when nothing is plugged in. On any error everything is closed again.
esp_err_t usb_target_open(void);
void      usb_target_close(void);
void      usb_target_id(uint16_t *vid, uint16_t *pid);
esp_err_t usb_target_set_baud(uint32_t baud);
size_t    usb_target_read(void *buf, size_t len, uint32_t timeout_ms);   // bytes read
void      usb_target_reset(void);                                        // normal reboot
esp_loader_port_t *usb_target_port(void);
