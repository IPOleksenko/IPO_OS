#ifndef _USB_XHCI_H
#define _USB_XHCI_H

#include <stdint.h>

void usb_xhci_init(void);
void usb_xhci_poll(void);
uint32_t usb_xhci_get_msc_count(void);
uint32_t usb_xhci_get_hid_count(void);

#endif
