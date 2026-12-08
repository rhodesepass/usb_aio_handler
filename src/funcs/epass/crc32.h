#ifndef USB_RESPONDER_CRC32_H
#define USB_RESPONDER_CRC32_H

#include <stddef.h>
#include <stdint.h>

uint32_t usb_responder_crc32(const uint8_t* data, size_t size);

/* 流式三段：INIT 起始 -> update 逐块累加 -> final 收尾，
 * 结果与一次性 usb_responder_crc32 一致。 */
#define USB_RESPONDER_CRC32_INIT 0xFFFFFFFFu
uint32_t usb_responder_crc32_update(uint32_t state, const uint8_t* data, size_t size);
#define usb_responder_crc32_final(state) ((state) ^ 0xFFFFFFFFu)

#endif
