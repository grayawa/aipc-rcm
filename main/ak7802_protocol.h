#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AK7802_VID 0x0471
#define AK7802_PID 0x0666

#define AK7802_EP_BULK_IN  0x82
#define AK7802_EP_BULK_OUT 0x03

#define AK7802_USB_MPS 64
#define AK7802_CMD_FRAME_SIZE 64

typedef enum {
    AK7802_OPCODE_WRITE32        = 0x1F,
    AK7802_OPCODE_DOWNLOAD_DONE  = 0x3C,
    AK7802_OPCODE_DOWNLOAD_BEGIN = 0x3F,
    AK7802_OPCODE_UPLOAD_BEGIN   = 0x7F,
    AK7802_OPCODE_EXECUTE        = 0x9F,
} ak7802_opcode_t;

void ak7802_build_cmd_frame(uint8_t frame[AK7802_CMD_FRAME_SIZE],
                            ak7802_opcode_t opcode,
                            uint32_t addr,
                            uint32_t arg0,
                            uint32_t arg1);

#ifdef __cplusplus
}
#endif
