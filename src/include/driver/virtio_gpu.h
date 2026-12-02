#ifndef IPO_DRIVER_VIRTIO_GPU_H
#define IPO_DRIVER_VIRTIO_GPU_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <ipo/gpu.h>

#ifdef __cplusplus
extern "C" {
#endif

struct wm_window;

/* Probe PCI for VirtIO-GPU (0x1AF4:0x1050), negotiate features (VirGL 3D / 2D),
 * and initialize VirGL 3D pipeline state objects if available. */
bool virtio_gpu_init(void);

/* Query availability and active execution tier. */
bool virtio_gpu_is_hw_detected(void);
bool virtio_gpu_is_2d_available(void);
bool virtio_gpu_is_3d_available(void);
bool virtio_gpu_is_primary_scanout(void);
bool virtio_gpu_scanout_has_display(void);
uint32_t virtio_gpu_get_max_samples(void);
uint32_t virtio_gpu_get_max_width(void);
uint32_t virtio_gpu_get_max_height(void);

int  virtio_gpu_get_info(ipo_gpu_info_t *out_info);
int  virtio_gpu_set_mode(uint32_t force_cpu);
void virtio_gpu_record_cpu_fallback(void);

/* User/kernel context and GPU resource lifecycle (owner_pid=0 for kernel). */
uint32_t virtio_gpu_ctx_create(uint32_t owner_pid, const char *debug_name);
int      virtio_gpu_ctx_destroy(uint32_t ctx_id, uint32_t caller_pid);
void     virtio_gpu_destroy_owner_resources(uint32_t owner_pid);
bool     virtio_gpu_try_destroy_owner_resources(uint32_t owner_pid);
void     virtio_gpu_force_unlock_self(void);

uint32_t virtio_gpu_res_create(uint32_t ctx_id, uint32_t caller_pid,
                               const ipo_gpu_res_desc_t *desc);
int      virtio_gpu_res_upload(uint32_t ctx_id, uint32_t caller_pid,
                               uint32_t res_id, uint32_t offset_bytes,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                               uint32_t stride_bytes, const void *data, uint32_t byte_size);
int      virtio_gpu_res_destroy(uint32_t res_id, uint32_t caller_pid);

/* Execute a batched command buffer (clear, state, uniforms, draw, blit, readback, present). */
int      virtio_gpu_submit_batch(const ipo_gpu_batch_desc_t *batch, uint32_t caller_pid);

/* Present an XRGB8888 surface onto a VirtIO-GPU scanout when primary scanout is enabled. */
bool     virtio_gpu_scanout_present_xrgb8888(const uint32_t *xrgb, int width, int height,
                                             int stride_pixels, int rx, int ry, int rw, int rh);
void     virtio_gpu_scanout_disable(void);

/* Present a rendered GPU color target directly into a WM window or screen. */
int      virtio_gpu_present_res_to_window(uint32_t res_id, struct wm_window *win,
                                          int src_w, int src_h, uint32_t caller_pid);

#ifdef __cplusplus
}
#endif

#endif /* IPO_DRIVER_VIRTIO_GPU_H */
