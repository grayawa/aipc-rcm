#include "ak7802_usbboot.h"

#include <inttypes.h>
#include <string.h>

#include "ak7802_protocol.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "sdkconfig.h"
#include "usb/usb_types_ch9.h"

#define AK7802_BULK_CHUNK 4096
#define AK7802_DEFAULT_TIMEOUT_MS 3000
#define AK7802_BOOTROM_PROBE_ADDR 0x00000000

static const char *TAG = "ak7802";
static const uint8_t s_bootrom_probe_bytes[4] = { 0x06, 0x00, 0x00, 0xEA };

#if CONFIG_AIPC_TRACE_USB_OUT
static uint32_t s_trace_out_transfer_seq;

static void trace_ep3_out_transfer(const uint8_t *data, size_t len)
{
    const uint32_t transfer_seq = s_trace_out_transfer_seq++;
    size_t trace_len = len;

    if (CONFIG_AIPC_TRACE_USB_OUT_MAX_BYTES > 0 &&
        trace_len > CONFIG_AIPC_TRACE_USB_OUT_MAX_BYTES) {
        trace_len = CONFIG_AIPC_TRACE_USB_OUT_MAX_BYTES;
    }

    ESP_LOGI(TAG, "TRACE EP3 OUT transfer=%" PRIu32 " total_len=%u traced_len=%u",
             transfer_seq, (unsigned)len, (unsigned)trace_len);

    for (size_t offset = 0; offset < trace_len; offset += AK7802_USB_MPS) {
        const size_t bus_packet_len = (len - offset > AK7802_USB_MPS) ?
                                      AK7802_USB_MPS : (len - offset);
        const size_t shown_len = (trace_len - offset > bus_packet_len) ?
                                 bus_packet_len : (trace_len - offset);

        ESP_LOGI(TAG,
                 "TRACE EP3 OUT transfer=%" PRIu32 " packet=%u bus_offset=0x%04x bus_packet_len=%u shown_len=%u",
                 transfer_seq,
                 (unsigned)(offset / AK7802_USB_MPS),
                 (unsigned)offset,
                 (unsigned)bus_packet_len,
                 (unsigned)shown_len);
        ESP_LOG_BUFFER_HEXDUMP(TAG, data + offset, shown_len, ESP_LOG_INFO);
    }

    if (trace_len < len) {
        ESP_LOGI(TAG, "TRACE EP3 OUT transfer=%" PRIu32 " truncated %u bytes",
                 transfer_seq, (unsigned)(len - trace_len));
    }
}
#endif

typedef struct {
    bool done;
    usb_transfer_status_t status;
    int actual_num_bytes;
} transfer_wait_t;

static size_t round_up_mps(size_t len)
{
    size_t rounded = (len + AK7802_USB_MPS - 1) & ~(AK7802_USB_MPS - 1);
    return rounded ? rounded : AK7802_USB_MPS;
}

static void transfer_cb(usb_transfer_t *transfer)
{
    transfer_wait_t *wait = (transfer_wait_t *)transfer->context;
    wait->status = transfer->status;
    wait->actual_num_bytes = transfer->actual_num_bytes;
    wait->done = true;
}

static esp_err_t handle_client_events(ak7802_usbboot_t *dev, uint32_t timeout_ms)
{
    esp_err_t err = usb_host_client_handle_events(dev->client_hdl, pdMS_TO_TICKS(timeout_ms));
    if (err == ESP_ERR_TIMEOUT) {
        return ESP_OK;
    }
    return err;
}

