#ifndef IPO_DRIVER_INPUT_VIRTIO_INPUT_H
#define IPO_DRIVER_INPUT_VIRTIO_INPUT_H

#include <stdint.h>
#include <stdbool.h>

void virtio_input_init(void);
void virtio_input_poll(void);
uint32_t virtio_input_get_device_count(void);

#endif /* IPO_DRIVER_INPUT_VIRTIO_INPUT_H */
