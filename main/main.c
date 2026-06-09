#include <inttypes.h>
#include <string.h>

#include "ak7802_protocol.h"
#include "ak7802_usbboot.h"
#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "usb/usb_host.h"

static const char *TAG = "aipc-booter";

extern const uint8_t payload_bin_start[] asm("_binary_payload_bin_start");
extern const uint8_t payload_bin_end[] asm("_binary_payload_bin_end");
extern const uint8_t ddr_init_bin_start[] asm("_binary_ddr_init_bin_start");
extern const uint8_t ddr_init_bin_end[] asm("_binary_ddr_init_bin_end");
extern const uint8_t ipl_bin_start[] asm("_binary_ipl_bin_start");
extern const uint8_t ipl_bin_end[] asm("_binary_ipl_bin_end");

typedef struct {
    usb_host_client_handle_t client_hdl;
    uint8_t pending_dev_addr;
    bool has_pending_dev;
    ak7802_usbboot_t dev;
} client_ctx_t;

static void vbus_power_set(bool enable)
{
#if CONFIG_AIPC_VBUS_ENABLE_GPIO >= 0
    gpio_set_level(CONFIG_AIPC_VBUS_ENABLE_GPIO,
                   enable ? CONFIG_AIPC_VBUS_ENABLE_LEVEL : !CONFIG_AIPC_VBUS_ENABLE_LEVEL);
#endif
}

static void vbus_power_init(void)
{
#if CONFIG_AIPC_VBUS_ENABLE_GPIO >= 0
    gpio_config_t io_conf = {
        .pin_bit_mask = 1ULL << CONFIG_AIPC_VBUS_ENABLE_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    vbus_power_set(false);
#endif
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    client_ctx_t *ctx = (client_ctx_t *)arg;

    switch (event_msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        ctx->pending_dev_addr = event_msg->new_dev.address;
        ctx->has_pending_dev = true;
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        if (ctx->dev.dev_hdl == event_msg->dev_gone.dev_hdl) {
            ctx->dev.dev_gone = true;
        }
        break;
    default:
        break;
    }
}

#if CONFIG_AIPC_BOOT_AIPC_IPL
#if CONFIG_AIPC_FIRMWARE_1_88
#define AIPC_FIRMWARE_LABEL "1.88"
#else
#define AIPC_FIRMWARE_LABEL "1.58.2"
#endif

static uint32_t read_le32(const uint8_t data[4])
{
    return (uint32_t)data[0] |
           ((uint32_t)data[1] << 8) |
           ((uint32_t)data[2] << 16) |
           ((uint32_t)data[3] << 24);
}

static esp_err_t ak7802_rmw32(ak7802_usbboot_t *dev, uint32_t addr,
                              uint32_t clear_mask, uint32_t set_mask)
{
    uint8_t cur_buf[4] = { 0 };

    ESP_RETURN_ON_ERROR(ak7802_read_mem(dev, addr, cur_buf, sizeof(cur_buf)), TAG, "read RMW value");
    const uint32_t cur = read_le32(cur_buf);
    const uint32_t next = (cur & ~clear_mask) | set_mask;
    return ak7802_poke32(dev, addr, next);
}

static esp_err_t run_nand_init_v1_58_2(ak7802_usbboot_t *dev)
{
    ESP_RETURN_ON_ERROR(ak7802_rmw32(dev, 0x08000074, 0x00000018, 0x00000008), TAG, "nand rmw sharepin 0");
    ESP_RETURN_ON_ERROR(ak7802_rmw32(dev, 0x08000078, 0x00000000, 0x00C70200), TAG, "nand rmw sharepin 1");
    ESP_RETURN_ON_ERROR(ak7802_rmw32(dev, 0x2002C090, 0x00000E00, 0x00000000), TAG, "nand rmw L2 assign");
    ESP_RETURN_ON_ERROR(ak7802_rmw32(dev, 0x2002C088, 0x00000000, 0x00010000), TAG, "nand rmw L2 enable");
    ESP_RETURN_ON_ERROR(ak7802_rmw32(dev, 0x2002C088, 0x00000000, 0x01000000), TAG, "nand rmw L2 flush");
    ESP_RETURN_ON_ERROR(ak7802_rmw32(dev, 0x2002C084, 0x00000000, 0x30000000), TAG, "nand rmw DMA path");

    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x2002A05C, 0x000F5BD1), TAG, "nand timing 0");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x2002A15C, 0x00030230), TAG, "nand timing A");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x2002A160, 0x00040203), TAG, "nand timing B");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x2002B000, 0x00010000), TAG, "nand ECC enable");

    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x30E00D00, 64), TAG, "nand pages_per_block");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x30E00D04, 3), TAG, "nand page cycles");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x30E00D08, 4), TAG, "nand chunks_per_page");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x30E00D0C, 2048), TAG, "nand page_size");
    ESP_RETURN_ON_ERROR(ak7802_poke32(dev, 0x30E00D10, 2), TAG, "nand col cycles");

    return ESP_OK;
}