static esp_err_t wait_transfer(ak7802_usbboot_t *dev, transfer_wait_t *wait, uint32_t timeout_ms)
{
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;

    while (!wait->done) {
        if (dev->dev_gone) {
            return ESP_ERR_INVALID_STATE;
        }
        if (esp_timer_get_time() > deadline_us) {
            return ESP_ERR_TIMEOUT;
        }

        uint32_t slice_ms = 25;
        int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us < (int64_t)slice_ms * 1000) {
            slice_ms = (uint32_t)(remaining_us / 1000);
            if (slice_ms == 0) {
                slice_ms = 1;
            }
        }

        ESP_RETURN_ON_ERROR(handle_client_events(dev, slice_ms), TAG, "client events");
    }

    if (wait->status != USB_TRANSFER_STATUS_COMPLETED) {
        ESP_LOGW(TAG, "transfer failed: status=%d actual=%d", wait->status, wait->actual_num_bytes);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t submit_out_prepared(ak7802_usbboot_t *dev, size_t len, uint32_t timeout_ms)
{
    if (len > dev->xfer_out->data_buffer_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    transfer_wait_t wait = { 0 };
    dev->xfer_out->num_bytes = (int)len;
    dev->xfer_out->device_handle = dev->dev_hdl;
    dev->xfer_out->bEndpointAddress = AK7802_EP_BULK_OUT;
    dev->xfer_out->callback = transfer_cb;
    dev->xfer_out->context = &wait;
    dev->xfer_out->timeout_ms = timeout_ms;
    dev->xfer_out->flags = 0;

#if CONFIG_AIPC_TRACE_USB_OUT
    trace_ep3_out_transfer(dev->xfer_out->data_buffer, len);
#endif

    ESP_RETURN_ON_ERROR(usb_host_transfer_submit(dev->xfer_out), TAG, "submit OUT");
    ESP_RETURN_ON_ERROR(wait_transfer(dev, &wait, timeout_ms), TAG, "wait OUT");

    if (wait.actual_num_bytes != (int)len) {
        ESP_LOGW(TAG, "short OUT: %d/%u", wait.actual_num_bytes, (unsigned)len);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t bulk_out(ak7802_usbboot_t *dev, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (len > dev->xfer_out->data_buffer_size) {
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(dev->xfer_out->data_buffer, data, len);
    return submit_out_prepared(dev, len, timeout_ms);
}

static esp_err_t bulk_in(ak7802_usbboot_t *dev, uint8_t *data, size_t max_len,
                         size_t *actual_len, uint32_t timeout_ms)
{
    size_t request_len = round_up_mps(max_len);
    if (request_len > dev->xfer_in->data_buffer_size) {
        return ESP_ERR_INVALID_SIZE;
    }

    transfer_wait_t wait = { 0 };
    dev->xfer_in->num_bytes = (int)request_len;
    dev->xfer_in->device_handle = dev->dev_hdl;
    dev->xfer_in->bEndpointAddress = AK7802_EP_BULK_IN;
    dev->xfer_in->callback = transfer_cb;
    dev->xfer_in->context = &wait;
    dev->xfer_in->timeout_ms = timeout_ms;
    dev->xfer_in->flags = 0;

    ESP_RETURN_ON_ERROR(usb_host_transfer_submit(dev->xfer_in), TAG, "submit IN");
    ESP_RETURN_ON_ERROR(wait_transfer(dev, &wait, timeout_ms), TAG, "wait IN");

    if (wait.actual_num_bytes > (int)max_len) {
        ESP_LOGW(TAG, "IN overflow for caller: %d/%u", wait.actual_num_bytes, (unsigned)max_len);
        return ESP_ERR_INVALID_SIZE;
    }

    if (data != NULL && wait.actual_num_bytes > 0) {
        memcpy(data, dev->xfer_in->data_buffer, (size_t)wait.actual_num_bytes);
    }
    if (actual_len != NULL) {
        *actual_len = (size_t)wait.actual_num_bytes;
    }
    return ESP_OK;
}

static esp_err_t send_cmd(ak7802_usbboot_t *dev, ak7802_opcode_t opcode,
                          uint32_t addr, uint32_t arg0, uint32_t arg1)
{
    uint8_t frame[AK7802_CMD_FRAME_SIZE];
    ak7802_build_cmd_frame(frame, opcode, addr, arg0, arg1);
    return bulk_out(dev, frame, sizeof(frame), AK7802_DEFAULT_TIMEOUT_MS);
}

static esp_err_t drain_upload_zlp(ak7802_usbboot_t *dev, uint32_t timeout_ms)
{
    size_t got = 0;
    esp_err_t err = bulk_in(dev, NULL, AK7802_USB_MPS, &got, timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    if (got != 0) {
        ESP_LOGW(TAG, "expected upload ZLP, got %u bytes", (unsigned)got);
    }
    return ESP_OK;
}

esp_err_t ak7802_usbboot_open(ak7802_usbboot_t *dev,
                              usb_host_client_handle_t client_hdl,
                              uint8_t dev_addr)
{
    esp_err_t ret = ESP_OK;

    memset(dev, 0, sizeof(*dev));
    dev->client_hdl = client_hdl;

    ESP_RETURN_ON_ERROR(usb_host_device_open(client_hdl, dev_addr, &dev->dev_hdl), TAG, "open device");

    const usb_device_desc_t *desc = NULL;
    ESP_GOTO_ON_ERROR(usb_host_get_device_descriptor(dev->dev_hdl, &desc), fail, TAG, "device descriptor");
    if (desc->idVendor != AK7802_VID || desc->idProduct != AK7802_PID) {
        ESP_LOGI(TAG, "ignore USB device %04x:%04x", desc->idVendor, desc->idProduct);
        goto fail_not_found;
    }

    ESP_LOGI(TAG, "AK7802 found: %04x:%04x", desc->idVendor, desc->idProduct);
    ESP_GOTO_ON_ERROR(usb_host_interface_claim(client_hdl, dev->dev_hdl, 0, 0), fail, TAG, "claim interface 0");
    dev->interface_claimed = true;

    ESP_GOTO_ON_ERROR(usb_host_transfer_alloc(AK7802_BULK_CHUNK, 0, &dev->xfer_in),
                      fail, TAG, "alloc IN transfer");
    ESP_GOTO_ON_ERROR(usb_host_transfer_alloc(AK7802_BULK_CHUNK, 0, &dev->xfer_out),
                      fail, TAG, "alloc OUT transfer");
    return ESP_OK;

fail_not_found:
    ak7802_usbboot_close(dev);
    return ESP_ERR_NOT_FOUND;
fail:
    ak7802_usbboot_close(dev);
    return ret;
}

void ak7802_usbboot_close(ak7802_usbboot_t *dev)
{
    if (dev->xfer_in != NULL) {
        usb_host_transfer_free(dev->xfer_in);
        dev->xfer_in = NULL;
    }
    if (dev->xfer_out != NULL) {
        usb_host_transfer_free(dev->xfer_out);
        dev->xfer_out = NULL;
    }
    if (dev->interface_claimed && dev->dev_hdl != NULL) {
        usb_host_interface_release(dev->client_hdl, dev->dev_hdl, 0);
        dev->interface_claimed = false;
    }
    if (dev->dev_hdl != NULL) {
        usb_host_device_close(dev->client_hdl, dev->dev_hdl);
        dev->dev_hdl = NULL;
    }
}

esp_err_t ak7802_write_mem(ak7802_usbboot_t *dev, uint32_t addr,
                           const uint8_t *data, size_t len)
{
    size_t padded_len = (len + 3U) & ~3U;

    ESP_LOGI(TAG, "write %" PRIu32 " bytes to 0x%08" PRIx32,
             (uint32_t)padded_len, addr);
    ESP_RETURN_ON_ERROR(send_cmd(dev, AK7802_OPCODE_DOWNLOAD_BEGIN, addr,
                                 (uint32_t)padded_len, 0), TAG, "DOWNLOAD_BEGIN");

    size_t offset = 0;
    while (offset < padded_len) {
        size_t chunk_len = padded_len - offset;
        if (chunk_len > AK7802_BULK_CHUNK) {
            chunk_len = AK7802_BULK_CHUNK;
        }

        size_t src_len = 0;
        if (offset < len) {
            src_len = len - offset;
            if (src_len > chunk_len) {
                src_len = chunk_len;
            }
            memcpy(dev->xfer_out->data_buffer, data + offset, src_len);
        }
        if (src_len < chunk_len) {
            memset(dev->xfer_out->data_buffer + src_len, 0, chunk_len - src_len);
        }

        ESP_RETURN_ON_ERROR(submit_out_prepared(dev, chunk_len, AK7802_DEFAULT_TIMEOUT_MS),
                            TAG, "download data");
        offset += chunk_len;
    }

    return send_cmd(dev, AK7802_OPCODE_DOWNLOAD_DONE, 0, 0, 0);
}

esp_err_t ak7802_read_mem(ak7802_usbboot_t *dev, uint32_t addr,
                          uint8_t *data, size_t len)
{
    ESP_LOGI(TAG, "read %u bytes from 0x%08" PRIx32, (unsigned)len, addr);
    ESP_RETURN_ON_ERROR(send_cmd(dev, AK7802_OPCODE_UPLOAD_BEGIN, addr, (uint32_t)len, 0),
                        TAG, "UPLOAD_BEGIN");

    size_t offset = 0;
    while (offset < len) {
        size_t max_len = len - offset;
        if (max_len > AK7802_BULK_CHUNK) {
            max_len = AK7802_BULK_CHUNK;
        }

        size_t got = 0;
        ESP_RETURN_ON_ERROR(bulk_in(dev, data + offset, max_len, &got, AK7802_DEFAULT_TIMEOUT_MS),
                            TAG, "upload data");
        if (got == 0 || got > len - offset) {
            ESP_LOGW(TAG, "unexpected upload chunk: got=%u remaining=%u",
                     (unsigned)got, (unsigned)(len - offset));
            return ESP_FAIL;
        }
        offset += got;
    }

    return drain_upload_zlp(dev, AK7802_DEFAULT_TIMEOUT_MS);
}

esp_err_t ak7802_poke32(ak7802_usbboot_t *dev, uint32_t addr, uint32_t value)
{
    ESP_LOGI(TAG, "poke 0x%08" PRIx32 " -> 0x%08" PRIx32, value, addr);
    return send_cmd(dev, AK7802_OPCODE_WRITE32, addr, 0, value);
}

esp_err_t ak7802_execute(ak7802_usbboot_t *dev, uint32_t addr,
                         bool wait_for_return, uint32_t timeout_ms)
{
    ESP_LOGI(TAG, "execute 0x%08" PRIx32, addr);
    ESP_RETURN_ON_ERROR(send_cmd(dev, AK7802_OPCODE_EXECUTE, addr, 0, 0), TAG, "EXECUTE");

    if (!wait_for_return) {
        return ESP_OK;
    }

    if (timeout_ms == 0) {
        timeout_ms = 100;
    }

    vTaskDelay(pdMS_TO_TICKS(timeout_ms));
    return ak7802_probe_bootrom(dev);
}

esp_err_t ak7802_probe_bootrom(ak7802_usbboot_t *dev)
{
    uint8_t probe[sizeof(s_bootrom_probe_bytes)] = { 0 };

    ESP_RETURN_ON_ERROR(send_cmd(dev, AK7802_OPCODE_UPLOAD_BEGIN,
                                 AK7802_BOOTROM_PROBE_ADDR,
                                 sizeof(s_bootrom_probe_bytes), 0),
                        TAG, "probe UPLOAD_BEGIN");

    size_t got = 0;
    ESP_RETURN_ON_ERROR(bulk_in(dev, probe, sizeof(probe), &got, AK7802_DEFAULT_TIMEOUT_MS),
                        TAG, "probe read");
    ESP_RETURN_ON_ERROR(drain_upload_zlp(dev, AK7802_DEFAULT_TIMEOUT_MS), TAG, "probe drain");

    if (got != sizeof(s_bootrom_probe_bytes) ||
        memcmp(probe, s_bootrom_probe_bytes, sizeof(s_bootrom_probe_bytes)) != 0) {
        ESP_LOGW(TAG, "BootROM probe mismatch: got=%u %02x %02x %02x %02x",
                 (unsigned)got, probe[0], probe[1], probe[2], probe[3]);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "BootROM probe OK");
    return ESP_OK;
}
