#ifndef _USB_EHCI_H
#define _USB_EHCI_H

#include <stdint.h>

void usb_ehci_init(void);
uint32_t usb_ehci_get_msc_count(void);

#endif
