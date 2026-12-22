#ifndef DRIVER_AUDIO_HW_H
#define DRIVER_AUDIO_HW_H

#include <stdint.h>
#include <stdbool.h>
#include <driver/audio_core.h>

typedef struct audio_hw_ops {
    int         backend_id;
    const char *name;
    const char *dev_info_name;
    bool        supports_irq;
    bool        supports_dma;
    bool        supports_capture;
    uint32_t    sample_rate;
    uint32_t    capture_rate;
    uint32_t    ring_frames;
    uint32_t    period_frames;
    int16_t    *(*get_dma_ring)(void);
    uint32_t    (*get_hw_frame)(void);
    bool        (*start)(void);
    void        (*stop)(void);
    void        (*commit_frames)(uint64_t write_start, uint32_t count);
    void        (*set_master_vol)(uint8_t left, uint8_t right);
    bool        (*capture_start)(void);
    void        (*capture_stop)(void);
    uint32_t    (*capture_poll_s16)(int16_t *out_stereo, uint32_t max_frames);
} audio_hw_ops_t;

void audio_notify_irq_work(void);

const audio_hw_ops_t *ac97_probe(void);
const audio_hw_ops_t *es1370_probe(void);
const audio_hw_ops_t *hda_probe(void);
const audio_hw_ops_t *virtio_sound_probe(void);

#endif /* DRIVER_AUDIO_HW_H */