static esp_err_t run_aipc_ipl_flow(ak7802_usbboot_t *dev)
{
    const size_t ddr_init_len = (size_t)(ddr_init_bin_end - ddr_init_bin_start);
    const size_t ipl_len = (size_t)(ipl_bin_end - ipl_bin_start);

    ESP_LOGI(TAG, "run aipc-os IPL flow for firmware %s", AIPC_FIRMWARE_LABEL);

    if (ddr_init_len < 32 || ipl_len < 32) {
        ESP_LOGE(TAG, "ddr_init.bin or ipl.bin still looks like a placeholder: ddr=%u ipl=%u",
                 (unsigned)ddr_init_len, (unsigned)ipl_len);
        return ESP_ERR_INVALID_SIZE;
    }

    ESP_LOGI(TAG, "upload DDR init stub (%u bytes) to 0x%08" PRIx32,
             (unsigned)ddr_init_len, (uint32_t)CONFIG_AIPC_DDR_STUB_ADDR);
    ESP_RETURN_ON_ERROR(ak7802_write_mem(dev, CONFIG_AIPC_DDR_STUB_ADDR,
                                         ddr_init_bin_start, ddr_init_len),
                        TAG, "DDR init upload");
    ESP_RETURN_ON_ERROR(ak7802_execute(dev, CONFIG_AIPC_DDR_STUB_ADDR,
                                       true, CONFIG_AIPC_DDR_INIT_WAIT_MS),
                        TAG, "DDR init execute");

#if CONFIG_AIPC_IPL_SKIP_NAND_INIT
    ESP_LOGI(TAG, "NAND init skipped");
#elif CONFIG_AIPC_FIRMWARE_1_58_2
    ESP_LOGI(TAG, "run NAND init pokes for v1.58.2 layout");
    ESP_RETURN_ON_ERROR(run_nand_init_v1_58_2(dev), TAG, "NAND init");
#else
    ESP_LOGE(TAG, "usbboot_run.py NAND init constants are only mirrored for v1.58.2");
    ESP_LOGE(TAG, "enable CONFIG_AIPC_IPL_SKIP_NAND_INIT to mirror --skip-nand-init");
    return ESP_ERR_NOT_SUPPORTED;
#endif

    ESP_LOGI(TAG, "upload IPL (%u bytes) to 0x%08" PRIx32,
             (unsigned)ipl_len, (uint32_t)CONFIG_AIPC_IPL_ADDR);
    ESP_RETURN_ON_ERROR(ak7802_write_mem(dev, CONFIG_AIPC_IPL_ADDR,
                                         ipl_bin_start, ipl_len),
                        TAG, "IPL upload");

    return ak7802_execute(dev, CONFIG_AIPC_IPL_ADDR, false, 0);
}
#endif

