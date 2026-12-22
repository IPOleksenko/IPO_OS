#ifndef IPO_DRIVER_USB_UHCI_H
#define IPO_DRIVER_USB_UHCI_H

#include <stdint.h>

void usb_uhci_init(void);
uint32_t usb_uhci_get_msc_count(void);

#endif /* IPO_DRIVER_USB_UHCI_H */
