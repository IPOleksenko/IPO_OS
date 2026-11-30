#ifndef IPO_DRIVER_STORAGE_NVME_H
#define IPO_DRIVER_STORAGE_NVME_H

#include <stdint.h>
#include <stdbool.h>

void nvme_init(void);
uint32_t nvme_get_device_count(void);

#endif /* IPO_DRIVER_STORAGE_NVME_H */