static esp_err_t run_boot_flow(ak7802_usbboot_t *dev)
{
    ESP_RETURN_ON_ERROR(ak7802_probe_bootrom(dev), TAG, "BootROM probe");

#if CONFIG_AIPC_BOOT_AIPC_IPL
    return run_aipc_ipl_flow(dev);
#else
#if CONFIG_AIPC_UPLOAD_PAYLOAD
    const size_t payload_len = (size_t)(payload_bin_end - payload_bin_start);
    if (payload_len == 0) {
        ESP_LOGW(TAG, "embedded payload.bin is empty; nothing to upload");
        return ESP_OK;
    }

    ESP_LOGI(TAG, "upload payload.bin (%u bytes) to 0x%08" PRIx32,
             (unsigned)payload_len, (uint32_t)CONFIG_AIPC_PAYLOAD_ADDR);
    ESP_RETURN_ON_ERROR(ak7802_write_mem(dev, CONFIG_AIPC_PAYLOAD_ADDR,
                                         payload_bin_start, payload_len),
                        TAG, "payload upload");

#if CONFIG_AIPC_EXECUTE_AFTER_UPLOAD
    ESP_RETURN_ON_ERROR(ak7802_execute(dev, CONFIG_AIPC_PAYLOAD_ADDR, false, 0),
                        TAG, "payload execute");
#endif
#else
    ESP_LOGI(TAG, "probe-only build; enable CONFIG_AIPC_UPLOAD_PAYLOAD to send payload.bin");
#endif

    return ESP_OK;
#endif
}

static void host_lib_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "host lib event error: %s", esp_err_to_name(err));
            continue;
        }
        if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

static esp_err_t process_device(client_ctx_t *ctx, uint8_t dev_addr)
{
    esp_err_t err = ak7802_usbboot_open(&ctx->dev, ctx->client_hdl, dev_addr);
    if (err == ESP_ERR_NOT_FOUND) {
        return ESP_OK;
    }
    ESP_RETURN_ON_ERROR(err, TAG, "open AK7802");

    err = run_boot_flow(&ctx->dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "boot flow failed: %s", esp_err_to_name(err));
    } else {
        ESP_LOGI(TAG, "boot flow complete");
    }

    ak7802_usbboot_close(&ctx->dev);
    return err;
}

static void client_task(void *arg)
{
    (void)arg;

    client_ctx_t ctx = { 0 };
    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 4,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = &ctx,
        },
    };
    ESP_ERROR_CHECK(usb_host_client_register(&client_config, &ctx.client_hdl));

    ESP_LOGI(TAG, "waiting for AK7802 USB boot device %04x:%04x",
             AK7802_VID, AK7802_PID);

    while (true) {
        esp_err_t err = usb_host_client_handle_events(ctx.client_hdl, pdMS_TO_TICKS(100));
        if (err != ESP_OK && err != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "client event error: %s", esp_err_to_name(err));
        }

        if (!ctx.has_pending_dev) {
            uint8_t addrs[4] = { 0 };
            int num_devs = 0;
            if (usb_host_device_addr_list_fill(4, addrs, &num_devs) == ESP_OK && num_devs > 0) {
                ctx.pending_dev_addr = addrs[0];
                ctx.has_pending_dev = true;
            }
        }

        if (ctx.has_pending_dev) {
            uint8_t addr = ctx.pending_dev_addr;
            ctx.has_pending_dev = false;
            (void)process_device(&ctx, addr);
            ESP_LOGI(TAG, "waiting for next AK7802 device");
        }
    }
}

void app_main(void)
{
    vbus_power_init();

    usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .root_port_unpowered = true,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };

    ESP_ERROR_CHECK(usb_host_install(&host_config));
    xTaskCreatePinnedToCore(host_lib_task, "usb_host", 4096, NULL, 20, NULL, tskNO_AFFINITY);

    vbus_power_set(false);
    usb_host_lib_set_root_port_power(false);
    vTaskDelay(pdMS_TO_TICKS(100));

    vbus_power_set(true);
    ESP_ERROR_CHECK(usb_host_lib_set_root_port_power(true));

    xTaskCreatePinnedToCore(client_task, "ak7802_client", 8192, NULL, 10, NULL, tskNO_AFFINITY);
}
