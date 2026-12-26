#include "usb_func.h"
#include "funcs/greeter/greeter.h"
#include "funcs/epass/epass_module.h"
#include "funcs/mtp/mtp_module.h"
#include "funcs/fido/fido_module.h"
#include "funcs/ble/ble_module.h"
#include <string.h>

const usb_func_ops_t *usb_func_table[USB_FUNC_COUNT] = {
    [USB_FUNC_GREETER] = &greeter_ops,
    [USB_FUNC_MTP] = &mtp_ops,
    [USB_FUNC_EPASS] = &epass_ops,
    [USB_FUNC_FIDO] = &fido_ops,
    [USB_FUNC_BLE] = &ble_ops,
};

const usb_func_ops_t *usb_func_by_name(const char *name, usb_func_id_t *out_id) {
    for (int i = 0; i < USB_FUNC_COUNT; i++) {
        if (usb_func_table[i] && strcmp(usb_func_table[i]->name, name) == 0) {
            if (out_id) *out_id = (usb_func_id_t)i;
            return usb_func_table[i];
        }
    }
    return NULL;
}
