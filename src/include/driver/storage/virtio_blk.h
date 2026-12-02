#ifndef IPO_DRIVER_STORAGE_VIRTIO_BLK_H
#define IPO_DRIVER_STORAGE_VIRTIO_BLK_H

#include <stdint.h>
#include <stdbool.h>

void virtio_blk_init(void);
uint32_t virtio_blk_get_device_count(void);

#endif /* IPO_DRIVER_STORAGE_VIRTIO_BLK_H */
