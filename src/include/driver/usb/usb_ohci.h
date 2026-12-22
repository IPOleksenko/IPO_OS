#ifndef IPO_DRIVER_USB_OHCI_H
#define IPO_DRIVER_USB_OHCI_H

#include <stdint.h>

void usb_ohci_init(void);
uint32_t usb_ohci_get_msc_count(void);

#endif /* IPO_DRIVER_USB_OHCI_H */
