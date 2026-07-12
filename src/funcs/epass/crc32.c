#include "crc32.h"

uint32_t usb_responder_crc32_update(uint32_t state, const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        state ^= data[i];
        for (uint32_t bit = 0; bit < 8; ++bit) {
            state = (state >> 1) ^ (0xEDB88320u & (0u - (state & 1u)));
        }
    }
    return state;
}

uint32_t usb_responder_crc32(const uint8_t* data, size_t size) {
    return usb_responder_crc32_final(usb_responder_crc32_update(USB_RESPONDER_CRC32_INIT, data, size));
}
