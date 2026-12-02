#ifndef IPO_DRIVER_STORAGE_AHCI_H
#define IPO_DRIVER_STORAGE_AHCI_H

#include <stdint.h>
#include <stdbool.h>

void ahci_init(void);
uint32_t ahci_get_device_count(void);

#endif /* IPO_DRIVER_STORAGE_AHCI_H */
