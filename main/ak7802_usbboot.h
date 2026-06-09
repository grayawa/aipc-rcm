#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "usb/usb_host.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    usb_host_client_handle_t client_hdl;
    usb_device_handle_t dev_hdl;
    usb_transfer_t *xfer_in;
    usb_transfer_t *xfer_out;
    bool dev_gone;
    bool interface_claimed;
} ak7802_usbboot_t;

esp_err_t ak7802_usbboot_open(ak7802_usbboot_t *dev,
                              usb_host_client_handle_t client_hdl,
                              uint8_t dev_addr);
void ak7802_usbboot_close(ak7802_usbboot_t *dev);

esp_err_t ak7802_write_mem(ak7802_usbboot_t *dev, uint32_t addr,
                           const uint8_t *data, size_t len);
esp_err_t ak7802_read_mem(ak7802_usbboot_t *dev, uint32_t addr,
                          uint8_t *data, size_t len);
esp_err_t ak7802_poke32(ak7802_usbboot_t *dev, uint32_t addr, uint32_t value);
esp_err_t ak7802_execute(ak7802_usbboot_t *dev, uint32_t addr,
                         bool wait_for_return, uint32_t timeout_ms);
esp_err_t ak7802_probe_bootrom(ak7802_usbboot_t *dev);

#ifdef __cplusplus
}
#endif
