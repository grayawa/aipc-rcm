#include "ak7802_protocol.h"

#include <string.h>

#define AK7802_HEADER_MAGIC 0x0052
#define AK7802_TAIL_MAGIC   0x1413
#define AK7802_SYNC_BYTE    0x60

static void put_le16(uint8_t *dst, uint16_t value)
{
    dst[0] = (uint8_t)(value & 0xFF);
    dst[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *dst, uint32_t value)
{
    dst[0] = (uint8_t)(value & 0xFF);
    dst[1] = (uint8_t)((value >> 8) & 0xFF);
    dst[2] = (uint8_t)((value >> 16) & 0xFF);
    dst[3] = (uint8_t)((value >> 24) & 0xFF);
}

void ak7802_build_cmd_frame(uint8_t frame[AK7802_CMD_FRAME_SIZE],
                            ak7802_opcode_t opcode,
                            uint32_t addr,
                            uint32_t arg0,
                            uint32_t arg1)
{
    memset(frame, 0, AK7802_CMD_FRAME_SIZE);
    memset(frame, AK7802_SYNC_BYTE, 0x1C);

    put_le16(&frame[0x1E], AK7802_HEADER_MAGIC);
    frame[0x31] = (uint8_t)opcode;
    put_le32(&frame[0x32], addr);
    put_le32(&frame[0x36], arg0);
    put_le32(&frame[0x3A], arg1);
    put_le16(&frame[0x3E], AK7802_TAIL_MAGIC);
}
