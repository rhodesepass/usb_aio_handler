#pragma once

#include <stdbool.h>

#ifndef USB_PLUGIN_LOCK
#define USB_PLUGIN_LOCK "/run/epass-usb-plugin.lock"
#endif
#define USB_PLUGIN_ID_SIZE 32

typedef struct {
    int lock_fd;
    int ctl_fd;
} usb_plugin_t;

/* On success the caller owns the UDC. Watch ctl_fd for POLLIN/HUP and
 * release only after all endpoint threads, mounts and gadgets are gone. */
int usb_plugin_acquire(usb_plugin_t *plugin, const char *id);
bool usb_plugin_stop_requested(const usb_plugin_t *plugin);
void usb_plugin_release(usb_plugin_t *plugin, bool failed);
