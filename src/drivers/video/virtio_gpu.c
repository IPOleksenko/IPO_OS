/* VirtIO-GPU (0x1AF4:0x1050) 2D DMA + VirGL 3D Hardware GPU Driver.
 * Falls back cleanly to Tier 1 (VirtIO 2D) or Tier 0 (CPU/BGA) when absent. */

#include <driver/virtio_gpu.h>
#include <driver/pci.h>
#include <driver/vbe_bga.h>
#include <vga_gfx.h>
#include <wm.h>
#include <syscall.h>
#include <ioport.h>
#include <kernel/process.h>
#include <kernel/smp.h>
#include <file_system/ipo_fs.h>
#include <arch/cpu_regs.h>
#include <memory/kmalloc.h>
#include <memory/address_space.h>
#include <system/timer.h>
#include <string.h>
#include <stdio.h>

#include "virtio_gpu_shaders.h"

/* =========================================================================
 * VirtIO 1.0 Modern PCI + VirtIO-GPU Hardware Definitions
 * ========================================================================= */
#define VIRTIO_PCI_VENDOR_ID       0x1AF4u
#define VIRTIO_PCI_DEV_GPU         0x1050u

#define VIRTIO_PCI_CAP_COMMON_CFG  1u
#define VIRTIO_PCI_CAP_NOTIFY_CFG  2u
#define VIRTIO_PCI_CAP_ISR_CFG     3u
#define VIRTIO_PCI_CAP_DEVICE_CFG  4u

#define VIRTIO_STATUS_ACK          0x01u
#define VIRTIO_STATUS_DRIVER       0x02u
#define VIRTIO_STATUS_DRIVER_OK    0x04u
#define VIRTIO_STATUS_FEATURES_OK  0x08u

#define VIRTIO_GPU_F_VIRGL         (1u << 0)
#define VIRTIO_GPU_F_EDID          (1u << 1)

#define VRING_DESC_F_NEXT          1u
#define VRING_DESC_F_WRITE         2u
#define VRING_AVAIL_F_NO_INT       1u

#define VGPU_CMD_GET_DISPLAY_INFO  0x0100u
#define VGPU_CMD_RES_CREATE_2D     0x0101u
#define VGPU_CMD_RES_UNREF         0x0102u
#define VGPU_CMD_SET_SCANOUT       0x0103u
#define VGPU_CMD_RES_FLUSH         0x0104u
#define VGPU_CMD_XFER_TO_HOST_2D   0x0105u
#define VGPU_CMD_RES_ATTACH_BACK   0x0106u
#define VGPU_CMD_RES_DETACH_BACK   0x0107u
#define VGPU_CMD_GET_CAPSET_INFO   0x0108u
#define VGPU_CMD_GET_CAPSET        0x0109u

#define VGPU_CMD_CTX_CREATE        0x0200u
#define VGPU_CMD_CTX_DESTROY       0x0201u
#define VGPU_CMD_CTX_ATTACH_RES    0x0202u
#define VGPU_CMD_CTX_DETACH_RES    0x0203u
#define VGPU_CMD_RES_CREATE_3D     0x0204u
#define VGPU_CMD_XFER_TO_HOST_3D   0x0205u
#define VGPU_CMD_XFER_FROM_HOST_3D 0x0206u
#define VGPU_CMD_SUBMIT_3D         0x0207u

#define VGPU_CMD_UPDATE_CURSOR     0x0300u
#define VGPU_CMD_MOVE_CURSOR       0x0301u

#define VGPU_RESP_OK_NODATA        0x1100u
#define VGPU_RESP_OK_DISPLAY_INFO  0x1101u
#define VGPU_RESP_OK_CAPSET_INFO   0x1102u
#define VGPU_RESP_OK_CAPSET        0x1103u

#define VGPU_FLAG_FENCE            (1u << 0)
#define VGPU_CAPSET_VIRGL          1u
#define VGPU_CAPSET_VIRGL2         2u

/* =========================================================================
 * VirGL 3D Wire Protocol & Gallium Constants
 * ========================================================================= */
#define VIRGL_OBJ_BLEND            1u
#define VIRGL_OBJ_RASTERIZER       2u
#define VIRGL_OBJ_DSA              3u
#define VIRGL_OBJ_SHADER           4u
#define VIRGL_OBJ_VERTEX_ELEMENTS  5u
#define VIRGL_OBJ_SAMPLER_VIEW     6u
#define VIRGL_OBJ_SAMPLER_STATE    7u
#define VIRGL_OBJ_SURFACE          8u

#define VIRGL_CCMD_CREATE_OBJECT        1u
#define VIRGL_CCMD_BIND_OBJECT          2u
#define VIRGL_CCMD_DESTROY_OBJECT       3u
#define VIRGL_CCMD_SET_VIEWPORT_STATE   4u
#define VIRGL_CCMD_SET_FB_STATE         5u
#define VIRGL_CCMD_SET_VERTEX_BUFFERS   6u
#define VIRGL_CCMD_CLEAR                7u
#define VIRGL_CCMD_DRAW_VBO             8u
#define VIRGL_CCMD_SET_SAMPLER_VIEWS    10u
#define VIRGL_CCMD_SET_INDEX_BUFFER     11u
#define VIRGL_CCMD_SET_CONSTANT_BUFFER  12u
#define VIRGL_CCMD_SET_SCISSOR_STATE    15u
#define VIRGL_CCMD_BLIT                 16u
#define VIRGL_CCMD_BIND_SAMPLER_STATES  18u
#define VIRGL_CCMD_BIND_SHADER          31u

#define VIRGL_CMD0(cmd, obj, len) (((uint32_t)(cmd) & 0xFFu) | (((uint32_t)(obj) & 0xFFu) << 8) | (((uint32_t)(len) & 0xFFFFu) << 16))

#define PIPE_BUFFER                0u
#define PIPE_TEXTURE_2D            2u
#define PIPE_SHADER_VERTEX         0u
#define PIPE_SHADER_FRAGMENT       1u

#define PIPE_CLEAR_DEPTH           (1u << 0)
#define PIPE_CLEAR_COLOR0          (1u << 2)

#define PIPE_BLENDFACTOR_ONE              1u
#define PIPE_BLENDFACTOR_SRC_ALPHA        3u
#define PIPE_BLENDFACTOR_DST_COLOR        5u
#define PIPE_BLENDFACTOR_ZERO             0x11u
#define PIPE_BLENDFACTOR_INV_SRC_ALPHA    0x13u

#define PIPE_TEX_WRAP_REPEAT              0u
#define PIPE_TEX_WRAP_CLAMP_TO_EDGE       2u
#define PIPE_TEX_MIPFILTER_NONE           2u
#define PIPE_TEX_FILTER_NEAREST           0u
#define PIPE_TEX_FILTER_LINEAR            1u

#define VIRGL_FORMAT_NONE                 0u
#define VIRGL_FORMAT_B8G8R8A8_UNORM       1u
#define VIRGL_FORMAT_B8G8R8X8_UNORM       2u
#define VIRGL_FORMAT_Z32_FLOAT            18u
#define VIRGL_FORMAT_R32_FLOAT            28u
#define VIRGL_FORMAT_R32G32_FLOAT         29u
#define VIRGL_FORMAT_R32G32B32_FLOAT      30u
#define VIRGL_FORMAT_R32G32B32A32_FLOAT   31u
#define VIRGL_FORMAT_R8_UNORM             64u
#define VIRGL_FORMAT_R8G8B8A8_UNORM       67u
#define VIRGL_FORMAT_R16G16B16A16_FLOAT   94u

#define VIRGL_BIND_DEPTH_STENCIL          (1u << 0)
#define VIRGL_BIND_RENDER_TARGET          (1u << 1)
#define VIRGL_BIND_SAMPLER_VIEW           (1u << 3)
#define VIRGL_BIND_VERTEX_BUFFER          (1u << 4)
#define VIRGL_BIND_INDEX_BUFFER           (1u << 5)
#define VIRGL_BIND_DISPLAY_TARGET         (1u << 7)
#define VIRGL_BIND_SCANOUT                (1u << 18)

/* =========================================================================
 * Packed Hardware & Control Structures
 * ========================================================================= */
typedef struct {
    uint32_t device_feature_select;
    uint32_t device_feature;
    uint32_t driver_feature_select;
    uint32_t driver_feature;
    uint16_t msix_config;
    uint16_t num_queues;
    uint8_t  device_status;
    uint8_t  config_generation;
    uint16_t queue_select;
    uint16_t queue_size;
    uint16_t queue_msix_vector;
    uint16_t queue_enable;
    uint16_t queue_notify_off;
    uint32_t queue_desc_lo;
    uint32_t queue_desc_hi;
    uint32_t queue_driver_lo;
    uint32_t queue_driver_hi;
    uint32_t queue_device_lo;
    uint32_t queue_device_hi;
} __attribute__((packed)) vgpu_common_cfg_t;

typedef struct {
    uint32_t events_read;
    uint32_t events_clear;
    uint32_t num_scanouts;
    uint32_t num_capsets;
} __attribute__((packed)) vgpu_device_cfg_t;

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) vgpu_vring_desc_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
} __attribute__((packed)) vgpu_vring_avail_t;

typedef struct {
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) vgpu_vring_used_elem_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    vgpu_vring_used_elem_t ring[];
} __attribute__((packed)) vgpu_vring_used_t;

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint8_t  ring_idx;
    uint8_t  pad0;
    uint16_t pad1;
} __attribute__((packed)) vgpu_ctrl_hdr_t;

typedef struct {
    uint32_t x, y, width, height;
} __attribute__((packed)) vgpu_rect_t;

typedef struct {
    uint32_t x, y, z, w, h, d;
} __attribute__((packed)) vgpu_box_t;

typedef struct {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} __attribute__((packed)) vgpu_mem_entry_t;

typedef struct {
    vgpu_rect_t r;
    uint32_t enabled;
    uint32_t flags;
} __attribute__((packed)) vgpu_display_one_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    vgpu_display_one_t pmodes[];
} __attribute__((packed)) vgpu_resp_display_info_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t capset_index;
    uint32_t padding;
} __attribute__((packed)) vgpu_get_capset_info_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t capset_id;
    uint32_t capset_max_version;
    uint32_t capset_max_size;
    uint32_t padding;
} __attribute__((packed)) vgpu_resp_capset_info_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t capset_id;
    uint32_t capset_version;
} __attribute__((packed)) vgpu_get_capset_t;

#define VGPU_VIRGL_CAPS_V1_WIRE_MIN_BYTES 304u

typedef struct {
    uint32_t  max_version;
    uint32_t *sampler_mask;
    uint32_t *render_mask;
    uint32_t *depthstencil_mask;
    uint32_t *vertexbuffer_mask;
    size_t    mask_words;
    uint32_t  bset1;
    uint32_t  glsl_level;
    uint32_t  max_texture_array_layers;
    uint32_t  max_streamout_buffers;
    uint32_t  max_dual_source_render_targets;
    uint32_t  max_render_targets;
    uint32_t  max_samples;
} vgpu_virgl_caps_v1_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t nlen;
    uint32_t context_init;
    char     debug_name[];
} __attribute__((packed)) vgpu_ctx_create_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) vgpu_ctx_res_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t format;
    uint32_t width;
    uint32_t height;
} __attribute__((packed)) vgpu_res_create_2d_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t target;
    uint32_t format;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t array_size;
    uint32_t last_level;
    uint32_t nr_samples;
    uint32_t flags;
    uint32_t padding;
} __attribute__((packed)) vgpu_res_create_3d_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t nr_entries;
    vgpu_mem_entry_t entry;
} __attribute__((packed)) vgpu_res_attach_backing1_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) vgpu_res_id_cmd_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    vgpu_rect_t r;
    uint32_t scanout_id;
    uint32_t resource_id;
} __attribute__((packed)) vgpu_set_scanout_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    vgpu_rect_t r;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) vgpu_res_flush_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    vgpu_rect_t r;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t padding;
} __attribute__((packed)) vgpu_xfer_2d_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    vgpu_box_t box;
    uint64_t offset;
    uint32_t resource_id;
    uint32_t level;
    uint32_t stride;
    uint32_t layer_stride;
} __attribute__((packed)) vgpu_xfer_3d_t;

typedef struct {
    vgpu_ctrl_hdr_t hdr;
    uint32_t size;
    uint32_t padding;
} __attribute__((packed)) vgpu_submit_3d_t;

typedef struct {
    uint32_t scanout_id;
    uint32_t x;
    uint32_t y;
    uint32_t padding;
} __attribute__((packed)) vgpu_cursor_pos_t;

typedef struct {
    vgpu_ctrl_hdr_t   hdr;
    vgpu_cursor_pos_t pos;
    uint32_t          resource_id;
    uint32_t          hot_x;
    uint32_t          hot_y;
    uint32_t          padding;
} __attribute__((packed)) vgpu_update_cursor_t;

/* =========================================================================
 * Driver Registries (Dynamic Contexts & GPU Resources)
 * ========================================================================= */
typedef struct {
    uint32_t key;
    uint32_t key2;
    uint32_t key3;
    uint32_t handle;
} vgpu_obj_entry_t;

typedef struct {
    bool     active;
    uint32_t ctx_id;
    uint32_t owner_pid;
    uint32_t next_obj_id;

    uint32_t ve_std_handle;
    uint32_t *vs_handles;
    uint32_t *fs_handles;
    uint32_t prog_handles_cap;
    vgpu_obj_entry_t *blend_entries;
    uint32_t          blend_count;
    uint32_t          blend_cap;
    vgpu_obj_entry_t *dsa_entries;
    uint32_t          dsa_count;
    uint32_t          dsa_cap;
    vgpu_obj_entry_t *rs_entries;
    uint32_t          rs_count;
    uint32_t          rs_cap;
    vgpu_obj_entry_t *samp_entries;
    uint32_t          samp_count;
    uint32_t          samp_cap;

    uint32_t dummy_tex_res;
    uint32_t dummy_tex_sview;
    uint32_t dummy_depth_cbuf_res;
    uint32_t dummy_depth_cbuf_surf;
    uint32_t dummy_depth_cbuf_w;
    uint32_t dummy_depth_cbuf_h;

    uint32_t *submit_dma;
    void     *submit_dma_raw;
    uint32_t  submit_cap_dwords;
    uint32_t  submit_dwords;

    /* Currently bound target & RS tracking inside batch */
    uint32_t  cur_color_res;
    uint32_t  cur_depth_res;
    uint32_t  cur_fb_cbuf_h;
    uint32_t  cur_fb_zbuf_h;
    uint32_t  cur_fb_w;
    uint32_t  cur_fb_h;
    bool      cur_fb_msaa;
    bool      scissor_enabled;
    bool      sc_valid;
    uint32_t  cur_sc_x0y0;
    uint32_t  cur_sc_x1y1;
    bool      vp_valid;
    uint32_t  cur_vp[6];
    uint8_t   cur_cull_mode;
    bool      cur_front_ccw;
    bool      cur_wireframe;
    float     cur_point_size;
    float     cur_line_width;
    uint32_t  cur_prog;
    uint32_t  cur_blend_h;
    uint32_t  cur_dsa_h;
    uint32_t  cur_rs_h;
    uint32_t  cur_ve_h;
    uint32_t  cur_vb_res;
    uint32_t  cur_vb_off;
    uint32_t  cur_vb_stride;
    uint32_t  cur_ib_res;
    uint32_t  cur_ib_size;
    uint32_t  cur_ib_off;
    uint32_t *bound_tex_res;
    uint8_t  *bound_tex_lin;
    uint8_t  *bound_tex_wrap;
    uint32_t  bound_tex_count;
    uint32_t  bound_tex_cap;
    bool      sview_dirty;
    bool      samp_dirty;
    uint32_t *cb_cache[2];
    uint32_t  cb_cache_len[2];
    size_t    cb_cache_cap[2];
} vgpu_ctx_t;

typedef struct {
    bool     active;
    uint32_t res_id;
    uint32_t ctx_id;
    uint32_t owner_pid;
    uint32_t kind;
    uint32_t format;
    uint32_t virgl_fmt;
    uint32_t bind;
    uint32_t width;
    uint32_t height;
    uint32_t stride_bytes;
    uint32_t byte_size;
    uint32_t nr_samples;

    void    *backing;
    void    *backing_raw;
    uint32_t backing_phys;
    bool     attached_backing;
    bool     attached_ctx;
    bool     is_internal;

    uint32_t surf_handle;
    uint32_t sview_handle;
} vgpu_res_t;

/* =========================================================================
 * Global Hardware State
 * ========================================================================= */
static spinlock_t s_gpu_lock = {0};
static void *volatile s_gpu_lock_owner_proc = NULL;
static volatile int32_t s_gpu_lock_owner_cpu = -1;
static bool     s_force_cpu_fallback = false;
static spinlock_t s_pid_override_lock = {0};
typedef struct {
    uint32_t pid;
    uint8_t  force_cpu;
} vgpu_pid_override_t;
static vgpu_pid_override_t *s_pid_overrides = NULL;
static size_t s_pid_override_count = 0u;
static size_t s_pid_override_cap   = 0u;

static void vgpu_lock(void) {
    for (;;) {
        smp_preempt_disable();
        if (spin_trylock(&s_gpu_lock)) {
            __atomic_store_n(&s_gpu_lock_owner_proc, (void *)process_get_current(), __ATOMIC_RELEASE);
            __atomic_store_n(&s_gpu_lock_owner_cpu, (int32_t)smp_get_current_cpu_id(), __ATOMIC_RELEASE);
            return;
        }
        smp_preempt_enable();
        if (arch_irq_is_enabled() && process_get_current() != NULL &&
            !smp_is_preempt_disabled() && !wm_is_locked_by_current_cpu() &&
            !putchar_is_locked() && !ipo_fs_is_locked()) {
            process_yield_kernel();
        } else {
            __asm__ volatile("pause" ::: "memory");
        }
    }
}

static bool vgpu_trylock_bounded(uint32_t max_spins) {
    for (uint32_t i = 0u; i <= max_spins; i++) {
        smp_preempt_disable();
        if (spin_trylock(&s_gpu_lock)) {
            __atomic_store_n(&s_gpu_lock_owner_proc, (void *)process_get_current(), __ATOMIC_RELEASE);
            __atomic_store_n(&s_gpu_lock_owner_cpu, (int32_t)smp_get_current_cpu_id(), __ATOMIC_RELEASE);
            return true;
        }
        smp_preempt_enable();
        __asm__ volatile("pause" ::: "memory");
    }
    return false;
}

static void vgpu_unlock(void) {
    __atomic_store_n(&s_gpu_lock_owner_cpu, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_gpu_lock_owner_proc, NULL, __ATOMIC_RELEASE);
    spin_unlock(&s_gpu_lock);
    smp_preempt_enable();
}

void virtio_gpu_force_unlock_self(void) {
    void *cur = (void *)process_get_current();
    void *owner_proc = __atomic_load_n(&s_gpu_lock_owner_proc, __ATOMIC_ACQUIRE);
    int32_t owner_cpu = __atomic_load_n(&s_gpu_lock_owner_cpu, __ATOMIC_ACQUIRE);
    bool match = cur
        ? (owner_proc == cur)
        : (owner_proc == NULL && owner_cpu == (int32_t)smp_get_current_cpu_id());
    if (match && __atomic_load_n(&s_gpu_lock.lock, __ATOMIC_ACQUIRE) != 0u) {
        vgpu_unlock();
    }
}

static bool vgpu_cur_pid_forces_cpu(void) {
    if (s_force_cpu_fallback) return true;
    process_t *cur = process_get_current();
    if (!cur || cur->pid == 0u) return false;
    ipo_reg_t f = spin_lock_irqsave(&s_pid_override_lock);
    bool forced = false;
    for (size_t i = 0u; i < s_pid_override_count; i++) {
        if (s_pid_overrides[i].pid == cur->pid) {
            forced = (s_pid_overrides[i].force_cpu != 0u);
            break;
        }
    }
    spin_unlock_irqrestore(&s_pid_override_lock, f);
    return forced;
}

static void vgpu_clear_pid_override(uint32_t pid) {
    if (pid == 0u) return;
    ipo_reg_t f = spin_lock_irqsave(&s_pid_override_lock);
    for (size_t i = 0u; i < s_pid_override_count; i++) {
        if (s_pid_overrides[i].pid == pid) {
            s_pid_overrides[i] = s_pid_overrides[--s_pid_override_count];
            break;
        }
    }
    spin_unlock_irqrestore(&s_pid_override_lock, f);
}

static bool     s_gpu_inited = false;
static bool     s_hw_detected = false;
static bool     s_virgl_ready = false;
static bool     s_primary_scanout = false;

static uint8_t  s_pci_bus = 0, s_pci_slot = 0, s_pci_func = 0;
static uint16_t s_vendor_id = 0, s_device_id = 0;
static uint32_t s_num_scanouts = 1u;
static uint32_t s_max_w = 1920u, s_max_h = 1200u;
static uint32_t s_capset_id = 0u, s_capset_ver = 0u, s_capset_max_sz = 0u;
static uint32_t s_max_samples = 0u;

static volatile vgpu_common_cfg_t *s_common = NULL;
static volatile uint8_t           *s_notify_base = NULL;
static uint32_t                    s_notify_mult = 0u;
static volatile uint8_t           *s_isr = NULL;
static volatile vgpu_device_cfg_t *s_dev_cfg = NULL;

static uint16_t                    s_qsz = 0u;
static uint16_t                    s_q_notify_off = 0u;
static volatile vgpu_vring_desc_t  *s_desc = NULL;
static volatile vgpu_vring_avail_t *s_avail = NULL;
static volatile vgpu_vring_used_t  *s_used = NULL;
static uint16_t                    s_avail_shadow = 0u;
static uint16_t                    s_used_shadow = 0u;
static uint64_t                    s_next_fence = 1u;
static uint64_t                    s_completed_fence = 0u;

typedef struct {
    bool     in_use;
    bool     retired;
    uint16_t desc_head;
    uint64_t fence_id;
    uint8_t *cmd_dma;
    void    *cmd_raw;
    size_t   cmd_cap;
    void    *free_raw;
} vgpu_inflight_t;

static vgpu_inflight_t *s_inflight = NULL;
static uint16_t         s_inflight_cap = 0u;
static uint32_t         s_scanout_attached_ctx = 0u;
static bool             s_scanout_is_3d = false;

static void    *s_ring_raw = NULL;
static uint8_t *s_ctrl_dma = NULL;
static void    *s_ctrl_dma_raw = NULL;
static size_t   s_ctrl_dma_cap = 0u;

static vgpu_ctx_t *s_ctxs = NULL;
static uint32_t    s_ctx_cap = 0u;
static uint32_t    s_next_ctx_id = 1u;

static vgpu_res_t *s_ress = NULL;
static uint32_t    s_res_cap = 0u;
static uint32_t    s_next_res_id = 1u;

/* Persistent 2D scanout resource (Tier 1/2 primary scanout) */
static uint32_t s_scanout_res_id = 0u;
static int      s_scanout_w = 0, s_scanout_h = 0;

/* Double-buffered ping-pong scanout & internal WM compositor context */
static uint32_t s_scanout_res_ids[2] = {0u, 0u};
static bool     s_scanout_slot_is_3d[2] = {false, false};
static uint32_t s_scanout_slot_ctx[2] = {0u, 0u};
static uint64_t s_scanout_slot_fence[2] = {0u, 0u};
static bool     s_scanout_slot_dirty_all[2] = {true, true};
static int      s_scanout_prev_rx[2] = {0, 0}, s_scanout_prev_ry[2] = {0, 0};
static int      s_scanout_prev_rw[2] = {0, 0}, s_scanout_prev_rh[2] = {0, 0};
static int      s_scanout_front = -1;
static int      s_scanout_back = 0;
static uint32_t s_wm_gpu_ctx_id = 0u;
static uint32_t s_wm_ui_res_id = 0u;
static int      s_wm_ui_w = 0, s_wm_ui_h = 0;

/* Dedicated hardware cursor queue (virtqueue 1) */
static spinlock_t                  s_cursorq_lock = {0};
static bool                        s_cursorq_ready = false;
static uint16_t                    s_cq_qsz = 0u;
static uint16_t                    s_cq_notify_off = 0u;
static volatile vgpu_vring_desc_t  *s_cq_desc = NULL;
static volatile vgpu_vring_avail_t *s_cq_avail = NULL;
static volatile vgpu_vring_used_t  *s_cq_used = NULL;
static uint16_t                    s_cq_avail_shadow = 0u;
static uint16_t                    s_cq_used_shadow = 0u;
static void                       *s_cq_ring_raw = NULL;
static vgpu_update_cursor_t       *s_cq_cmd_dma = NULL;
static void                       *s_cq_cmd_raw = NULL;
static uint32_t                    s_cursor_res_id = 0u;
static uint32_t                    s_cursor_hot_x = 0u, s_cursor_hot_y = 0u;
static bool                        s_cursor_visible = false;
static bool                        s_cursor_image_dirty = false;

/* Stats */
static uint64_t s_stat_draws = 0u;
static uint64_t s_stat_blits = 0u;
static uint64_t s_stat_submits = 0u;
static uint64_t s_stat_cpu_fallbacks = 0u;
static uint64_t s_stat_readbacks = 0u;
static uint64_t s_stat_xfers_2d = 0u;
static uint64_t s_stat_flushes = 0u;
static uint64_t s_stat_cursor_moves = 0u;
static uint64_t s_stat_inflight_peak = 0u;
static uint64_t s_stat_timeouts = 0u;
static uint64_t s_stat_oom_fallbacks = 0u;

/* =========================================================================
 * Helpers: Barriers, Aligned DMA Allocation, Format Maps
 * ========================================================================= */
static inline void vgpu_mb(void) {
    __sync_synchronize();
}

static inline uint32_t vgpu_f2u(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

/* Allocate 4096-aligned buffer from identity-mapped kernel heap (<0x08000000),
 * ensuring phys == virt across BOTH kernel CR3 and every user process CR3. */
static void *vgpu_dma_alloc(size_t size, void **out_raw) {
    if (size == 0u || size > SIZE_MAX - 4096u) return NULL;
    size_t total = size + 4096u;
    void *raw = kmalloc(total);
    if (!raw) return NULL;
    uintptr_t p = ((uintptr_t)raw + 4095u) & ~(uintptr_t)4095u;
    memset((void *)p, 0, size);
    if (out_raw) *out_raw = raw;
    return (void *)p;
}

static uint32_t vgpu_format_to_virgl(uint32_t fmt) {
    switch (fmt) {
        case IPO_GPU_FMT_BGRA8:   return VIRGL_FORMAT_B8G8R8A8_UNORM;
        case IPO_GPU_FMT_BGRX8:   return VIRGL_FORMAT_B8G8R8X8_UNORM;
        case IPO_GPU_FMT_RGBA8:   return VIRGL_FORMAT_R8G8B8A8_UNORM;
        case IPO_GPU_FMT_RGBA16F: return VIRGL_FORMAT_R16G16B16A16_FLOAT;
        case IPO_GPU_FMT_RGBA32F: return VIRGL_FORMAT_R32G32B32A32_FLOAT;
        case IPO_GPU_FMT_Z32F:    return VIRGL_FORMAT_Z32_FLOAT;
        case IPO_GPU_FMT_R32F:    return VIRGL_FORMAT_R32_FLOAT;
        case IPO_GPU_FMT_RAW:     return VIRGL_FORMAT_R8_UNORM;
        default:                  return VIRGL_FORMAT_NONE;
    }
}

static uint32_t vgpu_format_bpp_bytes(uint32_t fmt) {
    switch (fmt) {
        case IPO_GPU_FMT_BGRA8:
        case IPO_GPU_FMT_BGRX8:
        case IPO_GPU_FMT_RGBA8:
        case IPO_GPU_FMT_Z32F:
        case IPO_GPU_FMT_R32F:    return 4u;
        case IPO_GPU_FMT_RGBA16F: return 8u;
        case IPO_GPU_FMT_RGBA32F: return 16u;
        case IPO_GPU_FMT_RAW:     return 1u;
        default:                  return 4u;
    }
}

static bool vgpu_ensure_ctrl_dma(size_t cmd_need, size_t resp_need) {
    if (cmd_need > SIZE_MAX - resp_need) return false;
    size_t total_need = cmd_need + resp_need;
    if (total_need < 4096u) total_need = 4096u;
    if (s_ctrl_dma && total_need <= s_ctrl_dma_cap) return true;
    size_t new_cap = s_ctrl_dma_cap ? s_ctrl_dma_cap : 4096u;
    while (new_cap < total_need) {
        if (new_cap > SIZE_MAX / 2u) { new_cap = total_need; break; }
        new_cap *= 2u;
    }
    void *raw = NULL;
    uint8_t *buf = (uint8_t *)vgpu_dma_alloc(new_cap, &raw);
    if (!buf) return false;
    if (s_ctrl_dma_raw) kfree(s_ctrl_dma_raw);
    s_ctrl_dma = buf;
    s_ctrl_dma_raw = raw;
    s_ctrl_dma_cap = new_cap;
    return true;
}

/* =========================================================================
 * Multi-slot Virtqueue Control Submission (Async & Sync)
 * ========================================================================= */
static void vgpu_ctrl_poll_completions(void) {
    if (!s_used || !s_inflight || s_qsz == 0u) return;
    vgpu_mb();
    while (s_used_shadow != s_used->idx) {
        uint16_t uidx = (uint16_t)(s_used_shadow % s_qsz);
        uint32_t dhead = s_used->ring[uidx].id;
        s_used_shadow++;
        for (uint16_t si = 0u; si < s_inflight_cap; si++) {
            vgpu_inflight_t *sl = &s_inflight[si];
            if ((sl->in_use || sl->retired) && sl->desc_head == (uint16_t)dhead) {
                if (sl->fence_id > s_completed_fence) {
                    s_completed_fence = sl->fence_id;
                }
                if (sl->free_raw) {
                    kfree(sl->free_raw);
                    sl->free_raw = NULL;
                }
                sl->in_use = false;
                sl->retired = false;
                break;
            }
        }
    }
    if (s_isr) (void)*s_isr;
}

static bool vgpu_ensure_slot_dma(vgpu_inflight_t *sl, size_t cmd_need, size_t resp_need) {
    if (cmd_need > SIZE_MAX - resp_need) return false;
    size_t total_need = cmd_need + resp_need;
    if (total_need < 4096u) total_need = 4096u;
    if (sl->cmd_dma && total_need <= sl->cmd_cap) return true;
    size_t new_cap = sl->cmd_cap ? sl->cmd_cap : 4096u;
    while (new_cap < total_need) {
        if (new_cap > SIZE_MAX / 2u) { new_cap = total_need; break; }
        new_cap *= 2u;
    }
    void *raw = NULL;
    uint8_t *buf = (uint8_t *)vgpu_dma_alloc(new_cap, &raw);
    if (!buf) return false;
    if (sl->cmd_raw) kfree(sl->cmd_raw);
    sl->cmd_dma = buf;
    sl->cmd_raw = raw;
    sl->cmd_cap = new_cap;
    return true;
}

static int vgpu_ctrl_wait_slot(vgpu_inflight_t *sl, const void *cmd,
                               void *resp, uint32_t resp_len, uint32_t copy_cmd_len) {
    uint32_t start_ms = timer_millis();
    uint32_t spin = 0u;
    while (sl->in_use) {
        vgpu_ctrl_poll_completions();
        if (!sl->in_use) break;
        __asm__ volatile("pause" ::: "memory");
        spin++;
        if ((spin & 0x3FFu) == 0u) {
            if ((uint32_t)(timer_millis() - start_ms) > 3000u || spin > 80000000u) {
                /* Retire slot instead of overwriting an in-flight descriptor chain */
                sl->retired = true;
                sl->in_use = false;
                s_stat_timeouts++;
                serial_printf("[gpu] VirtIO controlq timeout (cmd=0x%x)\n",
                              ((const vgpu_ctrl_hdr_t *)cmd)->type);
                return -1;
            }
        }
    }
    if (resp && resp_len > 0u) {
        const uint8_t *resp_dma = sl->cmd_dma + copy_cmd_len;
        memcpy(resp, resp_dma, resp_len);
        const vgpu_ctrl_hdr_t *rh = (const vgpu_ctrl_hdr_t *)resp;
        if (rh->type < VGPU_RESP_OK_NODATA || rh->type >= 0x1200u) {
            serial_printf("[gpu] cmd 0x%x returned error 0x%x\n",
                          ((const vgpu_ctrl_hdr_t *)cmd)->type, rh->type);
            return -1;
        }
    }
    return 0;
}

static void vgpu_ctrl_drain_all(void) {
    if (!s_inflight) return;
    uint32_t start_ms = timer_millis();
    uint32_t spin = 0u;
    for (;;) {
        vgpu_ctrl_poll_completions();
        bool any = false;
        for (uint16_t si = 0u; si < s_inflight_cap; si++) {
            if (s_inflight[si].in_use) { any = true; break; }
        }
        if (!any) return;
        __asm__ volatile("pause" ::: "memory");
        spin++;
        if ((spin & 0x3FFu) == 0u) {
            if ((uint32_t)(timer_millis() - start_ms) > 3000u || spin > 80000000u) {
                for (uint16_t si = 0u; si < s_inflight_cap; si++) {
                    if (s_inflight[si].in_use) {
                        s_inflight[si].retired = true;
                        s_inflight[si].in_use = false;
                    }
                }
                return;
            }
        }
    }
}

static bool     s_ctrl_defer_notify = false;

static inline void vgpu_ctrl_kick(void) {
    if (!s_avail || !s_notify_base) return;
    vgpu_mb();
    s_avail->idx = s_avail_shadow;
    vgpu_mb();
    volatile uint16_t *notify = (volatile uint16_t *)(s_notify_base + (uint32_t)s_q_notify_off * s_notify_mult);
    *notify = 0u;
    vgpu_mb();
}

static int vgpu_ctrl_submit_ex(const void *cmd, uint32_t cmd_len,
                               const void *extra, uint32_t extra_len,
                               void *resp, uint32_t resp_len,
                               bool sync, void *defer_free_raw) {
    if (!s_hw_detected || !s_desc || !s_avail || !s_used || !s_inflight ||
        !cmd || cmd_len == 0u || resp_len < sizeof(vgpu_ctrl_hdr_t)) {
        if (defer_free_raw) kfree(defer_free_raw);
        return -1;
    }

    vgpu_ctrl_poll_completions();
    vgpu_inflight_t *sl = NULL;
    uint32_t start_ms = timer_millis();
    uint32_t spin = 0u;
    while (!sl) {
        for (uint16_t si = 0u; si < s_inflight_cap; si++) {
            if (!s_inflight[si].in_use && !s_inflight[si].retired) {
                sl = &s_inflight[si];
                break;
            }
        }
        if (sl) break;
        if (s_ctrl_defer_notify) {
            vgpu_ctrl_kick();
        }
        vgpu_ctrl_poll_completions();
        __asm__ volatile("pause" ::: "memory");
        spin++;
        if ((spin & 0x3FFu) == 0u) {
            if ((uint32_t)(timer_millis() - start_ms) > 3000u || spin > 80000000u) {
                if (defer_free_raw) kfree(defer_free_raw);
                s_stat_timeouts++;
                /* Attempt to reclaim any completed descriptors that arrived late */
                vgpu_ctrl_poll_completions();
                serial_printf("[gpu] VirtIO controlq slots exhausted\n");
                return -1;
            }
        }
    }

    size_t copy_cmd_len = (size_t)cmd_len;
    size_t copy_resp_len = (size_t)resp_len;
    if (!vgpu_ensure_slot_dma(sl, copy_cmd_len, copy_resp_len)) {
        if (defer_free_raw) kfree(defer_free_raw);
        return -1;
    }

    uint8_t *cmd_dma = sl->cmd_dma;
    uint8_t *resp_dma = sl->cmd_dma + copy_cmd_len;
    memcpy(cmd_dma, cmd, copy_cmd_len);
    memset(resp_dma, 0, copy_resp_len);

    uint16_t d0 = sl->desc_head;
    uint16_t d1 = (uint16_t)(d0 + 1u);
    uint16_t d_last = (extra && extra_len > 0u) ? (uint16_t)(d0 + 2u) : d1;

    s_desc[d0].addr  = (uint64_t)(uintptr_t)cmd_dma;
    s_desc[d0].len   = cmd_len;
    s_desc[d0].flags = VRING_DESC_F_NEXT;
    s_desc[d0].next  = d1;

    if (extra && extra_len > 0u) {
        s_desc[d1].addr  = (uint64_t)(uintptr_t)extra;
        s_desc[d1].len   = extra_len;
        s_desc[d1].flags = VRING_DESC_F_NEXT;
        s_desc[d1].next  = d_last;
    }

    s_desc[d_last].addr  = (uint64_t)(uintptr_t)resp_dma;
    s_desc[d_last].len   = resp_len;
    s_desc[d_last].flags = VRING_DESC_F_WRITE;
    s_desc[d_last].next  = 0u;

    sl->fence_id = ((const vgpu_ctrl_hdr_t *)cmd)->fence_id;
    sl->free_raw = defer_free_raw;
    sl->in_use   = true;

    uint64_t live_cnt = 0u;
    for (uint16_t si = 0u; si < s_inflight_cap; si++) {
        if (s_inflight[si].in_use || s_inflight[si].retired) live_cnt++;
    }
    if (live_cnt > s_stat_inflight_peak) s_stat_inflight_peak = live_cnt;

    uint16_t slot = s_avail_shadow % s_qsz;
    s_avail->ring[slot] = d0;
    s_avail_shadow++;
    if (!s_ctrl_defer_notify || sync) {
        vgpu_ctrl_kick();
    }

    if (!sync) {
        return 0;
    }
    return vgpu_ctrl_wait_slot(sl, cmd, resp, resp_len, (uint32_t)copy_cmd_len);
}

static int vgpu_ctrl_exec(const void *cmd, uint32_t cmd_len,
                          const void *extra, uint32_t extra_len,
                          void *resp, uint32_t resp_len) {
    return vgpu_ctrl_submit_ex(cmd, cmd_len, extra, extra_len, resp, resp_len, true, NULL);
}

static int vgpu_ctrl_nodata_async(void *cmd_hdr_struct, uint32_t cmd_len, uint32_t type, uint32_t ctx_id) {
    vgpu_ctrl_hdr_t *h = (vgpu_ctrl_hdr_t *)cmd_hdr_struct;
    h->type     = type;
    h->flags    = 0u;
    h->fence_id = 0u;
    h->ctx_id   = ctx_id;
    h->ring_idx = 0u;
    h->pad0     = 0u;
    h->pad1     = 0u;
    return vgpu_ctrl_submit_ex(cmd_hdr_struct, cmd_len, NULL, 0u, NULL, sizeof(vgpu_ctrl_hdr_t), false, NULL);
}

static int vgpu_ctrl_nodata(void *cmd_hdr_struct, uint32_t cmd_len, uint32_t type, uint32_t ctx_id, bool fenced) {
    vgpu_ctrl_hdr_t *h = (vgpu_ctrl_hdr_t *)cmd_hdr_struct;
    h->type     = type;
    h->flags    = fenced ? VGPU_FLAG_FENCE : 0u;
    h->fence_id = fenced ? (s_next_fence++) : 0u;
    h->ctx_id   = ctx_id;
    h->ring_idx = 0u;
    h->pad0     = 0u;
    h->pad1     = 0u;
    vgpu_ctrl_hdr_t resp;
    return vgpu_ctrl_exec(cmd_hdr_struct, cmd_len, NULL, 0u, &resp, sizeof(resp));
}

/* =========================================================================
 * PCI Discovery & Device Initialization
 * ========================================================================= */
static inline uint64_t vgpu_v2p(const void *va) {
    if (!va) return 0ULL;
    return (uint64_t)address_space_virt_to_phys((ipo_vaddr_t)(uintptr_t)va, false);
}

static bool vgpu_map_cap(const pci_device_t *pdev, uint8_t cap_off,
                         volatile void **out_va, uint32_t *out_len) {
    if (cap_off > 0xECu) return false;
    uint8_t bar_idx = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 4u));
    if (bar_idx >= pdev->bar_count) return false;
    if (pci_bar_is_io(pdev, bar_idx)) return false;
    uint64_t bar_addr = pci_get_bar_addr(pdev, bar_idx);
    uint64_t bar_sz   = pci_get_bar_size(pdev, bar_idx);
    if (bar_addr == 0ULL) return false;
    uint32_t cap_offset = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 8u));
    uint32_t cap_len    = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 12u));
    if (bar_addr > UINT64_MAX - (uint64_t)cap_offset) return false;
    if (bar_sz > 0ULL && ((uint64_t)cap_offset >= bar_sz || (uint64_t)cap_len > bar_sz - (uint64_t)cap_offset)) {
        return false;
    }
    uint64_t phys = bar_addr + (uint64_t)cap_offset;
    if (phys < 0x100000ULL) return false;
    size_t map_len = (cap_len > 0u) ? (size_t)cap_len : 4096u;
    void *va = pci_map_bar(phys, map_len);
    if (!va) return false;
    *out_va = (volatile void *)va;
    if (out_len) *out_len = cap_len;
    return true;
}

static bool vgpu_probe_pci_device(void) {
    uint32_t count = pci_get_count();
    for (uint32_t i = 0; i < count; i++) {
        const pci_device_t *pdev = pci_get_device(i);
        if (!pdev) continue;
        if (pdev->vendor_id != VIRTIO_PCI_VENDOR_ID || pdev->device_id != VIRTIO_PCI_DEV_GPU) {
            continue;
        }
        uint16_t status = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x06u);
        if ((status & 0x0010u) == 0u) continue;

        /* Enable Memory Space (bit 1) + Bus Master (bit 2) */
        uint16_t cmd = pci_read_word(pdev->bus, pdev->slot, pdev->func, 0x04u);
        pci_write_word(pdev->bus, pdev->slot, pdev->func, 0x04u, (uint16_t)(cmd | 0x0007u));
        pci_enable_bus_mastering(pdev);

        volatile void *common_va = NULL, *notify_va = NULL, *isr_va = NULL, *dev_va = NULL;
        uint32_t notify_mult = 0u;
        uint8_t *visited_caps = NULL;
        size_t visited_cnt = 0u;
        size_t visited_cap = 0u;
        uint8_t cap_off = (uint8_t)(pci_read_byte(pdev->bus, pdev->slot, pdev->func, 0x34u) & 0xFCu);
        while (cap_off >= 0x40u && cap_off <= 0xECu) {
            bool seen = false;
            for (size_t vi = 0u; vi < visited_cnt; vi++) {
                if (visited_caps[vi] == cap_off) { seen = true; break; }
            }
            if (seen) break;
            if (!kgrow_array((void **)&visited_caps, &visited_cap, visited_cnt + 1u, sizeof(uint8_t), 8u)) break;
            visited_caps[visited_cnt++] = cap_off;

            uint8_t cap_id   = pci_read_byte(pdev->bus, pdev->slot, pdev->func, cap_off);
            uint8_t cap_len  = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 2u));
            uint8_t cap_next = (uint8_t)(pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 1u)) & 0xFCu);
            if (cap_id == 0x09u && cap_len >= 16u) {
                uint8_t cfg_type = pci_read_byte(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 3u));
                if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG && !common_va) {
                    vgpu_map_cap(pdev, cap_off, &common_va, NULL);
                } else if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && !notify_va && cap_len >= 20u) {
                    if (vgpu_map_cap(pdev, cap_off, &notify_va, NULL)) {
                        notify_mult = pci_read_dword(pdev->bus, pdev->slot, pdev->func, (uint8_t)(cap_off + 16u));
                    }
                } else if (cfg_type == VIRTIO_PCI_CAP_ISR_CFG && !isr_va) {
                    vgpu_map_cap(pdev, cap_off, &isr_va, NULL);
                } else if (cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG && !dev_va) {
                    vgpu_map_cap(pdev, cap_off, &dev_va, NULL);
                }
            }
            cap_off = cap_next;
        }
        if (visited_caps) kfree(visited_caps);
        if (!common_va || !notify_va || !dev_va) continue;

        s_common      = (volatile vgpu_common_cfg_t *)common_va;
        s_notify_base = (volatile uint8_t *)notify_va;
        s_notify_mult = notify_mult;
        s_isr         = (volatile uint8_t *)isr_va;
        s_dev_cfg     = (volatile vgpu_device_cfg_t *)dev_va;
        s_pci_bus     = pdev->bus;
        s_pci_slot    = pdev->slot;
        s_pci_func    = pdev->func;
        s_vendor_id   = pdev->vendor_id;
        s_device_id   = pdev->device_id;
        s_primary_scanout = (pdev->class_code == 0x03u && pdev->subclass == 0x00u);
        return true;
    }
    return false;
}

static uint32_t vgpu_res_create_unlocked(uint32_t ctx_id, uint32_t owner_pid,
                                         const ipo_gpu_res_desc_t *desc);
static uint32_t vgpu_ctx_create_unlocked(uint32_t owner_pid, const char *debug_name);

static void vgpu_init_cursorq_unlocked(void) {
    if (!s_common || (!s_primary_scanout && vbe_bga_is_available()) || s_common->num_queues < 2u) return;
    s_common->queue_select = 1u;
    vgpu_mb();
    uint16_t qsz = s_common->queue_size;
    if (qsz == 0u || qsz < 4u || (qsz & (qsz - 1u)) != 0u) {
        s_common->queue_select = 0u;
        return;
    }
    s_common->queue_size = qsz;
    vgpu_mb();
    qsz = s_common->queue_size;
    if (qsz == 0u) {
        s_common->queue_select = 0u;
        return;
    }

    size_t desc_bytes  = (size_t)qsz * sizeof(vgpu_vring_desc_t);
    size_t avail_bytes = sizeof(uint16_t) * (3u + (size_t)qsz);
    size_t avail_off   = desc_bytes;
    size_t used_off    = (avail_off + avail_bytes + 4095u) & ~(size_t)4095u;
    size_t used_bytes  = sizeof(uint16_t) * 3u + (size_t)qsz * sizeof(vgpu_vring_used_elem_t);
    size_t ring_bytes  = used_off + used_bytes;
    uint8_t *ring_mem  = (uint8_t *)vgpu_dma_alloc(ring_bytes, &s_cq_ring_raw);
    size_t cmd_bytes = (size_t)qsz * sizeof(vgpu_update_cursor_t);
    if (cmd_bytes < 4096u) cmd_bytes = 4096u;
    vgpu_update_cursor_t *cmd_dma = (vgpu_update_cursor_t *)vgpu_dma_alloc(cmd_bytes, &s_cq_cmd_raw);
    if (!ring_mem || !cmd_dma) {
        if (s_cq_ring_raw) { kfree(s_cq_ring_raw); s_cq_ring_raw = NULL; }
        if (s_cq_cmd_raw)  { kfree(s_cq_cmd_raw);  s_cq_cmd_raw = NULL; }
        s_common->queue_select = 0u;
        return;
    }
    s_cq_qsz = qsz;
    s_cq_notify_off = s_common->queue_notify_off;
    s_cq_desc  = (volatile vgpu_vring_desc_t *)(ring_mem + 0u);
    s_cq_avail = (volatile vgpu_vring_avail_t *)(ring_mem + avail_off);
    s_cq_used  = (volatile vgpu_vring_used_t *)(ring_mem + used_off);
    s_cq_avail->flags = VRING_AVAIL_F_NO_INT;
    s_cq_avail_shadow = 0u;
    s_cq_used_shadow  = 0u;
    s_cq_cmd_dma = cmd_dma;

    uint64_t crpa = vgpu_v2p(ring_mem);
    uint64_t capa = vgpu_v2p(ring_mem + avail_off);
    uint64_t cupa = vgpu_v2p(ring_mem + used_off);
    if (crpa == 0ULL || capa == 0ULL || cupa == 0ULL) {
        if (s_cq_ring_raw) { kfree(s_cq_ring_raw); s_cq_ring_raw = NULL; }
        if (s_cq_cmd_raw)  { kfree(s_cq_cmd_raw);  s_cq_cmd_raw = NULL; }
        s_common->queue_select = 0u;
        return;
    }
    s_common->queue_msix_vector = 0xFFFFu;
    s_common->queue_desc_lo     = (uint32_t)(crpa & 0xFFFFFFFFULL);
    s_common->queue_desc_hi     = (uint32_t)(crpa >> 32);
    s_common->queue_driver_lo   = (uint32_t)(capa & 0xFFFFFFFFULL);
    s_common->queue_driver_hi   = (uint32_t)(capa >> 32);
    s_common->queue_device_lo   = (uint32_t)(cupa & 0xFFFFFFFFULL);
    s_common->queue_device_hi   = (uint32_t)(cupa >> 32);
    vgpu_mb();
    s_common->queue_enable = 1u;
    vgpu_mb();
    s_common->queue_select = 0u;
    vgpu_mb();
    s_cursorq_ready = true;
}

static bool vgpu_ensure_cursor_res_unlocked(void) {
    if (!s_cursorq_ready) return false;
    if (s_cursor_res_id != 0u) return true;
    ipo_gpu_res_desc_t cd;
    memset(&cd, 0, sizeof(cd));
    cd.struct_size  = sizeof(cd);
    cd.kind         = IPO_GPU_RES_TEX_2D;
    cd.format       = IPO_GPU_FMT_BGRA8;
    cd.flags        = 0u;
    cd.width        = 64u;
    cd.height       = 64u;
    cd.stride_bytes = 64u * 4u;
    uint32_t rid = vgpu_res_create_unlocked(0u, 0u, &cd);
    if (!rid) return false;
    for (uint32_t i = 0u; i < s_res_cap; i++) {
        if (s_ress[i].active && s_ress[i].res_id == rid) {
            s_ress[i].is_internal = true;
            break;
        }
    }
    s_cursor_res_id = rid;
    return true;
}

bool virtio_gpu_init(void) {
    if (s_gpu_inited) return s_hw_detected;
    s_gpu_inited = true;

    if (!vgpu_probe_pci_device()) {
        printf("[gpu] No VirtIO-GPU PCI device detected -> CPU rendering fallback active\n");
        return false;
    }

    if (s_common->device_status != 0u) {
        s_common->device_status = 0u;
        vgpu_mb();
        uint32_t rst_t0 = timer_millis();
        while (s_common->device_status != 0u && (uint32_t)(timer_millis() - rst_t0) < 500u) {
            __asm__ volatile("pause" ::: "memory");
        }
        if (s_common->device_status != 0u) return false;
    }
    s_common->device_status = VIRTIO_STATUS_ACK;
    vgpu_mb();
    s_common->device_status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER;
    vgpu_mb();

    s_common->device_feature_select = 0u;
    vgpu_mb();
    uint32_t feat_lo = s_common->device_feature;
    s_common->device_feature_select = 1u;
    vgpu_mb();
    uint32_t feat_hi = s_common->device_feature;

    uint32_t want_lo = (feat_lo & VIRTIO_GPU_F_VIRGL);
    if ((feat_hi & 1u) == 0u) {
        s_common->device_status = 0u;
        return false;
    }
    uint32_t want_hi = 1u; /* VIRTIO_F_VERSION_1 */
    s_common->driver_feature_select = 0u;
    s_common->driver_feature = want_lo;
    s_common->driver_feature_select = 1u;
    s_common->driver_feature = want_hi;
    vgpu_mb();

    s_common->device_status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK;
    vgpu_mb();
    if ((s_common->device_status & VIRTIO_STATUS_FEATURES_OK) == 0u) {
        printf("[gpu] VirtIO feature negotiation failed -> CPU fallback\n");
        s_common->device_status = 0u;
        return false;
    }

    /* Setup controlq (queue 0) using device-reported queue_size without artificial truncation */
    s_common->queue_select = 0u;
    vgpu_mb();
    uint16_t qsz = s_common->queue_size;
    if (qsz < 4u || (qsz & (qsz - 1u)) != 0u) {
        s_common->device_status = 0u;
        return false;
    }
    s_qsz = qsz;
    s_q_notify_off = s_common->queue_notify_off;

    size_t desc_bytes  = (size_t)qsz * sizeof(vgpu_vring_desc_t);
    size_t avail_bytes = sizeof(uint16_t) * (3u + (size_t)qsz);
    size_t avail_off   = desc_bytes;
    size_t used_off    = (avail_off + avail_bytes + 4095u) & ~(size_t)4095u;
    size_t used_bytes  = sizeof(uint16_t) * 3u + (size_t)qsz * sizeof(vgpu_vring_used_elem_t);
    size_t ring_bytes  = used_off + used_bytes;

    uint8_t *ring_mem = (uint8_t *)vgpu_dma_alloc(ring_bytes, &s_ring_raw);
    if (!vgpu_ensure_ctrl_dma(3072u, 1024u)) {
        if (s_ring_raw) { kfree(s_ring_raw); s_ring_raw = NULL; }
        printf("[gpu] DMA buffer allocation failed -> CPU fallback\n");
        s_common->device_status = 0u;
        return false;
    }
    if (!ring_mem || !s_ctrl_dma) {
        if (s_ring_raw) { kfree(s_ring_raw); s_ring_raw = NULL; }
        if (s_ctrl_dma_raw) { kfree(s_ctrl_dma_raw); s_ctrl_dma_raw = NULL; s_ctrl_dma = NULL; s_ctrl_dma_cap = 0u; }
        printf("[gpu] DMA buffer allocation failed -> CPU fallback\n");
        s_common->device_status = 0u;
        return false;
    }

    s_desc  = (volatile vgpu_vring_desc_t *)(ring_mem + 0u);
    s_avail = (volatile vgpu_vring_avail_t *)(ring_mem + avail_off);
    s_used  = (volatile vgpu_vring_used_t *)(ring_mem + used_off);
    s_avail->flags = VRING_AVAIL_F_NO_INT;
    s_avail_shadow = 0u;
    s_used_shadow  = 0u;
    s_completed_fence = 0u;

    /* Build per-slot async descriptor pool sized to hardware controlq depth (qsz / 3) */
    uint16_t max_slots = (uint16_t)(qsz / 3u);
    if (max_slots == 0u) max_slots = 1u;
    s_inflight = (vgpu_inflight_t *)kmalloc((size_t)max_slots * sizeof(vgpu_inflight_t));
    if (!s_inflight) {
        kfree(s_ring_raw); s_ring_raw = NULL;
        kfree(s_ctrl_dma_raw); s_ctrl_dma_raw = NULL; s_ctrl_dma = NULL; s_ctrl_dma_cap = 0u;
        s_common->device_status = 0u;
        return false;
    }
    memset(s_inflight, 0, (size_t)max_slots * sizeof(vgpu_inflight_t));
    s_inflight_cap = max_slots;
    for (uint16_t si = 0u; si < max_slots; si++) {
        s_inflight[si].desc_head = (uint16_t)(si * 3u);
    }

    uint64_t rpa = vgpu_v2p(ring_mem);
    uint64_t apa = vgpu_v2p(ring_mem + avail_off);
    uint64_t upa = vgpu_v2p(ring_mem + used_off);
    if (rpa == 0ULL || apa == 0ULL || upa == 0ULL) {
        kfree(s_ring_raw); s_ring_raw = NULL;
        kfree(s_inflight); s_inflight = NULL; s_inflight_cap = 0u;
        s_common->device_status = 0u;
        return false;
    }
    s_common->queue_msix_vector = 0xFFFFu;
    s_common->queue_desc_lo     = (uint32_t)(rpa & 0xFFFFFFFFULL);
    s_common->queue_desc_hi     = (uint32_t)(rpa >> 32);
    s_common->queue_driver_lo   = (uint32_t)(apa & 0xFFFFFFFFULL);
    s_common->queue_driver_hi   = (uint32_t)(apa >> 32);
    s_common->queue_device_lo   = (uint32_t)(upa & 0xFFFFFFFFULL);
    s_common->queue_device_hi   = (uint32_t)(upa >> 32);
    vgpu_mb();
    s_common->queue_enable = 1u;
    vgpu_mb();

    vgpu_init_cursorq_unlocked();

    s_common->device_status = VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER |
                              VIRTIO_STATUS_FEATURES_OK | VIRTIO_STATUS_DRIVER_OK;
    vgpu_mb();

    s_hw_detected = true;
    s_virgl_ready = ((want_lo & VIRTIO_GPU_F_VIRGL) != 0u);
    s_num_scanouts = s_dev_cfg->num_scanouts ? s_dev_cfg->num_scanouts : 1u;
    uint32_t num_capsets = s_dev_cfg->num_capsets;

    /* Query display geometry (dynamically sized for s_num_scanouts scanout descriptors) */
    if (s_num_scanouts > (UINT32_MAX - (uint32_t)sizeof(vgpu_ctrl_hdr_t)) / (uint32_t)sizeof(vgpu_display_one_t)) {
        if (s_ring_raw) { kfree(s_ring_raw); s_ring_raw = NULL; }
        if (s_ctrl_dma_raw) { kfree(s_ctrl_dma_raw); s_ctrl_dma_raw = NULL; s_ctrl_dma = NULL; s_ctrl_dma_cap = 0u; }
        if (s_inflight) {
            for (uint16_t si = 0u; si < s_inflight_cap; si++) if (s_inflight[si].cmd_raw) kfree(s_inflight[si].cmd_raw);
            kfree(s_inflight); s_inflight = NULL; s_inflight_cap = 0u;
        }
        s_hw_detected = false;
        s_virgl_ready = false;
        s_common->device_status = 0u;
        return false;
    }
    uint32_t dresp_len = (uint32_t)sizeof(vgpu_ctrl_hdr_t) + s_num_scanouts * (uint32_t)sizeof(vgpu_display_one_t);
    vgpu_resp_display_info_t *dresp = (vgpu_resp_display_info_t *)kmalloc(dresp_len);
    if (!dresp) {
        if (s_ring_raw) { kfree(s_ring_raw); s_ring_raw = NULL; }
        if (s_ctrl_dma_raw) { kfree(s_ctrl_dma_raw); s_ctrl_dma_raw = NULL; s_ctrl_dma = NULL; s_ctrl_dma_cap = 0u; }
        if (s_inflight) {
            for (uint16_t si = 0u; si < s_inflight_cap; si++) if (s_inflight[si].cmd_raw) kfree(s_inflight[si].cmd_raw);
            kfree(s_inflight); s_inflight = NULL; s_inflight_cap = 0u;
        }
        s_hw_detected = false;
        s_virgl_ready = false;
        s_common->device_status = 0u;
        return false;
    }
    memset(dresp, 0, dresp_len);

    vgpu_ctrl_hdr_t dcmd;
    memset(&dcmd, 0, sizeof(dcmd));
    dcmd.type = VGPU_CMD_GET_DISPLAY_INFO;
    if (vgpu_ctrl_exec(&dcmd, sizeof(dcmd), NULL, 0u, dresp, dresp_len) != 0) {
        kfree(dresp);
        if (s_ring_raw) { kfree(s_ring_raw); s_ring_raw = NULL; }
        if (s_ctrl_dma_raw) { kfree(s_ctrl_dma_raw); s_ctrl_dma_raw = NULL; s_ctrl_dma = NULL; s_ctrl_dma_cap = 0u; }
        if (s_inflight) {
            for (uint16_t si = 0u; si < s_inflight_cap; si++) if (s_inflight[si].cmd_raw) kfree(s_inflight[si].cmd_raw);
            kfree(s_inflight); s_inflight = NULL; s_inflight_cap = 0u;
        }
        printf("[gpu] VirtIO-GPU device unresponsive -> CPU rendering fallback active\n");
        s_hw_detected = false;
        s_virgl_ready = false;
        s_common->device_status = 0u;
        return false;
    }
    bool any_scanout_enabled = false;
    for (uint32_t si = 0u; si < s_num_scanouts; si++) {
        if (dresp->pmodes[si].enabled) {
            any_scanout_enabled = true;
            if (dresp->pmodes[si].r.width > 0u && dresp->pmodes[si].r.height > 0u) {
                s_max_w = dresp->pmodes[si].r.width;
                s_max_h = dresp->pmodes[si].r.height;
                break;
            }
        }
    }
    kfree(dresp);

    /* Probe VirGL capset if 3D is supported */
    if (s_virgl_ready && num_capsets > 0u) {
        for (uint32_t ci = 0u; ci < num_capsets; ci++) {
            vgpu_get_capset_info_t gc;
            vgpu_resp_capset_info_t gresp;
            memset(&gc, 0, sizeof(gc));
            gc.hdr.type = VGPU_CMD_GET_CAPSET_INFO;
            gc.capset_index = ci;
            if (vgpu_ctrl_exec(&gc, sizeof(gc), NULL, 0u, &gresp, sizeof(gresp)) == 0) {
                if (gresp.capset_id == VGPU_CAPSET_VIRGL || gresp.capset_id == VGPU_CAPSET_VIRGL2) {
                    s_capset_id     = gresp.capset_id;
                    s_capset_ver    = gresp.capset_max_version;
                    s_capset_max_sz = gresp.capset_max_size;
                    if (gresp.capset_id == VGPU_CAPSET_VIRGL2) break;
                }
            }
        }
        if (s_capset_id == 0u) {
            s_virgl_ready = false;
        } else if (s_capset_max_sz >= VGPU_VIRGL_CAPS_V1_WIRE_MIN_BYTES &&
                   s_capset_max_sz <= UINT32_MAX - (uint32_t)sizeof(vgpu_ctrl_hdr_t) - 4096u) {
            uint32_t resp_len = (uint32_t)sizeof(vgpu_ctrl_hdr_t) + s_capset_max_sz;
            void *cap_raw = NULL;
            uint8_t *cap_resp = (uint8_t *)vgpu_dma_alloc((size_t)((resp_len + 4095u) & ~4095u), &cap_raw);
            if (cap_resp) {
                vgpu_get_capset_t gcs;
                memset(&gcs, 0, sizeof(gcs));
                gcs.hdr.type = VGPU_CMD_GET_CAPSET;
                gcs.hdr.pad0 = 0u;
                gcs.hdr.pad1 = 0u;
                gcs.capset_id = s_capset_id;
                gcs.capset_version = s_capset_ver;
                if (vgpu_ctrl_exec(&gcs, sizeof(gcs), NULL, 0u, cap_resp, resp_len) == 0) {
                    uint32_t *dw = (uint32_t *)(cap_resp + sizeof(vgpu_ctrl_hdr_t));
                    vgpu_virgl_caps_v1_t cv1;
                    memset(&cv1, 0, sizeof(cv1));
                    cv1.max_version       = dw[0];
                    cv1.mask_words        = 16u;
                    cv1.sampler_mask      = &dw[1];
                    cv1.render_mask       = &dw[17];
                    cv1.depthstencil_mask = &dw[33];
                    cv1.vertexbuffer_mask = &dw[49];
                    cv1.bset1             = dw[65];
                    cv1.glsl_level        = dw[66];
                    cv1.max_texture_array_layers       = dw[67];
                    cv1.max_streamout_buffers          = dw[68];
                    cv1.max_dual_source_render_targets = dw[69];
                    cv1.max_render_targets             = dw[70];
                    cv1.max_samples                    = dw[71];
                    bool tex_msaa = ((cv1.bset1 & (1u << 14)) != 0u);
                    if (tex_msaa && cv1.max_samples >= 4u) s_max_samples = 4u;
                    else if (tex_msaa && cv1.max_samples >= 2u) s_max_samples = 2u;
                }
                kfree(cap_raw);
            }
        }
    } else {
        s_virgl_ready = false;
    }

    /* Promote VirtIO-GPU (VirGL-3D or VirtIO-2D) to primary display AFTER capset probe completes */
    if (any_scanout_enabled && !s_force_cpu_fallback) {
        if (s_vendor_id == 0x1AF4u && s_device_id == 0x1050u && vbe_bga_is_available()) {
            vbe_bga_disable();
            vbe_bga_set_superseded(true);
            s_primary_scanout = true;
        } else if (!s_primary_scanout && !vbe_bga_is_available()) {
            s_primary_scanout = true;
        }
    }

    /* Initialize internal WM VirGL compositor context so 3D scanout transfers never use ctx_id=0 */
    if (s_virgl_ready && s_primary_scanout) {
        s_wm_gpu_ctx_id = vgpu_ctx_create_unlocked(0u, "ipo_wm_comp");
    }

    printf("[gpu] VirtIO-GPU ready @ PCI %02x:%02x.%x (%04x:%04x) mode=%s scanout=%s cursorq=%s capset=%u(%u) msaa=%ux\n",
                  (unsigned)s_pci_bus, (unsigned)s_pci_slot, (unsigned)s_pci_func,
                  (unsigned)s_vendor_id, (unsigned)s_device_id,
                  s_virgl_ready ? "VirGL-3D" : "VirtIO-2D",
                  s_primary_scanout ? "primary" : "coprocessor",
                  s_cursorq_ready ? "on" : "off",
                  (unsigned)s_capset_id, (unsigned)s_capset_ver,
                  (unsigned)s_max_samples);
    return true;
}

bool virtio_gpu_is_hw_detected(void)     { return s_hw_detected && !vgpu_cur_pid_forces_cpu(); }
bool virtio_gpu_is_2d_available(void)    { return s_hw_detected && !vgpu_cur_pid_forces_cpu(); }
bool virtio_gpu_is_3d_available(void)    { return s_hw_detected && s_virgl_ready && !vgpu_cur_pid_forces_cpu(); }
bool virtio_gpu_is_primary_scanout(void) { return s_hw_detected && s_primary_scanout; }
bool virtio_gpu_scanout_has_display(void) { return s_hw_detected && s_primary_scanout && !s_force_cpu_fallback; }
uint32_t virtio_gpu_get_max_samples(void) { return s_max_samples; }
uint32_t virtio_gpu_get_max_width(void)   { return s_max_w; }
uint32_t virtio_gpu_get_max_height(void)  { return s_max_h; }

void virtio_gpu_record_cpu_fallback(void) {
    __sync_fetch_and_add(&s_stat_cpu_fallbacks, 1u);
}

int virtio_gpu_get_info(ipo_gpu_info_t *out_info) {
    if (!out_info) return -1;
    char *caller_name = out_info->name;
    uint32_t caller_cap = out_info->name_cap;
    memset(out_info, 0, sizeof(*out_info));
    out_info->struct_size = (uint32_t)sizeof(*out_info);
    out_info->api_version = IPO_GPU_API_VERSION;

    bool forced_cpu = vgpu_cur_pid_forces_cpu();
    if (!s_hw_detected || forced_cpu) {
        out_info->backend_mode = IPO_GPU_BACKEND_CPU_FALLBACK;
    } else if (s_virgl_ready) {
        out_info->backend_mode = IPO_GPU_BACKEND_VIRGL_3D;
    } else {
        out_info->backend_mode = IPO_GPU_BACKEND_VIRTIO_2D;
    }

    out_info->hw_detected         = s_hw_detected ? 1u : 0u;
    out_info->virgl_3d_supported  = (s_hw_detected && s_virgl_ready) ? 1u : 0u;
    out_info->primary_scanout     = (s_hw_detected && s_primary_scanout) ? 1u : 0u;
    out_info->forced_cpu_fallback = forced_cpu ? 1u : 0u;
    out_info->pci_bus             = s_pci_bus;
    out_info->pci_slot            = s_pci_slot;
    out_info->pci_func            = s_pci_func;
    out_info->reserved0           = (uint8_t)s_max_samples;
    out_info->vendor_id           = s_vendor_id;
    out_info->device_id           = s_device_id;
    out_info->max_width           = s_max_w;
    out_info->max_height          = s_max_h;
    out_info->num_scanouts        = s_num_scanouts;
    out_info->capset_id           = s_capset_id;
    out_info->capset_version      = s_capset_ver;
    out_info->capset_max_size     = s_capset_max_sz;
    out_info->vram_bytes          = 256ULL * 1024ULL * 1024ULL;
    out_info->gpu_draw_calls      = s_stat_draws;
    out_info->gpu_blits           = s_stat_blits;
    out_info->gpu_cmds_submitted  = s_stat_submits;
    out_info->cpu_fallbacks       = s_stat_cpu_fallbacks;

    char local_name[96];
    if (out_info->backend_mode == IPO_GPU_BACKEND_VIRGL_3D) {
        snprintf(local_name, sizeof(local_name),
                 "VirtIO-GPU VirGL 3D (%04x:%04x)", (unsigned)s_vendor_id, (unsigned)s_device_id);
    } else if (out_info->backend_mode == IPO_GPU_BACKEND_VIRTIO_2D) {
        snprintf(local_name, sizeof(local_name),
                 "VirtIO-GPU 2D DMA (%04x:%04x)", (unsigned)s_vendor_id, (unsigned)s_device_id);
    } else if (s_hw_detected && forced_cpu) {
        snprintf(local_name, sizeof(local_name),
                 "CPU Software Fallback (GPU Paused)");
    } else {
        snprintf(local_name, sizeof(local_name),
                 "CPU Software Fallback (No Hardware GPU)");
    }
    size_t nlen = strlen(local_name);
    out_info->name_len = (uint32_t)nlen;
    if (caller_name && caller_cap > 0u) {
        size_t copy_len = (nlen < (size_t)caller_cap - 1u) ? nlen : ((size_t)caller_cap - 1u);
        memcpy(caller_name, local_name, copy_len);
        caller_name[copy_len] = '\0';
        out_info->name = caller_name;
        out_info->name_cap = caller_cap;
    } else {
        static char *s_gpu_name_buf = NULL;
        static size_t s_gpu_name_cap = 0u;
        vgpu_lock();
        if (kgrow_array((void **)&s_gpu_name_buf, &s_gpu_name_cap, 96u, sizeof(char), 96u)) {
            memcpy(s_gpu_name_buf, local_name, nlen + 1u);
            out_info->name = s_gpu_name_buf;
            out_info->name_cap = (uint32_t)s_gpu_name_cap;
        }
        vgpu_unlock();
    }
    return 0;
}

int virtio_gpu_set_mode(uint32_t force_cpu) {
    process_t *cur = process_get_current();
    if (!cur || cur->pid == 0u) {
        bool want_cpu = (force_cpu != 0u);
        if (want_cpu && !s_force_cpu_fallback) {
            virtio_gpu_scanout_disable();
            s_force_cpu_fallback = true;
            if (vbe_bga_is_available()) vbe_bga_set_superseded(false);
        } else if (!want_cpu && s_force_cpu_fallback) {
            s_force_cpu_fallback = false;
            if (s_hw_detected && s_primary_scanout && vbe_bga_is_available()) {
                vbe_bga_disable();
                vbe_bga_set_superseded(true);
            }
        }
    } else {
        ipo_reg_t f = spin_lock_irqsave(&s_pid_override_lock);
        bool found = false;
        for (size_t i = 0u; i < s_pid_override_count; i++) {
            if (s_pid_overrides[i].pid == cur->pid) {
                if (force_cpu != 0u) {
                    s_pid_overrides[i].force_cpu = 1u;
                } else {
                    s_pid_overrides[i] = s_pid_overrides[--s_pid_override_count];
                }
                found = true;
                break;
            }
        }
        if (!found && force_cpu != 0u) {
            if (s_pid_override_count >= s_pid_override_cap) {
                size_t ncap = s_pid_override_cap ? (s_pid_override_cap * 2u) : 8u;
                vgpu_pid_override_t *na = (vgpu_pid_override_t *)krealloc(
                    s_pid_overrides, ncap * sizeof(vgpu_pid_override_t));
                if (na) {
                    s_pid_overrides = na;
                    s_pid_override_cap = ncap;
                }
            }
            if (s_pid_override_count < s_pid_override_cap) {
                s_pid_overrides[s_pid_override_count++] =
                    (vgpu_pid_override_t){ .pid = cur->pid, .force_cpu = 1u };
            }
        }
        spin_unlock_irqrestore(&s_pid_override_lock, f);
    }
    serial_printf("[gpu] runtime mode set (pid=%u) -> force_cpu=%u (effective=%u)\n",
                  (unsigned)(cur ? cur->pid : 0u), (unsigned)force_cpu,
                  virtio_gpu_is_3d_available() ? 2u : (virtio_gpu_is_2d_available() ? 1u : 0u));
    return 0;
}

/* =========================================================================
 * VirGL Command Stream Encoder (per-context dynamic DMA staging)
 * ========================================================================= */
static vgpu_ctx_t *vgpu_find_ctx_raw(uint32_t ctx_id) {
    if (ctx_id == 0u || !s_ctxs) return NULL;
    for (uint32_t i = 0u; i < s_ctx_cap; i++) {
        if (s_ctxs[i].active && s_ctxs[i].ctx_id == ctx_id) return &s_ctxs[i];
    }
    return NULL;
}

static int virgl_flush(uint32_t ctx_id) {
    vgpu_ctx_t *ctx = vgpu_find_ctx_raw(ctx_id);
    if (!ctx || ctx->submit_dwords == 0u || !ctx->submit_dma) return 0;
    vgpu_submit_3d_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.hdr.type     = VGPU_CMD_SUBMIT_3D;
    sc.hdr.flags    = VGPU_FLAG_FENCE;
    sc.hdr.fence_id = s_next_fence++;
    sc.hdr.ctx_id   = ctx_id;
    sc.size         = ctx->submit_dwords * (uint32_t)sizeof(uint32_t);
    /* Async submission: hand ownership of submit_dma_raw to the inflight slot so the next
     * batch can immediately build commands in a fresh buffer without stalling the GPU. */
    void *old_raw = ctx->submit_dma_raw;
    uint32_t *old_dma = ctx->submit_dma;
    ctx->submit_dma = NULL;
    ctx->submit_dma_raw = NULL;
    ctx->submit_cap_dwords = 0u;
    ctx->submit_dwords = 0u;
    int rc = vgpu_ctrl_submit_ex(&sc, sizeof(sc), old_dma, sc.size, NULL, sizeof(vgpu_ctrl_hdr_t), false, old_raw);
    s_stat_submits++;
    return rc;
}

static uint32_t *virgl_reserve(uint32_t ctx_id, uint32_t total_dwords) {
    vgpu_ctx_t *ctx = vgpu_find_ctx_raw(ctx_id);
    if (!ctx || total_dwords > (uint32_t)(SIZE_MAX / sizeof(uint32_t))) return NULL;
    if (ctx->submit_dwords > 0u && total_dwords <= ctx->submit_cap_dwords &&
        ctx->submit_dwords + total_dwords > ctx->submit_cap_dwords) {
        if (virgl_flush(ctx_id) != 0) return NULL;
    }
    if (!ctx->submit_dma || total_dwords > ctx->submit_cap_dwords) {
        if (ctx->submit_dwords > 0u && virgl_flush(ctx_id) != 0) return NULL;
        uint32_t ncap = ctx->submit_cap_dwords ? ctx->submit_cap_dwords : 8192u;
        while (ncap < total_dwords) {
            if (ncap > UINT32_MAX / 2u) { ncap = total_dwords; break; }
            ncap *= 2u;
        }
        if ((size_t)ncap > SIZE_MAX / sizeof(uint32_t)) return NULL;
        void *nraw = NULL;
        uint32_t *nb = (uint32_t *)vgpu_dma_alloc((size_t)ncap * sizeof(uint32_t), &nraw);
        if (!nb) return NULL;
        if (ctx->submit_dma_raw) kfree(ctx->submit_dma_raw);
        ctx->submit_dma = nb;
        ctx->submit_dma_raw = nraw;
        ctx->submit_cap_dwords = ncap;
    }
    uint32_t *p = &ctx->submit_dma[ctx->submit_dwords];
    ctx->submit_dwords += total_dwords;
    return p;
}

static bool virgl_emit_create_shader(vgpu_ctx_t *ctx, uint32_t handle, uint32_t stage, const char *tgsi) {
    size_t slen = strlen(tgsi) + 1u;
    uint32_t str_dwords = (uint32_t)((slen + 3u) / 4u);
    uint32_t payload_len = 5u + str_dwords;
    uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + payload_len);
    if (!p) return false;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SHADER, payload_len);
    p[1] = handle;
    p[2] = stage;
    p[3] = (uint32_t)slen;
    p[4] = (uint32_t)(slen + 256u); /* token buffer capacity for tgsi_text_translate */
    p[5] = 0u; /* no stream-out */
    memset(&p[6], 0, str_dwords * 4u);
    memcpy(&p[6], tgsi, slen);
    return true;
}

static void virgl_emit_bind_shader(uint32_t ctx_id, uint32_t handle, uint32_t stage) {
    uint32_t *p = virgl_reserve(ctx_id, 3u);
    if (!p) return;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_BIND_SHADER, 0u, 2u);
    p[1] = handle;
    p[2] = stage;
}

static void virgl_emit_bind_object(uint32_t ctx_id, uint32_t obj_type, uint32_t handle) {
    uint32_t *p = virgl_reserve(ctx_id, 2u);
    if (!p) return;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_BIND_OBJECT, obj_type, 1u);
    p[1] = handle;
}

static void virgl_emit_destroy_object(uint32_t ctx_id, uint32_t obj_type, uint32_t handle) {
    if (!handle) return;
    uint32_t *p = virgl_reserve(ctx_id, 2u);
    if (!p) return;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_DESTROY_OBJECT, obj_type, 1u);
    p[1] = handle;
}

static uint32_t virgl_ensure_ve_std(vgpu_ctx_t *ctx) {
    if (ctx->ve_std_handle) return ctx->ve_std_handle;
    uint32_t h = ctx->next_obj_id++;
    /* 4 attributes from ipo_gpu_vertex_t (48B): pos3, norm3, uv2, col4 */
    uint32_t len = 1u + 4u * 4u;
    uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + len);
    if (!p) return 0u;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_VERTEX_ELEMENTS, len);
    p[1] = h;
    /* Attr 0: px, py, pz @ offset 0 */
    p[2] = 0u;  p[3] = 0u; p[4] = 0u; p[5] = VIRGL_FORMAT_R32G32B32_FLOAT;
    /* Attr 1: nx, ny, nz @ offset 12 */
    p[6] = 12u; p[7] = 0u; p[8] = 0u; p[9] = VIRGL_FORMAT_R32G32B32_FLOAT;
    /* Attr 2: u, v @ offset 24 */
    p[10] = 24u; p[11] = 0u; p[12] = 0u; p[13] = VIRGL_FORMAT_R32G32_FLOAT;
    /* Attr 3: r, g, b, a @ offset 32 */
    p[14] = 32u; p[15] = 0u; p[16] = 0u; p[17] = VIRGL_FORMAT_R32G32B32A32_FLOAT;
    ctx->ve_std_handle = h;
    return h;
}

static uint32_t vgpu_obj_cache_find(const vgpu_obj_entry_t *arr, uint32_t count,
                                     uint32_t key, uint32_t key2, uint32_t key3) {
    for (uint32_t i = 0u; i < count; i++) {
        if (arr[i].key == key && arr[i].key2 == key2 && arr[i].key3 == key3) {
            return arr[i].handle;
        }
    }
    return 0u;
}

static bool vgpu_obj_cache_put(vgpu_obj_entry_t **arr, uint32_t *count, uint32_t *cap,
                               uint32_t key, uint32_t key2, uint32_t key3, uint32_t handle) {
    if (*count >= *cap) {
        uint32_t ncap = (*cap > 0u) ? (*cap * 2u) : 8u;
        if (ncap <= *count || (size_t)ncap > SIZE_MAX / sizeof(vgpu_obj_entry_t)) return false;
        vgpu_obj_entry_t *na = (vgpu_obj_entry_t *)krealloc(*arr, (size_t)ncap * sizeof(vgpu_obj_entry_t));
        if (!na) return false;
        *arr = na;
        *cap = ncap;
    }
    (*arr)[(*count)++] = (vgpu_obj_entry_t){
        .key = key, .key2 = key2, .key3 = key3, .handle = handle
    };
    return true;
}

static uint32_t virgl_ensure_blend(vgpu_ctx_t *ctx, uint32_t blend_mode,
                                   uint32_t blend_eq, uint32_t blend_src, uint32_t blend_dst) {
    if (blend_mode > IPO_GPU_BLEND_CUSTOM) blend_mode = IPO_GPU_BLEND_NONE;
    uint32_t eq  = (blend_eq <= IPO_GPU_BEQ_MAX) ? blend_eq : 0u;
    uint32_t src = PIPE_BLENDFACTOR_ONE;
    uint32_t dst = PIPE_BLENDFACTOR_ZERO;
    if (blend_mode == IPO_GPU_BLEND_CUSTOM) {
        src = blend_src ? (blend_src & 0x1Fu) : PIPE_BLENDFACTOR_ONE;
        dst = blend_dst ? (blend_dst & 0x1Fu) : PIPE_BLENDFACTOR_ZERO;
    } else if (blend_mode != IPO_GPU_BLEND_NONE) {
        src = PIPE_BLENDFACTOR_SRC_ALPHA;
        dst = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
        if (blend_mode == IPO_GPU_BLEND_ADDITIVE) {
            src = PIPE_BLENDFACTOR_SRC_ALPHA; dst = PIPE_BLENDFACTOR_ONE;
        } else if (blend_mode == IPO_GPU_BLEND_PREMUL) {
            src = PIPE_BLENDFACTOR_ONE;       dst = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
        } else if (blend_mode == IPO_GPU_BLEND_MULTIPLY) {
            src = PIPE_BLENDFACTOR_DST_COLOR; dst = PIPE_BLENDFACTOR_ZERO;
        }
        eq = 0u;
    }
    uint32_t key = (blend_mode == IPO_GPU_BLEND_NONE) ? 0u
                 : (1u | ((eq & 0x7u) << 1) | (src << 4) | (dst << 9) |
                    ((eq & 0x7u) << 14) | (src << 17) | (dst << 22));
    uint32_t cached = vgpu_obj_cache_find(ctx->blend_entries, ctx->blend_count, key, 0u, 0u);
    if (cached) return cached;
    uint32_t h = ctx->next_obj_id++;
    uint32_t len = 11u; /* VIRGL_OBJ_BLEND_SIZE */
    uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + len);
    if (!p) return 0u;
    memset(p, 0, (1u + len) * 4u);
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_BLEND, len);
    p[1] = h;
    uint32_t s2 = (0xFu << 27); /* RGBA colormask */
    if (blend_mode != IPO_GPU_BLEND_NONE) {
        s2 |= 1u | ((eq & 0x7u) << 1) | (src << 4) | (dst << 9)
           | ((eq & 0x7u) << 14) | (src << 17) | (dst << 22);
    }
    p[4] = s2;
    vgpu_obj_cache_put(&ctx->blend_entries, &ctx->blend_count, &ctx->blend_cap, key, 0u, 0u, h);
    return h;
}

static uint32_t virgl_ensure_dsa(vgpu_ctx_t *ctx, bool depth_test, bool depth_write, uint32_t depth_func) {
    uint32_t df = depth_func & 7u;
    uint32_t key = (df << 2) | (depth_test ? 2u : 0u) | (depth_write ? 1u : 0u);
    uint32_t cached = vgpu_obj_cache_find(ctx->dsa_entries, ctx->dsa_count, key, 0u, 0u);
    if (cached) return cached;
    uint32_t h = ctx->next_obj_id++;
    uint32_t len = 5u; /* VIRGL_OBJ_DSA_SIZE */
    uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + len);
    if (!p) return 0u;
    memset(p, 0, (1u + len) * 4u);
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_DSA, len);
    p[1] = h;
    p[2] = (depth_test ? 1u : 0u) | ((depth_write ? 1u : 0u) << 1) | (df << 2);
    vgpu_obj_cache_put(&ctx->dsa_entries, &ctx->dsa_count, &ctx->dsa_cap, key, 0u, 0u, h);
    return h;
}

static uint32_t virgl_ensure_rs(vgpu_ctx_t *ctx, uint32_t cull_mode, bool front_ccw,
                                bool wireframe, bool scissor, bool msaa,
                                float point_size, float line_width) {
    uint32_t cm = (cull_mode <= 3u) ? cull_mode : 0u;
    float ps = (point_size > 0.0f) ? point_size : 1.0f;
    float lw = (line_width > 0.0f) ? line_width : 1.0f;
    uint32_t key  = (cm << 4) | (front_ccw ? 8u : 0u) | (wireframe ? 4u : 0u) | (scissor ? 2u : 0u) | (msaa ? 1u : 0u);
    uint32_t key2 = vgpu_f2u(ps);
    uint32_t key3 = vgpu_f2u(lw);
    uint32_t cached = vgpu_obj_cache_find(ctx->rs_entries, ctx->rs_count, key, key2, key3);
    if (cached) return cached;
    uint32_t h = ctx->next_obj_id++;
    uint32_t len = 9u; /* VIRGL_OBJ_RS_SIZE */
    uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + len);
    if (!p) return 0u;
    memset(p, 0, (1u + len) * 4u);
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_RASTERIZER, len);
    p[1] = h;
    uint32_t fill = wireframe ? 1u : 0u; /* PIPE_POLYGON_MODE_LINE=1, FILL=0 */
    p[2] = (1u << 1)  /* depth_clip */
         | ((cm & 3u) << 8)
         | (fill << 10)
         | (fill << 12)
         | ((scissor ? 1u : 0u) << 14)
         | ((front_ccw ? 1u : 0u) << 15)
         | ((msaa ? 1u : 0u) << 25)
         | (1u << 29) /* half_pixel_center */
         | (1u << 30); /* bottom_edge_rule */
    p[3] = key2; /* point_size */
    p[6] = key3; /* line_width */
    vgpu_obj_cache_put(&ctx->rs_entries, &ctx->rs_count, &ctx->rs_cap, key, key2, key3, h);
    return h;
}

static uint32_t virgl_ensure_sampler_state(vgpu_ctx_t *ctx, bool linear, bool repeat) {
    uint32_t key = (linear ? 2u : 0u) | (repeat ? 1u : 0u);
    uint32_t cached = vgpu_obj_cache_find(ctx->samp_entries, ctx->samp_count, key, 0u, 0u);
    if (cached) return cached;
    uint32_t h = ctx->next_obj_id++;
    uint32_t len = 9u; /* VIRGL_OBJ_SAMPLER_STATE_SIZE */
    uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + len);
    if (!p) return 0u;
    memset(p, 0, (1u + len) * 4u);
    uint32_t wrap = repeat ? PIPE_TEX_WRAP_REPEAT : PIPE_TEX_WRAP_CLAMP_TO_EDGE;
    uint32_t filt = linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SAMPLER_STATE, len);
    p[1] = h;
    p[2] = wrap | (wrap << 3) | (wrap << 6)
         | (filt << 9) | (PIPE_TEX_MIPFILTER_NONE << 11) | (filt << 13);
    p[5] = vgpu_f2u(1000.0f); /* max_lod */
    vgpu_obj_cache_put(&ctx->samp_entries, &ctx->samp_count, &ctx->samp_cap, key, 0u, 0u, h);
    return h;
}

static bool virgl_ensure_program(vgpu_ctx_t *ctx, uint32_t prog_id) {
    if (prog_id >= IPO_GPU_PROG_COUNT) return false;
    if (!ctx->vs_handles || !ctx->fs_handles || prog_id >= ctx->prog_handles_cap) {
        uint32_t ncap = (ctx->prog_handles_cap == 0u) ? (uint32_t)IPO_GPU_PROG_COUNT : ctx->prog_handles_cap;
        while (ncap <= prog_id) ncap *= 2u;
        uint32_t *nvs = (uint32_t *)krealloc(ctx->vs_handles, (size_t)ncap * sizeof(uint32_t));
        if (!nvs) return false;
        ctx->vs_handles = nvs;
        uint32_t *nfs = (uint32_t *)krealloc(ctx->fs_handles, (size_t)ncap * sizeof(uint32_t));
        if (!nfs) return false;
        ctx->fs_handles = nfs;
        memset(nvs + ctx->prog_handles_cap, 0, (size_t)(ncap - ctx->prog_handles_cap) * sizeof(uint32_t));
        memset(nfs + ctx->prog_handles_cap, 0, (size_t)(ncap - ctx->prog_handles_cap) * sizeof(uint32_t));
        ctx->prog_handles_cap = ncap;
    }
    if (ctx->vs_handles[prog_id] && ctx->fs_handles[prog_id]) return true;

    const char *vs_src = NULL;
    const char *fs_src = NULL;
    switch (prog_id) {
        case IPO_GPU_PROG_SOLID2D:
            vs_src = k_tgsi_vs_quad2d; fs_src = k_tgsi_fs_solid2d; break;
        case IPO_GPU_PROG_QUAD2D:
            vs_src = k_tgsi_vs_quad2d; fs_src = k_tgsi_fs_quad2d; break;
        case IPO_GPU_PROG_TONEMAP:
            vs_src = k_tgsi_vs_quad2d; fs_src = k_tgsi_fs_tonemap; break;
        case IPO_GPU_PROG_STD3D:
            vs_src = k_tgsi_vs_std3d;  fs_src = k_tgsi_fs_std3d;  break;
        case IPO_GPU_PROG_PBR3D:
            vs_src = k_tgsi_vs_pbr3d;  fs_src = k_tgsi_fs_pbr3d;  break;
        case IPO_GPU_PROG_SHADOW:
            vs_src = k_tgsi_vs_shadow; fs_src = k_tgsi_fs_shadow; break;
        case IPO_GPU_PROG_BLOOM_EXTRACT:
            vs_src = k_tgsi_vs_quad2d; fs_src = k_tgsi_fs_bloom_extract; break;
        case IPO_GPU_PROG_BLOOM_BLUR:
            vs_src = k_tgsi_vs_quad2d; fs_src = k_tgsi_fs_bloom_blur; break;
        default: return false;
    }

    uint32_t vsh = ctx->next_obj_id++;
    uint32_t fsh = ctx->next_obj_id++;
    if (!virgl_emit_create_shader(ctx, vsh, PIPE_SHADER_VERTEX, vs_src)) return false;
    if (!virgl_emit_create_shader(ctx, fsh, PIPE_SHADER_FRAGMENT, fs_src)) return false;
    ctx->vs_handles[prog_id] = vsh;
    ctx->fs_handles[prog_id] = fsh;
    return true;
}

/* =========================================================================
 * Context & Resource Table Helpers
 * ========================================================================= */
static vgpu_ctx_t *vgpu_find_ctx(uint32_t ctx_id, uint32_t caller_pid, bool check_owner) {
    for (uint32_t i = 0u; i < s_ctx_cap; i++) {
        if (s_ctxs[i].active && s_ctxs[i].ctx_id == ctx_id) {
            if (check_owner && caller_pid != 0u && s_ctxs[i].owner_pid != caller_pid) {
                return NULL;
            }
            return &s_ctxs[i];
        }
    }
    return NULL;
}

static vgpu_res_t *vgpu_find_res(uint32_t res_id, uint32_t caller_pid, bool check_owner) {
    for (uint32_t i = 0u; i < s_res_cap; i++) {
        if (s_ress[i].active && s_ress[i].res_id == res_id) {
            if (check_owner && caller_pid != 0u) {
                if (s_ress[i].is_internal || s_ress[i].owner_pid != caller_pid) {
                    return NULL;
                }
            }
            return &s_ress[i];
        }
    }
    return NULL;
}

static vgpu_res_t *vgpu_find_res_for_ctx(uint32_t res_id, uint32_t ctx_id,
                                         uint32_t caller_pid, bool check_owner) {
    vgpu_res_t *r = vgpu_find_res(res_id, caller_pid, check_owner);
    if (!r) return NULL;
    if (ctx_id != 0u && r->ctx_id != ctx_id) return NULL;
    return r;
}

static uint32_t virgl_ensure_surface(vgpu_ctx_t *ctx, vgpu_res_t *res) {
    if (!ctx || !res) return 0u;
    if (res->surf_handle) return res->surf_handle;
    uint32_t h = ctx->next_obj_id++;
    uint32_t *p = virgl_reserve(ctx->ctx_id, 6u);
    if (!p) return 0u;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SURFACE, 5u);
    p[1] = h;
    p[2] = res->res_id;
    p[3] = res->virgl_fmt;
    p[4] = 0u; /* level 0 */
    p[5] = 0u; /* layer 0 */
    res->surf_handle = h;
    return h;
}

static uint32_t virgl_ensure_sampler_view(vgpu_ctx_t *ctx, vgpu_res_t *res) {
    if (!ctx || !res) return 0u;
    if (res->sview_handle) return res->sview_handle;
    uint32_t h = ctx->next_obj_id++;
    uint32_t *p = virgl_reserve(ctx->ctx_id, 7u);
    if (!p) return 0u;
    p[0] = VIRGL_CMD0(VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJ_SAMPLER_VIEW, 6u);
    p[1] = h;
    p[2] = res->res_id;
    p[3] = res->virgl_fmt;
    p[4] = 0u; /* first layer */
    p[5] = 0u; /* first level */
    /* R=0, G=1, B=2, A=3 identity swizzle */
    p[6] = 0u | (1u << 3) | (2u << 6) | (3u << 9);
    res->sview_handle = h;
    return h;
}

static void vgpu_destroy_res_unlocked(vgpu_res_t *res, bool flush_virgl) {
    if (!res || !res->active) return;
    if (res->ctx_id != 0u && s_virgl_ready) {
        vgpu_ctx_t *ctx = vgpu_find_ctx(res->ctx_id, 0u, false);
        if (ctx) {
            if (res->res_id == ctx->dummy_tex_res) {
                ctx->dummy_tex_res = 0u;
                ctx->dummy_tex_sview = 0u;
            }
            if (res->res_id == ctx->dummy_depth_cbuf_res) {
                ctx->dummy_depth_cbuf_res = 0u;
                ctx->dummy_depth_cbuf_surf = 0u;
            }
            /* Unbind destroyed sampler view/surface from active context state before VirGL destroys it */
            if (res->sview_handle && ctx->bound_tex_res && ctx->bound_tex_count > 0u) {
                bool dirty = false;
                for (uint32_t s = 0u; s < ctx->bound_tex_count; s++) {
                    if (ctx->bound_tex_res[s] == res->sview_handle) {
                        ctx->bound_tex_res[s] = flush_virgl ? ctx->dummy_tex_sview : 0u;
                        dirty = true;
                    }
                }
                if (dirty && flush_virgl) {
                    uint32_t cnt = ctx->bound_tex_count;
                    if (cnt > 65533u) cnt = 65533u;
                    uint32_t *psv = virgl_reserve(ctx->ctx_id, 3u + cnt);
                    if (psv) {
                        psv[0] = VIRGL_CMD0(VIRGL_CCMD_SET_SAMPLER_VIEWS, 0u, 2u + cnt);
                        psv[1] = PIPE_SHADER_FRAGMENT;
                        psv[2] = 0u;
                        for (uint32_t s = 0u; s < cnt; s++) {
                            psv[3u + s] = ctx->bound_tex_res[s] ? ctx->bound_tex_res[s] : ctx->dummy_tex_sview;
                        }
                    } else {
                        ctx->sview_dirty = true;
                    }
                }
            }
            if (res->surf_handle &&
                (ctx->cur_color_res == res->res_id || ctx->cur_depth_res == res->res_id)) {
                if (ctx->cur_color_res == res->res_id) ctx->cur_color_res = 0u;
                if (ctx->cur_depth_res == res->res_id) ctx->cur_depth_res = 0u;
                ctx->cur_fb_cbuf_h = 0u;
                ctx->cur_fb_zbuf_h = 0u;
                ctx->cur_fb_w = 0u;
                ctx->cur_fb_h = 0u;
                ctx->cur_fb_msaa = false;
                if (flush_virgl) {
                    uint32_t *pfb = virgl_reserve(ctx->ctx_id, 3u);
                    if (pfb) {
                        pfb[0] = VIRGL_CMD0(VIRGL_CCMD_SET_FB_STATE, 0u, 2u);
                        pfb[1] = 0u;
                        pfb[2] = 0u;
                    }
                }
            }
            if (ctx->cur_vb_res == res->res_id) ctx->cur_vb_res = 0u;
            if (ctx->cur_ib_res == res->res_id) ctx->cur_ib_res = 0u;
            if (res->surf_handle)  virgl_emit_destroy_object(ctx->ctx_id, VIRGL_OBJ_SURFACE, res->surf_handle);
            if (res->sview_handle) virgl_emit_destroy_object(ctx->ctx_id, VIRGL_OBJ_SAMPLER_VIEW, res->sview_handle);
            if (flush_virgl) virgl_flush(ctx->ctx_id);
        }
        if (flush_virgl) vgpu_ctrl_drain_all();
        if (res->attached_ctx) {
            vgpu_ctx_res_t cr;
            memset(&cr, 0, sizeof(cr));
            cr.resource_id = res->res_id;
            vgpu_ctrl_nodata(&cr, sizeof(cr), VGPU_CMD_CTX_DETACH_RES, res->ctx_id, false);
        }
    } else {
        /* Ensure async 2D XFER_TO_HOST_2D completes before detaching/freeing guest backing RAM */
        vgpu_ctrl_drain_all();
    }
    int detach_rc = 0;
    if (res->attached_backing) {
        vgpu_res_id_cmd_t db;
        memset(&db, 0, sizeof(db));
        db.resource_id = res->res_id;
        detach_rc = vgpu_ctrl_nodata(&db, sizeof(db), VGPU_CMD_RES_DETACH_BACK, 0u, false);
    }
    vgpu_res_id_cmd_t ur;
    memset(&ur, 0, sizeof(ur));
    ur.resource_id = res->res_id;
    int unref_rc = vgpu_ctrl_nodata(&ur, sizeof(ur), VGPU_CMD_RES_UNREF, 0u, false);

    if (res->backing_raw && detach_rc == 0 && unref_rc == 0) kfree(res->backing_raw);
    memset(res, 0, sizeof(*res));
}

/* =========================================================================
 * Public Resource & Context Lifecycle
 * ========================================================================= */
static uint32_t vgpu_res_create_unlocked(uint32_t ctx_id, uint32_t owner_pid,
                                         const ipo_gpu_res_desc_t *desc) {
    if (!s_hw_detected || !desc) return 0u;
    if (desc->kind != IPO_GPU_RES_VERTEX_BUF && desc->kind != IPO_GPU_RES_INDEX_BUF && !s_virgl_ready) {
        if (ctx_id != 0u) return 0u;
    }

    uint32_t slot = s_res_cap;
    for (uint32_t i = 0u; i < s_res_cap; i++) {
        if (!s_ress[i].active) { slot = i; break; }
    }
    if (slot == s_res_cap) {
        uint32_t ncap = s_res_cap ? (s_res_cap * 2u) : 64u;
        vgpu_res_t *na = (vgpu_res_t *)krealloc(s_ress, (size_t)ncap * sizeof(vgpu_res_t));
        if (!na) return 0u;
        memset(&na[s_res_cap], 0, (size_t)(ncap - s_res_cap) * sizeof(vgpu_res_t));
        s_ress = na;
        s_res_cap = ncap;
    }

    uint32_t fmt = desc->format;
    if (desc->kind == IPO_GPU_RES_VERTEX_BUF || desc->kind == IPO_GPU_RES_INDEX_BUF) {
        fmt = IPO_GPU_FMT_RAW;
    } else if (fmt == IPO_GPU_FMT_NONE) {
        fmt = (desc->kind == IPO_GPU_RES_DEPTH_TARGET) ? IPO_GPU_FMT_Z32F : IPO_GPU_FMT_BGRX8;
    }
    uint32_t vfmt = vgpu_format_to_virgl(fmt);
    if (vfmt == VIRGL_FORMAT_NONE) return 0u;

    uint32_t target = (desc->kind == IPO_GPU_RES_VERTEX_BUF || desc->kind == IPO_GPU_RES_INDEX_BUF)
                    ? PIPE_BUFFER : PIPE_TEXTURE_2D;
    uint32_t w = desc->width;
    uint32_t h = (target == PIPE_BUFFER) ? 1u : (desc->height ? desc->height : 1u);
    uint32_t bpp = vgpu_format_bpp_bytes(fmt);
    if (target != PIPE_BUFFER && bpp != 0u && w > UINT32_MAX / bpp) return 0u;
    uint32_t min_stride = (target == PIPE_BUFFER) ? 0u : (w * bpp);
    uint32_t stride = (target == PIPE_BUFFER) ? 0u : (desc->stride_bytes ? desc->stride_bytes : min_stride);
    if (target != PIPE_BUFFER && stride < min_stride) return 0u;
    if (target != PIPE_BUFFER && stride != 0u && h > UINT32_MAX / stride) return 0u;
    uint32_t bsize = (target == PIPE_BUFFER) ? desc->byte_size : (stride * h);
    if (target == PIPE_BUFFER) {
        w = bsize;
        h = 1u;
    }
    if (w == 0u || bsize == 0u) return 0u;

    uint32_t req_samples = (desc->flags & IPO_GPU_RES_FLAG_MSAA_MASK) >> IPO_GPU_RES_FLAG_MSAA_SHIFT;
    uint32_t samples = 0u;
    if (target == PIPE_TEXTURE_2D && req_samples > 1u && s_virgl_ready && s_max_samples >= 2u) {
        samples = (req_samples >= 4u && s_max_samples >= 4u) ? 4u : 2u;
    }

    uint32_t bind = 0u;
    if (desc->kind == IPO_GPU_RES_VERTEX_BUF)        bind = VIRGL_BIND_VERTEX_BUFFER;
    else if (desc->kind == IPO_GPU_RES_INDEX_BUF)    bind = VIRGL_BIND_INDEX_BUFFER;
    else if (desc->kind == IPO_GPU_RES_DEPTH_TARGET) bind = VIRGL_BIND_DEPTH_STENCIL;
    else if (desc->kind == IPO_GPU_RES_COLOR_TARGET) bind = (samples > 1u) ? VIRGL_BIND_RENDER_TARGET
                                                                           : (VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW | VIRGL_BIND_DISPLAY_TARGET);
    else                                             bind = VIRGL_BIND_SAMPLER_VIEW;

    if (samples <= 1u) {
        if (desc->flags & IPO_GPU_RES_FLAG_RENDER_TARGET) bind |= VIRGL_BIND_RENDER_TARGET;
        if (desc->flags & IPO_GPU_RES_FLAG_SAMPLER)       bind |= VIRGL_BIND_SAMPLER_VIEW;
        if (desc->flags & IPO_GPU_RES_FLAG_DEPTH_STENCIL) bind |= VIRGL_BIND_DEPTH_STENCIL;
        if (desc->flags & IPO_GPU_RES_FLAG_SCANOUT)       bind |= VIRGL_BIND_SCANOUT;
    }

    if (bsize > UINT32_MAX - 4095u) return 0u;
    void *raw = NULL;
    void *back = vgpu_dma_alloc((size_t)((bsize + 4095u) & ~4095u), &raw);
    if (!back) return 0u;

    if (s_next_res_id == 0u) s_next_res_id = 1u;
    uint32_t rid = s_next_res_id++;
    if (s_next_res_id == 0u) s_next_res_id = 1u;
    if (s_virgl_ready) {
        vgpu_res_create_3d_t c3;
        memset(&c3, 0, sizeof(c3));
        c3.resource_id = rid;
        c3.target      = target;
        c3.format      = vfmt;
        c3.bind        = bind;
        c3.width       = w;
        c3.height      = h;
        c3.depth       = 1u;
        c3.array_size  = 1u;
        c3.nr_samples  = samples;
        if (vgpu_ctrl_nodata(&c3, sizeof(c3), VGPU_CMD_RES_CREATE_3D, 0u, false) != 0) {
            kfree(raw);
            return 0u;
        }
    } else {
        vgpu_res_create_2d_t c2;
        memset(&c2, 0, sizeof(c2));
        c2.resource_id = rid;
        c2.format      = vfmt;
        c2.width       = w;
        c2.height      = h;
        if (vgpu_ctrl_nodata(&c2, sizeof(c2), VGPU_CMD_RES_CREATE_2D, 0u, false) != 0) {
            kfree(raw);
            return 0u;
        }
    }

    uint64_t back_pa = vgpu_v2p(back);
    if (back_pa == 0ULL) {
        vgpu_res_id_cmd_t ur;
        memset(&ur, 0, sizeof(ur));
        ur.resource_id = rid;
        vgpu_ctrl_nodata(&ur, sizeof(ur), VGPU_CMD_RES_UNREF, 0u, false);
        kfree(raw);
        return 0u;
    }
    vgpu_res_attach_backing1_t ab;
    memset(&ab, 0, sizeof(ab));
    ab.hdr.type     = VGPU_CMD_RES_ATTACH_BACK;
    ab.resource_id  = rid;
    ab.nr_entries   = 1u;
    ab.entry.addr   = back_pa;
    ab.entry.length = bsize;
    vgpu_ctrl_hdr_t resp;
    if (vgpu_ctrl_exec(&ab, sizeof(ab), NULL, 0u, &resp, sizeof(resp)) != 0) {
        vgpu_res_id_cmd_t ur;
        memset(&ur, 0, sizeof(ur));
        ur.resource_id = rid;
        vgpu_ctrl_nodata(&ur, sizeof(ur), VGPU_CMD_RES_UNREF, 0u, false);
        kfree(raw);
        return 0u;
    }

    bool ctx_att = false;
    if (ctx_id != 0u && s_virgl_ready) {
        vgpu_ctx_res_t cr;
        memset(&cr, 0, sizeof(cr));
        cr.resource_id = rid;
        if (vgpu_ctrl_nodata(&cr, sizeof(cr), VGPU_CMD_CTX_ATTACH_RES, ctx_id, false) == 0) {
            ctx_att = true;
        }
    }

    vgpu_res_t *r = &s_ress[slot];
    memset(r, 0, sizeof(*r));
    r->active           = true;
    r->res_id           = rid;
    r->ctx_id           = ctx_id;
    r->owner_pid        = owner_pid;
    r->kind             = desc->kind;
    r->format           = fmt;
    r->virgl_fmt        = vfmt;
    r->bind             = bind;
    r->width            = w;
    r->height           = h;
    r->stride_bytes     = stride;
    r->byte_size        = bsize;
    r->nr_samples       = samples;
    r->backing          = back;
    r->backing_raw      = raw;
    r->backing_phys     = (uint32_t)(back_pa & 0xFFFFFFFFULL);
    r->attached_backing = true;
    r->attached_ctx     = ctx_att;
    return rid;
}

static int vgpu_res_upload_unlocked(uint32_t ctx_id, vgpu_res_t *r,
                                    uint32_t offset_bytes, uint32_t x, uint32_t y,
                                    uint32_t w, uint32_t h, uint32_t stride_bytes,
                                    const void *data, uint32_t byte_size) {
    if (!r || !r->active || !r->backing || !data || byte_size == 0u) return -1;
    if (r->kind == IPO_GPU_RES_VERTEX_BUF || r->kind == IPO_GPU_RES_INDEX_BUF) {
        if (offset_bytes > r->byte_size || byte_size > r->byte_size - offset_bytes) return -1;
        memcpy((uint8_t *)r->backing + offset_bytes, data, byte_size);
        if (s_virgl_ready) {
            vgpu_xfer_3d_t x3;
            memset(&x3, 0, sizeof(x3));
            x3.resource_id = r->res_id;
            x3.box.x = offset_bytes;
            x3.box.w = byte_size;
            x3.box.h = 1u;
            x3.box.d = 1u;
            x3.offset = offset_bytes;
            /* Controlq orders XFER_TO_HOST_3D before subsequent SUBMIT_3D; avoid per-upload GPU stall */
            return vgpu_ctrl_nodata(&x3, sizeof(x3), VGPU_CMD_XFER_TO_HOST_3D, ctx_id ? ctx_id : r->ctx_id, false);
        }
        return 0;
    }

    if (w == 0u) w = r->width;
    if (h == 0u) h = r->height;
    if (x > r->width || w > r->width - x || y > r->height || h > r->height - y) return -1;
    uint32_t bpp = vgpu_format_bpp_bytes(r->format);
    if (bpp == 0u || w > 0xFFFFFFFFu / bpp) return -1;
    uint32_t row_bytes = w * bpp;
    uint32_t src_stride = stride_bytes ? stride_bytes : row_bytes;
    uint32_t dst_stride = r->stride_bytes;
    if (src_stride < row_bytes) return -1;
    if ((uint64_t)(h - 1u) * src_stride + (uint64_t)row_bytes > (uint64_t)byte_size) return -1;

    for (uint32_t row = 0u; row < h; row++) {
        memcpy((uint8_t *)r->backing + (size_t)(y + row) * dst_stride + (size_t)x * bpp,
               (const uint8_t *)data + (size_t)row * src_stride,
               (size_t)w * bpp);
    }

    uint64_t off = (uint64_t)y * dst_stride + (uint64_t)x * bpp;
    if (s_virgl_ready && r->ctx_id != 0u) {
        vgpu_xfer_3d_t x3;
        memset(&x3, 0, sizeof(x3));
        x3.resource_id = r->res_id;
        x3.box.x = x; x3.box.y = y; x3.box.w = w; x3.box.h = h; x3.box.d = 1u;
        x3.offset = off;
        x3.stride = dst_stride;
        return vgpu_ctrl_nodata(&x3, sizeof(x3), VGPU_CMD_XFER_TO_HOST_3D, ctx_id ? ctx_id : r->ctx_id, false);
    } else {
        vgpu_xfer_2d_t x2;
        memset(&x2, 0, sizeof(x2));
        x2.resource_id = r->res_id;
        x2.r.x = x; x2.r.y = y; x2.r.width = w; x2.r.height = h;
        x2.offset = off;
        return vgpu_ctrl_nodata(&x2, sizeof(x2), VGPU_CMD_XFER_TO_HOST_2D, 0u, false);
    }
}

static uint32_t vgpu_ctx_create_unlocked(uint32_t owner_pid, const char *debug_name) {
    if (!s_hw_detected || !s_virgl_ready) return 0u;

    uint32_t slot = s_ctx_cap;
    for (uint32_t i = 0u; i < s_ctx_cap; i++) {
        if (!s_ctxs[i].active) { slot = i; break; }
    }
    if (slot == s_ctx_cap) {
        uint32_t ncap = s_ctx_cap ? (s_ctx_cap * 2u) : 16u;
        vgpu_ctx_t *na = (vgpu_ctx_t *)krealloc(s_ctxs, (size_t)ncap * sizeof(vgpu_ctx_t));
        if (!na) return 0u;
        memset(&na[s_ctx_cap], 0, (size_t)(ncap - s_ctx_cap) * sizeof(vgpu_ctx_t));
        s_ctxs = na;
        s_ctx_cap = ncap;
    }

    uint32_t cid = s_next_ctx_id++;
    if (cid == 0u) cid = s_next_ctx_id++;
    const char *nm = (debug_name && debug_name[0]) ? debug_name : "ipo_gpu_ctx";
    size_t nl = strlen(nm);
    size_t pay_len = (nl >= 64u) ? (nl + 1u) : 64u;
    size_t cc_bytes = sizeof(vgpu_ctx_create_t) + pay_len;
    vgpu_ctx_create_t *cc = (vgpu_ctx_create_t *)kmalloc(cc_bytes);
    if (!cc) return 0u;
    memset(cc, 0, cc_bytes);
    cc->nlen = (uint32_t)(nl > 63u ? 63u : nl);
    cc->context_init = (s_capset_id == VGPU_CAPSET_VIRGL2) ? VGPU_CAPSET_VIRGL2 : 0u;
    memcpy(cc->debug_name, nm, cc->nlen);
    cc->debug_name[cc->nlen] = '\0';
    int cc_rc = vgpu_ctrl_nodata(cc, (uint32_t)(sizeof(vgpu_ctx_create_t) + 64u), VGPU_CMD_CTX_CREATE, cid, true);
    kfree(cc);
    if (cc_rc != 0) return 0u;

    vgpu_ctx_t *c = &s_ctxs[slot];
    memset(c, 0, sizeof(*c));
    c->active      = true;
    c->ctx_id      = cid;
    c->owner_pid   = owner_pid;
    c->next_obj_id = 1u;
    c->cur_prog    = 0xFFFFFFFFu;
    c->cur_point_size = 1.0f;
    c->cur_line_width = 1.0f;

    /* Create tiny 1x1 white fallback texture marked internal so callers cannot destroy it */
    ipo_gpu_res_desc_t td;
    memset(&td, 0, sizeof(td));
    td.struct_size = sizeof(td);
    td.kind        = IPO_GPU_RES_TEX_2D;
    td.format      = IPO_GPU_FMT_BGRA8;
    td.flags       = IPO_GPU_RES_FLAG_SAMPLER;
    td.width       = 1u;
    td.height      = 1u;
    uint32_t dtex = vgpu_res_create_unlocked(cid, owner_pid, &td);
    if (dtex) {
        uint32_t white = 0xFFFFFFFFu;
        vgpu_res_t *dr = vgpu_find_res(dtex, 0u, false);
        if (dr) {
            dr->is_internal = true;
            vgpu_res_upload_unlocked(cid, dr, 0u, 0u, 0u, 1u, 1u, 4u, &white, 4u);
            c->dummy_tex_res = dtex;
            c->dummy_tex_sview = virgl_ensure_sampler_view(c, dr);
        }
    }

    virgl_ensure_ve_std(c);
    virgl_flush(cid);
    return cid;
}

uint32_t virtio_gpu_ctx_create(uint32_t owner_pid, const char *debug_name) {
    if (!virtio_gpu_is_3d_available()) return 0u;
    vgpu_lock();
    uint32_t cid = vgpu_ctx_create_unlocked(owner_pid, debug_name);
    vgpu_unlock();
    return cid;
}

static void vgpu_destroy_ctx_unlocked(vgpu_ctx_t *c) {
    if (!c || !c->active) return;
    uint32_t cid = c->ctx_id;
    /* Flush and drain ALL in-flight GPU work BEFORE detaching/freeing resource backing DMA */
    virgl_flush(cid);
    vgpu_ctrl_drain_all();
    /* Destroy all resources owned by this context */
    for (uint32_t i = 0u; i < s_res_cap; i++) {
        if (s_ress[i].active && s_ress[i].ctx_id == cid) {
            vgpu_destroy_res_unlocked(&s_ress[i], false);
        }
    }
    virgl_flush(cid);
    vgpu_ctrl_drain_all();

    vgpu_ctrl_hdr_t cd;
    memset(&cd, 0, sizeof(cd));
    vgpu_ctrl_nodata(&cd, sizeof(cd), VGPU_CMD_CTX_DESTROY, cid, true);
    if (s_scanout_attached_ctx == cid) s_scanout_attached_ctx = 0u;
    if (s_scanout_slot_ctx[0] == cid) s_scanout_slot_ctx[0] = 0u;
    if (s_scanout_slot_ctx[1] == cid) s_scanout_slot_ctx[1] = 0u;
    if (c->cb_cache[0])   kfree(c->cb_cache[0]);
    if (c->cb_cache[1])   kfree(c->cb_cache[1]);
    if (c->vs_handles)    kfree(c->vs_handles);
    if (c->fs_handles)    kfree(c->fs_handles);
    if (c->blend_entries) kfree(c->blend_entries);
    if (c->dsa_entries)   kfree(c->dsa_entries);
    if (c->rs_entries)    kfree(c->rs_entries);
    if (c->samp_entries)  kfree(c->samp_entries);
    if (c->bound_tex_res)  kfree(c->bound_tex_res);
    if (c->bound_tex_lin)  kfree(c->bound_tex_lin);
    if (c->bound_tex_wrap) kfree(c->bound_tex_wrap);
    if (c->submit_dma_raw) kfree(c->submit_dma_raw);
    memset(c, 0, sizeof(*c));
}

int virtio_gpu_ctx_destroy(uint32_t ctx_id, uint32_t caller_pid) {
    if (!s_hw_detected || ctx_id == 0u) return -1;
    if (caller_pid != 0u && ctx_id == s_wm_gpu_ctx_id) return -1;
    vgpu_lock();
    vgpu_ctx_t *c = vgpu_find_ctx(ctx_id, caller_pid, true);
    if (!c) {
        vgpu_unlock();
        return -1;
    }
    vgpu_destroy_ctx_unlocked(c);
    vgpu_unlock();
    return 0;
}

static void vgpu_destroy_owner_locked(uint32_t owner_pid) {
    for (uint32_t i = 0u; i < s_ctx_cap; i++) {
        if (s_ctxs[i].active && s_ctxs[i].owner_pid == owner_pid) {
            vgpu_destroy_ctx_unlocked(&s_ctxs[i]);
        }
    }
    for (uint32_t i = 0u; i < s_res_cap; i++) {
        if (s_ress[i].active && s_ress[i].owner_pid == owner_pid) {
            vgpu_destroy_res_unlocked(&s_ress[i], true);
        }
    }
}

bool virtio_gpu_try_destroy_owner_resources(uint32_t owner_pid) {
    if (owner_pid == 0u) return true;
    vgpu_clear_pid_override(owner_pid);
    if (!s_hw_detected) return true;
    if (arch_irq_is_enabled() && process_get_current() != NULL) {
        vgpu_lock();
    } else if (!vgpu_trylock_bounded(8192u)) {
        return false;
    }
    vgpu_destroy_owner_locked(owner_pid);
    vgpu_unlock();
    return true;
}

void virtio_gpu_destroy_owner_resources(uint32_t owner_pid) {
    if (owner_pid == 0u) return;
    vgpu_clear_pid_override(owner_pid);
    if (!s_hw_detected) return;
    vgpu_lock();
    vgpu_destroy_owner_locked(owner_pid);
    vgpu_unlock();
}

uint32_t virtio_gpu_res_create(uint32_t ctx_id, uint32_t caller_pid,
                               const ipo_gpu_res_desc_t *desc) {
    if (!virtio_gpu_is_2d_available()) return 0u;
    vgpu_lock();
    if (ctx_id != 0u && !vgpu_find_ctx(ctx_id, caller_pid, true)) {
        vgpu_unlock();
        return 0u;
    }
    uint32_t rid = vgpu_res_create_unlocked(ctx_id, caller_pid, desc);
    vgpu_unlock();
    return rid;
}

int virtio_gpu_res_upload(uint32_t ctx_id, uint32_t caller_pid,
                          uint32_t res_id, uint32_t offset_bytes,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint32_t stride_bytes, const void *data, uint32_t byte_size) {
    if (!virtio_gpu_is_2d_available()) return -1;
    vgpu_lock();
    vgpu_res_t *r = vgpu_find_res(res_id, caller_pid, true);
    int rc = vgpu_res_upload_unlocked(ctx_id, r, offset_bytes, x, y, w, h, stride_bytes, data, byte_size);
    vgpu_unlock();
    return rc;
}

int virtio_gpu_res_destroy(uint32_t res_id, uint32_t caller_pid) {
    if (!s_hw_detected || res_id == 0u) return -1;
    vgpu_lock();
    vgpu_res_t *r = vgpu_find_res(res_id, caller_pid, true);
    if (!r) {
        vgpu_unlock();
        return -1;
    }
    vgpu_destroy_res_unlocked(r, true);
    vgpu_unlock();
    return 0;
}

/* =========================================================================
 * Batch Executor Helpers (Readback, Window Present, Blit, State & Draw)
 * ========================================================================= */
static int vgpu_readback_res(vgpu_ctx_t *ctx, vgpu_res_t *res,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             void *dst_ptr, uint32_t dst_stride, uint32_t caller_pid) {
    if (!ctx || !res || !res->backing || !dst_ptr || w == 0u || h == 0u) return -1;
    if (x > res->width || w > res->width - x || y > res->height || h > res->height - y) return -1;
    uint32_t bpp = vgpu_format_bpp_bytes(res->format);
    if (bpp == 0u || w > 0xFFFFFFFFu / bpp) return -1;
    uint32_t copy_bytes = w * bpp;
    uint32_t ds = dst_stride ? dst_stride : copy_bytes;
    if (ds < copy_bytes) return -1;
    if (h > 1u && (size_t)(h - 1u) > (SIZE_MAX - copy_bytes) / (size_t)ds) return -1;
    size_t total_bytes = (size_t)(h - 1u) * (size_t)ds + (size_t)copy_bytes;
    if (caller_pid != 0u && !ipo_syscall_user_buf_ok(dst_ptr, (ipo_size_t)total_bytes)) {
        return -1;
    }

    virgl_flush(ctx->ctx_id);

    vgpu_xfer_3d_t x3;
    memset(&x3, 0, sizeof(x3));
    x3.resource_id = res->res_id;
    x3.box.x = x; x3.box.y = y; x3.box.w = w; x3.box.h = h; x3.box.d = 1u;
    x3.offset = (uint64_t)y * res->stride_bytes + (uint64_t)x * bpp;
    x3.stride = res->stride_bytes;
    if (vgpu_ctrl_nodata(&x3, sizeof(x3), VGPU_CMD_XFER_FROM_HOST_3D, ctx->ctx_id, true) != 0) {
        return -1;
    }
    s_stat_readbacks++;

    for (uint32_t row = 0u; row < h; row++) {
        memcpy((uint8_t *)dst_ptr + (size_t)row * ds,
               (const uint8_t *)res->backing + (size_t)(y + row) * res->stride_bytes + (size_t)x * bpp,
               copy_bytes);
    }
    return 0;
}

static uint8_t       *s_present_staging = NULL;
static size_t         s_present_staging_cap = 0u;
static volatile int   s_present_staging_busy = 0;

static inline bool vgpu_try_acquire_staging(void) {
    return __atomic_exchange_n(&s_present_staging_busy, 1, __ATOMIC_ACQUIRE) == 0;
}

static inline void vgpu_release_staging(void) {
    __atomic_store_n(&s_present_staging_busy, 0, __ATOMIC_RELEASE);
}

static int vgpu_prepare_present_locked(vgpu_ctx_t *ctx, vgpu_res_t *res,
                                       uint32_t src_w, uint32_t src_h,
                                       ipo_gfx_surface_desc_t *out_surf, void **out_tmp,
                                       bool *out_used_staging) {
    if (out_used_staging) *out_used_staging = false;
    if (!ctx || !res || !res->backing || !out_surf || !out_tmp) return -1;
    uint32_t w = src_w ? src_w : res->width;
    uint32_t h = src_h ? src_h : res->height;
    if (w > res->width)  w = res->width;
    if (h > res->height) h = res->height;
    if (w == 0u || h == 0u) return -1;

    uint32_t fmt_id = 0u;
    if (res->format == IPO_GPU_FMT_BGRA8)        fmt_id = IPO_COLOR_FMT_ARGB8888;
    else if (res->format == IPO_GPU_FMT_BGRX8)   fmt_id = IPO_COLOR_FMT_XRGB8888;
    else if (res->format == IPO_GPU_FMT_RGBA8)   fmt_id = IPO_COLOR_FMT_RGBA8888;
    else if (res->format == IPO_GPU_FMT_RGBA16F) fmt_id = IPO_COLOR_FMT_RGBA16F;
    else if (res->format == IPO_GPU_FMT_RGBA32F) fmt_id = IPO_COLOR_FMT_RGBA32F;
    else return -1;

    uint32_t bpp = vgpu_format_bpp_bytes(res->format);
    size_t row_bytes = 0u, total_bytes = 0u;
    if (!ipo_size_mul_ok((size_t)w, (size_t)bpp, &row_bytes) ||
        !ipo_size_mul_ok(row_bytes, (size_t)h, &total_bytes)) {
        return -1;
    }

    /* Flush queued VirGL draws before reading back from host GPU (prevents stale/blank frames) */
    virgl_flush(ctx->ctx_id);

    vgpu_xfer_3d_t x3;
    memset(&x3, 0, sizeof(x3));
    x3.resource_id = res->res_id;
    x3.box.w = w; x3.box.h = h; x3.box.d = 1u;
    x3.stride = res->stride_bytes;
    if (vgpu_ctrl_nodata(&x3, sizeof(x3), VGPU_CMD_XFER_FROM_HOST_3D, ctx->ctx_id, true) != 0) {
        return -1;
    }
    s_stat_readbacks++;

    /* Reuse persistent staging buffer when uncontended; fall back to kmalloc under SMP contention */
    void *tmp = NULL;
    bool using_staging = vgpu_try_acquire_staging();
    if (using_staging && kgrow_array((void **)&s_present_staging, &s_present_staging_cap, total_bytes, 1u, total_bytes)) {
        tmp = s_present_staging;
        *out_tmp = NULL;
        if (out_used_staging) *out_used_staging = true;
    } else {
        if (using_staging) vgpu_release_staging();
        tmp = kmalloc(total_bytes);
        if (!tmp) return -1;
        *out_tmp = tmp;
    }
    if (res->stride_bytes == (uint32_t)row_bytes) {
        memcpy(tmp, res->backing, total_bytes);
    } else {
        for (uint32_t r = 0u; r < h; r++) {
            memcpy((uint8_t *)tmp + (size_t)r * row_bytes,
                   (const uint8_t *)res->backing + (size_t)r * res->stride_bytes,
                   row_bytes);
        }
    }

    memset(out_surf, 0, sizeof(*out_surf));
    out_surf->struct_size  = sizeof(*out_surf);
    out_surf->width        = w;
    out_surf->height       = h;
    out_surf->stride_bytes = (uint32_t)row_bytes;
    out_surf->format_id    = fmt_id;
    out_surf->tonemap_op   = IPO_TONEMAP_NONE;
    out_surf->exposure     = 1.0;
    out_surf->pixels       = tmp;
    return 0;
}

int virtio_gpu_present_res_to_window(uint32_t res_id, struct wm_window *win,
                                     int src_w, int src_h, uint32_t caller_pid) {
    if (!virtio_gpu_is_3d_available()) return -1;
    ipo_gfx_surface_desc_t surf;
    void *tmp = NULL;
    ipo_reg_t flags_unused = 0; (void)flags_unused;
    bool used_staging = false;
    vgpu_lock();
    vgpu_res_t *r = vgpu_find_res(res_id, caller_pid, true);
    vgpu_ctx_t *c = r ? vgpu_find_ctx(r->ctx_id, 0u, false) : NULL;
    int rc = vgpu_prepare_present_locked(c, r, (uint32_t)src_w, (uint32_t)src_h, &surf, &tmp, &used_staging);
    vgpu_unlock();
    if (rc != 0) return rc;
    if (win && wm_is_window_valid(win)) {
        rc = ipo_gfx_k_present_window(win, &surf);
    } else {
        rc = ipo_gfx_k_present_screen(&surf);
    }
    if (used_staging) vgpu_release_staging();
    kfree(tmp);
    return rc;
}

static void vgpu_exec_set_target(vgpu_ctx_t *ctx, uint32_t caller_pid,
                                 uint32_t color_res, uint32_t depth_res,
                                 uint32_t w, uint32_t h) {
    vgpu_res_t *cr = color_res ? vgpu_find_res_for_ctx(color_res, ctx->ctx_id, caller_pid, true) : NULL;
    vgpu_res_t *dr = depth_res ? vgpu_find_res_for_ctx(depth_res, ctx->ctx_id, caller_pid, true) : NULL;

    uint32_t cbuf_h = cr ? virgl_ensure_surface(ctx, cr) : 0u;
    uint32_t zbuf_h = dr ? virgl_ensure_surface(ctx, dr) : 0u;

    /* Shadow-only depth pass needs a dummy color attachment on strict GL hosts */
    if (!cbuf_h && zbuf_h && dr) {
        uint32_t dr_w = dr->width;
        uint32_t dr_h = dr->height;
        if (!ctx->dummy_depth_cbuf_res ||
            ctx->dummy_depth_cbuf_w < dr_w ||
            ctx->dummy_depth_cbuf_h < dr_h) {
            if (ctx->dummy_depth_cbuf_res) {
                vgpu_res_t *old_dr = vgpu_find_res(ctx->dummy_depth_cbuf_res, 0u, false);
                ctx->dummy_depth_cbuf_res = 0u;
                ctx->dummy_depth_cbuf_surf = 0u;
                if (old_dr) vgpu_destroy_res_unlocked(old_dr, true);
            }
            ipo_gpu_res_desc_t cd;
            memset(&cd, 0, sizeof(cd));
            cd.struct_size = sizeof(cd);
            cd.kind        = IPO_GPU_RES_COLOR_TARGET;
            cd.format      = IPO_GPU_FMT_BGRX8;
            cd.flags       = IPO_GPU_RES_FLAG_RENDER_TARGET;
            cd.width       = dr_w;
            cd.height      = dr_h;
            uint32_t new_dc = vgpu_res_create_unlocked(ctx->ctx_id, ctx->owner_pid, &cd);
            if (new_dc) {
                vgpu_res_t *dcr = vgpu_find_res(new_dc, 0u, false);
                if (dcr) {
                    dcr->is_internal = true;
                    ctx->dummy_depth_cbuf_res = new_dc;
                    ctx->dummy_depth_cbuf_surf = virgl_ensure_surface(ctx, dcr);
                    ctx->dummy_depth_cbuf_w = dr_w;
                    ctx->dummy_depth_cbuf_h = dr_h;
                }
            }
            /* Re-lookup cr/dr because vgpu_res_create_unlocked may have krealloc'd s_ress */
            cr = color_res ? vgpu_find_res_for_ctx(color_res, ctx->ctx_id, caller_pid, true) : NULL;
            dr = depth_res ? vgpu_find_res_for_ctx(depth_res, ctx->ctx_id, caller_pid, true) : NULL;
        }
        cbuf_h = ctx->dummy_depth_cbuf_surf;
    }

    if (cbuf_h != ctx->cur_fb_cbuf_h || zbuf_h != ctx->cur_fb_zbuf_h) {
        uint32_t nr_cb = cbuf_h ? 1u : 0u;
        uint32_t len = 2u + nr_cb;
        uint32_t *p = virgl_reserve(ctx->ctx_id, 1u + len);
        if (!p) return;
        p[0] = VIRGL_CMD0(VIRGL_CCMD_SET_FB_STATE, 0u, len);
        p[1] = nr_cb;
        p[2] = zbuf_h;
        if (nr_cb) p[3] = cbuf_h;
        ctx->cur_fb_cbuf_h = cbuf_h;
        ctx->cur_fb_zbuf_h = zbuf_h;
    }

    bool new_msaa = ((cr && cr->nr_samples > 1u) || (dr && dr->nr_samples > 1u));
    ctx->cur_color_res = color_res;
    ctx->cur_depth_res = depth_res;
    ctx->cur_fb_w = w ? w : (cr ? cr->width : (dr ? dr->width : 0u));
    ctx->cur_fb_h = h ? h : (cr ? cr->height : (dr ? dr->height : 0u));
    if (ctx->cur_fb_msaa != new_msaa) {
        ctx->cur_fb_msaa = new_msaa;
        uint32_t rsh = virgl_ensure_rs(ctx, ctx->cur_cull_mode, ctx->cur_front_ccw,
                                       ctx->cur_wireframe, ctx->scissor_enabled, ctx->cur_fb_msaa,
                                       ctx->cur_point_size, ctx->cur_line_width);
        if (rsh && rsh != ctx->cur_rs_h) {
            virgl_emit_bind_object(ctx->ctx_id, VIRGL_OBJ_RASTERIZER, rsh);
            ctx->cur_rs_h = rsh;
        }
    }

    /* Cache default VE binding (constant across draws) */
    uint32_t ve = virgl_ensure_ve_std(ctx);
    if (ve && ve != ctx->cur_ve_h) {
        virgl_emit_bind_object(ctx->ctx_id, VIRGL_OBJ_VERTEX_ELEMENTS, ve);
        ctx->cur_ve_h = ve;
    }
}

static void vgpu_exec_bind_tex(vgpu_ctx_t *ctx, uint32_t caller_pid,
                               uint32_t slot, uint32_t tex_res,
                               bool linear, bool repeat) {
    if (slot > 65530u) return;
    if (slot >= ctx->bound_tex_cap) {
        uint32_t ncap = ctx->bound_tex_cap ? ctx->bound_tex_cap : 4u;
        while (ncap <= slot) {
            if (ncap > UINT32_MAX / 2u) { ncap = slot + 1u; break; }
            ncap *= 2u;
        }
        if ((size_t)ncap > SIZE_MAX / sizeof(uint32_t)) return;
        uint32_t *nres  = (uint32_t *)krealloc(ctx->bound_tex_res, (size_t)ncap * sizeof(uint32_t));
        if (!nres) return;
        ctx->bound_tex_res = nres;
        uint8_t *nlin  = (uint8_t *)krealloc(ctx->bound_tex_lin, (size_t)ncap);
        if (!nlin) return;
        ctx->bound_tex_lin = nlin;
        uint8_t *nwrap = (uint8_t *)krealloc(ctx->bound_tex_wrap, (size_t)ncap);
        if (!nwrap) return;
        ctx->bound_tex_wrap = nwrap;
        memset(&ctx->bound_tex_res[ctx->bound_tex_cap], 0, (size_t)(ncap - ctx->bound_tex_cap) * sizeof(uint32_t));
        memset(&ctx->bound_tex_lin[ctx->bound_tex_cap], 0, (size_t)(ncap - ctx->bound_tex_cap));
        memset(&ctx->bound_tex_wrap[ctx->bound_tex_cap], 0, (size_t)(ncap - ctx->bound_tex_cap));
        ctx->bound_tex_cap = ncap;
    }

    uint32_t sv = ctx->dummy_tex_sview;
    if (tex_res != 0u) {
        vgpu_res_t *tr = vgpu_find_res_for_ctx(tex_res, ctx->ctx_id, caller_pid, true);
        if (tr && tr->nr_samples <= 1u) {
            uint32_t v = virgl_ensure_sampler_view(ctx, tr);
            if (v) sv = v;
        }
    }
    uint8_t lin_b = linear ? 1u : 0u;
    uint8_t wrap_b = repeat ? 1u : 0u;
    if (ctx->bound_tex_res[slot] != sv) {
        ctx->bound_tex_res[slot] = sv;
        ctx->sview_dirty = true;
    }
    if (ctx->bound_tex_lin[slot] != lin_b || ctx->bound_tex_wrap[slot] != wrap_b) {
        ctx->bound_tex_lin[slot] = lin_b;
        ctx->bound_tex_wrap[slot] = wrap_b;
        ctx->samp_dirty = true;
    }
    if (slot + 1u > ctx->bound_tex_count) {
        ctx->bound_tex_count = slot + 1u;
        ctx->sview_dirty = true;
        ctx->samp_dirty = true;
    }

    uint32_t cnt = ctx->bound_tex_count ? ctx->bound_tex_count : 1u;
    if (cnt > 65533u) cnt = 65533u;

    if (ctx->sview_dirty) {
        uint32_t *p = virgl_reserve(ctx->ctx_id, 3u + cnt);
        if (p) {
            p[0] = VIRGL_CMD0(VIRGL_CCMD_SET_SAMPLER_VIEWS, 0u, 2u + cnt);
            p[1] = PIPE_SHADER_FRAGMENT;
            p[2] = 0u;
            for (uint32_t s = 0u; s < cnt; s++) {
                p[3u + s] = ctx->bound_tex_res[s] ? ctx->bound_tex_res[s] : ctx->dummy_tex_sview;
            }
            ctx->sview_dirty = false;
        }
    }
    if (ctx->samp_dirty) {
        /* Resolve/create ALL sampler state objects BEFORE reserving BIND_SAMPLER_STATES
         * so nested virgl_reserve() calls cannot flush/invalidate our command pointer or
         * emit CREATE_OBJECT after BIND_SAMPLER_STATES. */
        uint32_t *sh_tmp = (uint32_t *)kmalloc((size_t)cnt * sizeof(uint32_t));
        if (sh_tmp) {
            for (uint32_t s = 0u; s < cnt; s++) {
                sh_tmp[s] = virgl_ensure_sampler_state(ctx, ctx->bound_tex_lin[s] != 0u, ctx->bound_tex_wrap[s] != 0u);
            }
            uint32_t *ps = virgl_reserve(ctx->ctx_id, 3u + cnt);
            if (ps) {
                ps[0] = VIRGL_CMD0(VIRGL_CCMD_BIND_SAMPLER_STATES, 0u, 2u + cnt);
                ps[1] = PIPE_SHADER_FRAGMENT;
                ps[2] = 0u;
                memcpy(&ps[3], sh_tmp, (size_t)cnt * sizeof(uint32_t));
                ctx->samp_dirty = false;
            }
            kfree(sh_tmp);
        } else {
            s_stat_oom_fallbacks++;
        }
    }
}

int virtio_gpu_submit_batch(const ipo_gpu_batch_desc_t *batch, uint32_t caller_pid) {
    if (!virtio_gpu_is_3d_available() || !batch || !batch->cmds || batch->cmd_count == 0u) {
        return -1;
    }

    vgpu_lock();
    vgpu_ctx_t *ctx = vgpu_find_ctx(batch->ctx_id, caller_pid, true);
    if (!ctx) {
        vgpu_unlock();
        return -1;
    }

    bool need_unlock = true;
    int rc = 0;
    for (uint32_t ci = 0u; ci < batch->cmd_count && rc == 0; ci++) {
        const ipo_gpu_cmd_t *c = &batch->cmds[ci];
        switch (c->op) {
            case IPO_GPU_CMD_NOP:
                break;

            case IPO_GPU_CMD_SET_TARGET:
                vgpu_exec_set_target(ctx, caller_pid, c->u.target.color_res, c->u.target.depth_res,
                                     c->u.target.width, c->u.target.height);
                if (!ctx->bound_tex_res || ctx->bound_tex_count == 0u || !ctx->bound_tex_res[0]) {
                    vgpu_exec_bind_tex(ctx, caller_pid, 0u, 0u, true, false);
                }
                break;

            case IPO_GPU_CMD_CLEAR: {
                uint32_t mask = 0u;
                if (c->u.clear.mask & IPO_GPU_CLEAR_COLOR) mask |= PIPE_CLEAR_COLOR0;
                if (c->u.clear.mask & IPO_GPU_CLEAR_DEPTH) mask |= PIPE_CLEAR_DEPTH;
                uint32_t *p = virgl_reserve(ctx->ctx_id, 9u);
                if (!p) { rc = -1; break; }
                double d = (double)c->u.clear.depth;
                uint64_t bits_d = 0ULL;
                memcpy(&bits_d, &d, sizeof(double));
                p[0] = VIRGL_CMD0(VIRGL_CCMD_CLEAR, 0u, 8u);
                p[1] = mask;
                p[2] = vgpu_f2u(c->u.clear.r);
                p[3] = vgpu_f2u(c->u.clear.g);
                p[4] = vgpu_f2u(c->u.clear.b);
                p[5] = vgpu_f2u(c->u.clear.a);
                p[6] = (uint32_t)(bits_d & 0xFFFFFFFFULL);
                p[7] = (uint32_t)(bits_d >> 32);
                p[8] = 0u;
                break;
            }

            case IPO_GPU_CMD_SET_VIEWPORT: {
                /* Flip Y scale so top-down surface rows match FBO readout cleanly */
                float w = c->u.viewport.w;
                float h = c->u.viewport.h;
                uint32_t vp[6] = {
                    vgpu_f2u(0.5f * w),
                    vgpu_f2u(-0.5f * h),
                    vgpu_f2u(0.5f * (c->u.viewport.zfar - c->u.viewport.znear)),
                    vgpu_f2u(c->u.viewport.x + 0.5f * w),
                    vgpu_f2u(c->u.viewport.y + 0.5f * h),
                    vgpu_f2u(0.5f * (c->u.viewport.zfar + c->u.viewport.znear))
                };
                if (!ctx->vp_valid || memcmp(ctx->cur_vp, vp, sizeof(vp)) != 0) {
                    uint32_t *p = virgl_reserve(ctx->ctx_id, 8u);
                    if (!p) { rc = -1; break; }
                    p[0] = VIRGL_CMD0(VIRGL_CCMD_SET_VIEWPORT_STATE, 0u, 7u);
                    p[1] = 0u;
                    memcpy(&p[2], vp, sizeof(vp));
                    memcpy(ctx->cur_vp, vp, sizeof(vp));
                    ctx->vp_valid = true;
                }
                break;
            }

            case IPO_GPU_CMD_SET_SCISSOR: {
                bool sc_en = (c->u.scissor.enable != 0u);
                if (ctx->scissor_enabled != sc_en) {
                    ctx->scissor_enabled = sc_en;
                    uint32_t rsh = virgl_ensure_rs(ctx, ctx->cur_cull_mode, ctx->cur_front_ccw,
                                                   ctx->cur_wireframe, ctx->scissor_enabled, ctx->cur_fb_msaa,
                                                   ctx->cur_point_size, ctx->cur_line_width);
                    if (rsh && rsh != ctx->cur_rs_h) {
                        virgl_emit_bind_object(ctx->ctx_id, VIRGL_OBJ_RASTERIZER, rsh);
                        ctx->cur_rs_h = rsh;
                    }
                }
                if (sc_en) {
                    int64_t x0 = (int64_t)c->u.scissor.x;
                    int64_t y0 = (int64_t)c->u.scissor.y;
                    int64_t x1 = x0 + (int64_t)c->u.scissor.w;
                    int64_t y1 = y0 + (int64_t)c->u.scissor.h;
                    if (x0 < 0) x0 = 0;
                    if (x0 > 65535) x0 = 65535;
                    if (y0 < 0) y0 = 0;
                    if (y0 > 65535) y0 = 65535;
                    if (x1 < x0) x1 = x0;
                    if (x1 > 65535) x1 = 65535;
                    if (y1 < y0) y1 = y0;
                    if (y1 > 65535) y1 = 65535;
                    uint32_t sc0 = ((uint32_t)x0 & 0xFFFFu) | (((uint32_t)y0 & 0xFFFFu) << 16);
                    uint32_t sc1 = ((uint32_t)x1 & 0xFFFFu) | (((uint32_t)y1 & 0xFFFFu) << 16);
                    if (!ctx->sc_valid || ctx->cur_sc_x0y0 != sc0 || ctx->cur_sc_x1y1 != sc1) {
                        uint32_t *p = virgl_reserve(ctx->ctx_id, 4u);
                        if (!p) { rc = -1; break; }
                        p[0] = VIRGL_CMD0(VIRGL_CCMD_SET_SCISSOR_STATE, 0u, 3u);
                        p[1] = 0u;
                        p[2] = sc0;
                        p[3] = sc1;
                        ctx->cur_sc_x0y0 = sc0;
                        ctx->cur_sc_x1y1 = sc1;
                        ctx->sc_valid = true;
                    }
                }
                break;
            }

            case IPO_GPU_CMD_SET_PIPELINE: {
                if (!virgl_ensure_program(ctx, c->u.pipeline.program)) { rc = -1; break; }
                if (ctx->cur_prog != c->u.pipeline.program) {
                    virgl_emit_bind_shader(ctx->ctx_id, ctx->vs_handles[c->u.pipeline.program], PIPE_SHADER_VERTEX);
                    virgl_emit_bind_shader(ctx->ctx_id, ctx->fs_handles[c->u.pipeline.program], PIPE_SHADER_FRAGMENT);
                    ctx->cur_prog = c->u.pipeline.program;
                }
                uint32_t bh = virgl_ensure_blend(ctx, c->u.pipeline.blend_mode,
                                                 c->u.pipeline.blend_eq,
                                                 c->u.pipeline.blend_src,
                                                 c->u.pipeline.blend_dst);
                uint32_t dh = virgl_ensure_dsa(ctx, c->u.pipeline.depth_test != 0u,
                                               c->u.pipeline.depth_write != 0u, c->u.pipeline.depth_func);
                ctx->cur_cull_mode  = c->u.pipeline.cull_mode;
                ctx->cur_front_ccw  = (c->u.pipeline.front_ccw != 0u);
                ctx->cur_wireframe  = (c->u.pipeline.wireframe != 0u);
                ctx->cur_point_size = (c->u.pipeline.point_size > 0.0f) ? c->u.pipeline.point_size : 1.0f;
                ctx->cur_line_width = (c->u.pipeline.line_width > 0.0f) ? c->u.pipeline.line_width : 1.0f;
                uint32_t rsh = virgl_ensure_rs(ctx, ctx->cur_cull_mode, ctx->cur_front_ccw,
                                               ctx->cur_wireframe, ctx->scissor_enabled, ctx->cur_fb_msaa,
                                               ctx->cur_point_size, ctx->cur_line_width);
                if (bh && bh != ctx->cur_blend_h) {
                    virgl_emit_bind_object(ctx->ctx_id, VIRGL_OBJ_BLEND, bh);
                    ctx->cur_blend_h = bh;
                }
                if (dh && dh != ctx->cur_dsa_h) {
                    virgl_emit_bind_object(ctx->ctx_id, VIRGL_OBJ_DSA, dh);
                    ctx->cur_dsa_h = dh;
                }
                if (rsh && rsh != ctx->cur_rs_h) {
                    virgl_emit_bind_object(ctx->ctx_id, VIRGL_OBJ_RASTERIZER, rsh);
                    ctx->cur_rs_h = rsh;
                }
                break;
            }

            case IPO_GPU_CMD_SET_CONSTANTS: {
                if (!batch->const_blob || c->u.constants.float_count == 0u ||
                    c->u.constants.float_count > (UINT32_MAX / 4u) ||
                    c->u.constants.blob_offset_bytes > batch->const_blob_bytes ||
                    c->u.constants.float_count * 4u > batch->const_blob_bytes - c->u.constants.blob_offset_bytes) {
                    rc = -1; break;
                }
                uint32_t stage = (c->u.constants.shader_stage == 1u) ? PIPE_SHADER_FRAGMENT : PIPE_SHADER_VERTEX;
                uint32_t nf = c->u.constants.float_count;
                /* Pad constant buffer up to shader's declared CONST count so host glUniform4uiv never reads past allocation */
                uint32_t pad_nf = nf;
                if (stage == PIPE_SHADER_FRAGMENT) {
                    if (ctx->cur_prog == IPO_GPU_PROG_STD3D && pad_nf < 156u) pad_nf = 156u;
                    else if (ctx->cur_prog == IPO_GPU_PROG_PBR3D && pad_nf < 92u) pad_nf = 92u;
                    else if (ctx->cur_prog == IPO_GPU_PROG_TONEMAP && pad_nf < 8u) pad_nf = 8u;
                    else if ((ctx->cur_prog == IPO_GPU_PROG_BLOOM_EXTRACT ||
                              ctx->cur_prog == IPO_GPU_PROG_BLOOM_BLUR) && pad_nf < 4u) pad_nf = 4u;
                } else {
                    if (ctx->cur_prog == IPO_GPU_PROG_PBR3D && pad_nf < 60u) pad_nf = 60u;
                    else if (ctx->cur_prog == IPO_GPU_PROG_STD3D && pad_nf < 48u) pad_nf = 48u;
                }
                if (pad_nf > 65533u) { rc = -1; break; }
                /* Skip redundant constant-buffer uploads via per-stage shadow memcmp */
                const uint32_t si = (stage == PIPE_SHADER_FRAGMENT) ? 1u : 0u;
                const void *src_cb = (const uint8_t *)batch->const_blob + c->u.constants.blob_offset_bytes;
                if (ctx->cb_cache[si] && ctx->cb_cache_len[si] == pad_nf &&
                    memcmp(ctx->cb_cache[si], src_cb, nf * 4u) == 0 &&
                    !(stage == PIPE_SHADER_VERTEX && ctx->cur_prog == IPO_GPU_PROG_PBR3D && nf < 60u)) {
                    bool tail_zero = true;
                    for (uint32_t ti = nf; ti < pad_nf; ti++) {
                        if (ctx->cb_cache[si][ti] != 0u) { tail_zero = false; break; }
                    }
                    if (tail_zero) break;
                }
                uint32_t *p = virgl_reserve(ctx->ctx_id, 3u + pad_nf);
                if (!p) { rc = -1; break; }
                p[0] = VIRGL_CMD0(VIRGL_CCMD_SET_CONSTANT_BUFFER, 0u, 2u + pad_nf);
                p[1] = stage;
                p[2] = 0u;
                memcpy(&p[3], src_cb, nf * 4u);
                if (pad_nf > nf) {
                    memset(&p[3u + nf], 0, (pad_nf - nf) * 4u);
                }
                /* If a caller uploads only 48 floats to VS_PBR3D (MVP, Model, LightVP),
                 * synthesize inverse-transpose Model 3x3 normal matrix into CONST[12..14]. */
                if (stage == PIPE_SHADER_VERTEX && ctx->cur_prog == IPO_GPU_PROG_PBR3D && nf < 60u) {
                    float *dst = (float *)&p[3];
                    float nm0 = 1.0f, nm1 = 0.0f, nm2  = 0.0f;
                    float nm4 = 0.0f, nm5 = 1.0f, nm6  = 0.0f;
                    float nm8 = 0.0f, nm9 = 0.0f, nm10 = 1.0f;
                    if (nf >= 27u) {
                        float a = dst[16], b = dst[17], c0 = dst[18];
                        float d = dst[20], e = dst[21], f0 = dst[22];
                        float g = dst[24], h = dst[25], k = dst[26];
                        float c00 = e * k - f0 * h, c01 = f0 * g - d * k, c02 = d * h - e * g;
                        float c10 = c0 * h - b * k, c11 = a * k - c0 * g, c12 = b * g - a * h;
                        float c20 = b * f0 - c0 * e, c21 = c0 * d - a * f0, c22 = a * e - b * d;
                        float det = a * c00 + b * c01 + c0 * c02;
                        if (det > 1e-8f || det < -1e-8f) {
                            float inv = 1.0f / det;
                            nm0 = c00 * inv; nm1 = c01 * inv; nm2  = c02 * inv;
                            nm4 = c10 * inv; nm5 = c11 * inv; nm6  = c12 * inv;
                            nm8 = c20 * inv; nm9 = c21 * inv; nm10 = c22 * inv;
                        }
                    }
                    if (nf <= 48u) dst[48] = nm0;
                    if (nf <= 49u) dst[49] = nm1;
                    if (nf <= 50u) dst[50] = nm2;
                    if (nf <= 51u) dst[51] = 0.0f;
                    if (nf <= 52u) dst[52] = nm4;
                    if (nf <= 53u) dst[53] = nm5;
                    if (nf <= 54u) dst[54] = nm6;
                    if (nf <= 55u) dst[55] = 0.0f;
                    if (nf <= 56u) dst[56] = nm8;
                    if (nf <= 57u) dst[57] = nm9;
                    if (nf <= 58u) dst[58] = nm10;
                    if (nf <= 59u) dst[59] = 0.0f;
                }
                if (pad_nf <= ctx->cb_cache_cap[si] ||
                    kgrow_array((void **)&ctx->cb_cache[si], &ctx->cb_cache_cap[si],
                                (size_t)pad_nf, sizeof(uint32_t), (size_t)pad_nf)) {
                    memcpy(ctx->cb_cache[si], &p[3], (size_t)pad_nf * sizeof(uint32_t));
                    ctx->cb_cache_len[si] = pad_nf;
                }
                break;
            }

            case IPO_GPU_CMD_BIND_TEXTURE:
                vgpu_exec_bind_tex(ctx, caller_pid, c->u.bind_tex.slot, c->u.bind_tex.tex_res,
                                   c->u.bind_tex.filter_linear != 0u, c->u.bind_tex.wrap_repeat != 0u);
                break;

            case IPO_GPU_CMD_DRAW: {
                vgpu_res_t *vbo = vgpu_find_res_for_ctx(c->u.draw.vbo_res, ctx->ctx_id, caller_pid, true);
                if (!vbo || vbo->kind != IPO_GPU_RES_VERTEX_BUF || c->u.draw.count == 0u) { rc = -1; break; }
                uint32_t vb_stride = (uint32_t)sizeof(ipo_gpu_vertex_t);
                uint64_t v_end = (uint64_t)c->u.draw.vbo_offset_bytes + (uint64_t)c->u.draw.count * (uint64_t)vb_stride;
                if (c->u.draw.ibo_res == 0u && v_end > (uint64_t)vbo->byte_size) { rc = -1; break; }
                if (c->u.draw.vbo_offset_bytes >= vbo->byte_size) { rc = -1; break; }
                if (ctx->cur_vb_res != vbo->res_id ||
                    ctx->cur_vb_off != c->u.draw.vbo_offset_bytes ||
                    ctx->cur_vb_stride != vb_stride) {
                    uint32_t *pv = virgl_reserve(ctx->ctx_id, 4u);
                    if (!pv) { rc = -1; break; }
                    pv[0] = VIRGL_CMD0(VIRGL_CCMD_SET_VERTEX_BUFFERS, 0u, 3u);
                    pv[1] = vb_stride;
                    pv[2] = c->u.draw.vbo_offset_bytes;
                    pv[3] = vbo->res_id;
                    ctx->cur_vb_res = vbo->res_id;
                    ctx->cur_vb_off = c->u.draw.vbo_offset_bytes;
                    ctx->cur_vb_stride = vb_stride;
                }

                uint32_t indexed = 0u;
                if (c->u.draw.ibo_res != 0u && (c->u.draw.index_size == 2u || c->u.draw.index_size == 4u)) {
                    vgpu_res_t *ibo = vgpu_find_res_for_ctx(c->u.draw.ibo_res, ctx->ctx_id, caller_pid, true);
                    if (!ibo || ibo->kind != IPO_GPU_RES_INDEX_BUF) { rc = -1; break; }
                    uint64_t i_end = (uint64_t)c->u.draw.ibo_offset_bytes +
                                     ((uint64_t)c->u.draw.start + (uint64_t)c->u.draw.count) * (uint64_t)c->u.draw.index_size;
                    if (i_end > (uint64_t)ibo->byte_size) { rc = -1; break; }
                    if (ctx->cur_ib_res != ibo->res_id ||
                        ctx->cur_ib_size != c->u.draw.index_size ||
                        ctx->cur_ib_off != c->u.draw.ibo_offset_bytes) {
                        uint32_t *pi = virgl_reserve(ctx->ctx_id, 4u);
                        if (!pi) { rc = -1; break; }
                        pi[0] = VIRGL_CMD0(VIRGL_CCMD_SET_INDEX_BUFFER, 0u, 3u);
                        pi[1] = ibo->res_id;
                        pi[2] = c->u.draw.index_size;
                        pi[3] = c->u.draw.ibo_offset_bytes;
                        ctx->cur_ib_res = ibo->res_id;
                        ctx->cur_ib_size = c->u.draw.index_size;
                        ctx->cur_ib_off = c->u.draw.ibo_offset_bytes;
                    }
                    indexed = 1u;
                }

                uint32_t *pd = virgl_reserve(ctx->ctx_id, 13u);
                if (!pd) { rc = -1; break; }
                pd[0]  = VIRGL_CMD0(VIRGL_CCMD_DRAW_VBO, 0u, 12u);
                pd[1]  = c->u.draw.start;
                pd[2]  = c->u.draw.count;
                pd[3]  = c->u.draw.prim_mode;
                pd[4]  = indexed;
                pd[5]  = 1u; /* instance_count */
                pd[6]  = 0u; /* index_bias */
                pd[7]  = 0u; /* start_instance */
                pd[8]  = 0u; /* primitive_restart */
                pd[9]  = 0u; /* restart_index */
                pd[10] = 0u; /* min_index */
                pd[11] = 0xFFFFFFFFu; /* max_index */
                pd[12] = 0u;
                s_stat_draws++;
                break;
            }

            case IPO_GPU_CMD_BLIT: {
                vgpu_res_t *dr = vgpu_find_res_for_ctx(c->u.blit.dst_res, ctx->ctx_id, caller_pid, true);
                vgpu_res_t *sr = vgpu_find_res_for_ctx(c->u.blit.src_res, ctx->ctx_id, caller_pid, true);
                if (!dr || !sr) { rc = -1; break; }
                if (c->u.blit.dst_x < 0 || c->u.blit.dst_y < 0 || c->u.blit.dst_w <= 0 || c->u.blit.dst_h <= 0 ||
                    c->u.blit.src_x < 0 || c->u.blit.src_y < 0 || c->u.blit.src_w <= 0 || c->u.blit.src_h <= 0 ||
                    (uint64_t)c->u.blit.dst_x + (uint64_t)c->u.blit.dst_w > (uint64_t)dr->width ||
                    (uint64_t)c->u.blit.dst_y + (uint64_t)c->u.blit.dst_h > (uint64_t)dr->height ||
                    (uint64_t)c->u.blit.src_x + (uint64_t)c->u.blit.src_w > (uint64_t)sr->width ||
                    (uint64_t)c->u.blit.src_y + (uint64_t)c->u.blit.src_h > (uint64_t)sr->height) {
                    rc = -1;
                    break;
                }
                uint32_t *pb = virgl_reserve(ctx->ctx_id, 22u);
                if (!pb) { rc = -1; break; }
                uint32_t filt = c->u.blit.filter_linear ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
                pb[0]  = VIRGL_CMD0(VIRGL_CCMD_BLIT, 0u, 21u);
                pb[1]  = 0xFu | (filt << 8) | ((c->u.blit.alpha_blend ? 1u : 0u) << 12);
                pb[2]  = 0u;
                pb[3]  = 0u;
                pb[4]  = dr->res_id; pb[5]  = 0u; pb[6]  = dr->virgl_fmt;
                pb[7]  = (uint32_t)c->u.blit.dst_x; pb[8]  = (uint32_t)c->u.blit.dst_y; pb[9]  = 0u;
                pb[10] = (uint32_t)c->u.blit.dst_w; pb[11] = (uint32_t)c->u.blit.dst_h; pb[12] = 1u;
                pb[13] = sr->res_id; pb[14] = 0u; pb[15] = sr->virgl_fmt;
                pb[16] = (uint32_t)c->u.blit.src_x; pb[17] = (uint32_t)c->u.blit.src_y; pb[18] = 0u;
                pb[19] = (uint32_t)c->u.blit.src_w; pb[20] = (uint32_t)c->u.blit.src_h; pb[21] = 1u;
                s_stat_blits++;
                break;
            }

            case IPO_GPU_CMD_READBACK: {
                vgpu_res_t *r = vgpu_find_res_for_ctx(c->u.readback.res_id, ctx->ctx_id, caller_pid, true);
                rc = vgpu_readback_res(ctx, r, c->u.readback.x, c->u.readback.y,
                                       c->u.readback.w, c->u.readback.h,
                                       (void *)(uintptr_t)c->u.readback.dst_user_ptr,
                                       c->u.readback.dst_stride_bytes, caller_pid);
                break;
            }

            case IPO_GPU_CMD_PRESENT_WINDOW:
            case IPO_GPU_CMD_PRESENT_SCREEN: {
                bool is_scr = (c->op == IPO_GPU_CMD_PRESENT_SCREEN);
                wm_window_t *w = is_scr ? NULL : (wm_window_t *)(uintptr_t)c->u.present.wm_window_ptr;
                if (!is_scr && !w) {
                    rc = -1;
                    break;
                }
                vgpu_res_t *r = vgpu_find_res_for_ctx(c->u.present.res_id, ctx->ctx_id, caller_pid, true);
                if (!r) { rc = -1; break; }
                uint32_t sw = c->u.present.src_w ? c->u.present.src_w : r->width;
                uint32_t sh = c->u.present.src_h ? c->u.present.src_h : r->height;
                if (sw > r->width)  sw = r->width;
                if (sh > r->height) sh = r->height;
                /* Direct GPU->GPU 3D scanout blit for fullscreen VirGL presents (zero CPU readback!) */
                if (is_scr && s_virgl_ready && s_primary_scanout && !s_force_cpu_fallback &&
                    r->nr_samples <= 1u &&
                    (r->format == IPO_GPU_FMT_BGRX8 || r->format == IPO_GPU_FMT_BGRA8 || r->format == IPO_GPU_FMT_RGBA8)) {
                    if (s_scanout_res_id != 0u && s_scanout_is_3d &&
                        s_scanout_w == (int)sw && s_scanout_h == (int)sh) {
                        if (s_scanout_attached_ctx != ctx->ctx_id) {
                            vgpu_ctx_res_t cr;
                            cr.resource_id = s_scanout_res_id;
                            if (vgpu_ctrl_nodata(&cr, sizeof(cr), VGPU_CMD_CTX_ATTACH_RES, ctx->ctx_id, false) == 0) {
                                s_scanout_attached_ctx = ctx->ctx_id;
                            }
                        }
                        if (s_scanout_attached_ctx == ctx->ctx_id) {
                            uint32_t *pb = virgl_reserve(ctx->ctx_id, 22u);
                            if (pb) {
                                pb[0]  = VIRGL_CMD0(VIRGL_CCMD_BLIT, 0u, 21u);
                                pb[1]  = 0xFu | (PIPE_TEX_FILTER_NEAREST << 8);
                                pb[2]  = 0u; pb[3] = 0u;
                                pb[4]  = s_scanout_res_id; pb[5] = 0u; pb[6] = VIRGL_FORMAT_B8G8R8X8_UNORM;
                                pb[7]  = 0u; pb[8] = 0u; pb[9] = 0u;
                                pb[10] = sw; pb[11] = sh; pb[12] = 1u;
                                pb[13] = r->res_id; pb[14] = 0u; pb[15] = r->virgl_fmt;
                                pb[16] = 0u; pb[17] = 0u; pb[18] = 0u;
                                pb[19] = sw; pb[20] = sh; pb[21] = 1u;
                                virgl_flush(ctx->ctx_id);
                                vgpu_res_flush_t fl;
                                memset(&fl, 0, sizeof(fl));
                                fl.resource_id = s_scanout_res_id;
                                fl.r.width = sw; fl.r.height = sh;
                                vgpu_ctrl_nodata_async(&fl, sizeof(fl), VGPU_CMD_RES_FLUSH, 0u);
                                s_stat_blits++;
                                s_stat_flushes++;
                                break;
                            }
                        }
                    }
                }
                /* Zero-readback windowed VirGL-3D path: GPU->GPU blit into WM window's private 3D resource */
                if (!is_scr && s_virgl_ready && s_primary_scanout && !s_force_cpu_fallback &&
                    s_wm_gpu_ctx_id != 0u && r->nr_samples <= 1u &&
                    (r->format == IPO_GPU_FMT_BGRX8 || r->format == IPO_GPU_FMT_BGRA8 || r->format == IPO_GPU_FMT_RGBA8)) {
                    uint32_t win_res_id = 0u;
                    bool own_ok = false;
                    vgpu_unlock();
                    extern void wm_ext_lock(void);
                    extern void wm_ext_unlock(void);
                    wm_ext_lock();
                    own_ok = (wm_is_window_valid(w) && wm_window_owned_by_pid(w, caller_pid));
                    if (own_ok) {
                        vgpu_lock();
                        ctx = vgpu_find_ctx(batch->ctx_id, caller_pid, true);
                        r = ctx ? vgpu_find_res_for_ctx(c->u.present.res_id, ctx->ctx_id, caller_pid, true) : NULL;
                        if (ctx && r) {
                            win_res_id = w->gpu_res_id;
                            if (!w->gpu_res_valid || win_res_id == 0u ||
                                w->gpu_w != sw || w->gpu_h != sh || w->gpu_fmt != r->virgl_fmt) {
                                if (win_res_id != 0u) {
                                    vgpu_res_t *oldw = vgpu_find_res(win_res_id, 0u, false);
                                    if (oldw) vgpu_destroy_res_unlocked(oldw, true);
                                    w->gpu_res_id = 0u;
                                    w->gpu_res_valid = false;
                                    win_res_id = 0u;
                                }
                                ipo_gpu_res_desc_t wd;
                                memset(&wd, 0, sizeof(wd));
                                wd.struct_size = sizeof(wd);
                                wd.kind        = IPO_GPU_RES_COLOR_TARGET;
                                wd.format      = r->format;
                                wd.flags       = IPO_GPU_RES_FLAG_RENDER_TARGET | IPO_GPU_RES_FLAG_SAMPLER;
                                wd.width       = sw;
                                wd.height      = sh;
                                uint32_t new_wr = vgpu_res_create_unlocked(s_wm_gpu_ctx_id, 0u, &wd);
                                if (new_wr) {
                                    vgpu_res_t *nw = vgpu_find_res(new_wr, 0u, false);
                                    if (nw) nw->is_internal = true;
                                    w->gpu_res_id = new_wr;
                                    w->gpu_ctx_id = s_wm_gpu_ctx_id;
                                    w->gpu_w = sw;
                                    w->gpu_h = sh;
                                    w->gpu_fmt = r->virgl_fmt;
                                    w->gpu_res_valid = true;
                                    win_res_id = new_wr;
                                }
                                /* Re-lookup r after vgpu_res_create_unlocked */
                                r = vgpu_find_res_for_ctx(c->u.present.res_id, ctx->ctx_id, caller_pid, true);
                            }
                            if (win_res_id != 0u && r) {
                                vgpu_ctx_res_t att;
                                att.resource_id = win_res_id;
                                if (vgpu_ctrl_nodata(&att, sizeof(att), VGPU_CMD_CTX_ATTACH_RES, ctx->ctx_id, false) == 0) {
                                    uint32_t *pb = virgl_reserve(ctx->ctx_id, 22u);
                                    if (pb) {
                                        pb[0]  = VIRGL_CMD0(VIRGL_CCMD_BLIT, 0u, 21u);
                                        pb[1]  = 0xFu | (PIPE_TEX_FILTER_NEAREST << 8);
                                        pb[2]  = 0u; pb[3] = 0u;
                                        pb[4]  = win_res_id; pb[5] = 0u; pb[6] = w->gpu_fmt;
                                        pb[7]  = 0u; pb[8] = 0u; pb[9] = 0u;
                                        pb[10] = sw; pb[11] = sh; pb[12] = 1u;
                                        pb[13] = r->res_id; pb[14] = 0u; pb[15] = r->virgl_fmt;
                                        pb[16] = 0u; pb[17] = 0u; pb[18] = 0u;
                                        pb[19] = sw; pb[20] = sh; pb[21] = 1u;
                                        virgl_flush(ctx->ctx_id);
                                        w->gpu_dirty = true;
                                        w->dirty = true;
                                        s_stat_blits++;
                                        wm_ext_unlock();
                                        if (ci + 1u >= batch->cmd_count) need_unlock = true;
                                        break;
                                    }
                                }
                            }
                        }
                        wm_ext_unlock();
                        if (ctx && r) {
                            /* fall through to readback under vgpu_lock */
                        } else {
                            rc = -1;
                            need_unlock = true;
                            break;
                        }
                    } else {
                        wm_ext_unlock();
                        rc = -1;
                        need_unlock = false;
                        break;
                    }
                }
                ipo_gfx_surface_desc_t surf;
                void *tmp = NULL;
                bool used_staging = false;
                rc = vgpu_prepare_present_locked(ctx, r, sw, sh, &surf, &tmp, &used_staging);
                if (rc != 0) break;

                /* Release s_gpu_lock before acquiring wm_lock (via wm_is_window_valid /
                 * present helpers) to maintain strict lock order wm_lock -> s_gpu_lock. */
                vgpu_unlock();
                if (!is_scr && (!wm_is_window_valid(w) || !wm_window_owned_by_pid(w, caller_pid))) {
                    rc = -1;
                } else {
                    rc = is_scr ? ipo_gfx_k_present_screen(&surf) : ipo_gfx_k_present_window(w, &surf);
                }
                if (used_staging) vgpu_release_staging();
                kfree(tmp);

                if (ci + 1u < batch->cmd_count && rc == 0) {
                    vgpu_lock();
                    ctx = vgpu_find_ctx(batch->ctx_id, caller_pid, true);
                    if (!ctx) { rc = -1; }
                } else {
                    need_unlock = false;
                }
                break;
            }

            default:
                rc = -1;
                break;
        }
    }

    if (need_unlock) {
        if (ctx && virgl_flush(ctx->ctx_id) != 0 && rc == 0) {
            rc = -1;
        }
        vgpu_unlock();
    }
    return rc;
}

/* =========================================================================
 * Double-Buffered Primary VirtIO 2D/3D Scanout Path + Hardware cursorq
 * ========================================================================= */
static void vgpu_wait_fence_unlocked(uint64_t fence_id) {
    if (fence_id == 0u || s_completed_fence >= fence_id) return;
    uint32_t start_ms = timer_millis();
    uint32_t spin = 0u;
    while (s_completed_fence < fence_id) {
        vgpu_ctrl_poll_completions();
        if (s_completed_fence >= fence_id) break;
        __asm__ volatile("pause" ::: "memory");
        spin++;
        if ((spin & 0x3FFu) == 0u) {
            if ((uint32_t)(timer_millis() - start_ms) > 1500u || spin > 40000000u) {
                s_stat_timeouts++;
                break;
            }
        }
    }
}

static bool vgpu_create_scanout_slot_unlocked(int slot_idx, int width, int height, bool want_3d) {
    if ((uint32_t)width > UINT32_MAX / 4u || (uint32_t)height > UINT32_MAX / ((uint32_t)width * 4u)) {
        return false;
    }
    uint32_t bsz = (uint32_t)width * (uint32_t)height * 4u;
    if (bsz > UINT32_MAX - 4095u) return false;
    void *raw = NULL;
    void *back = vgpu_dma_alloc((size_t)((bsz + 4095u) & ~4095u), &raw);
    if (!back) return false;

    if (s_next_res_id == 0u) s_next_res_id = 1u;
    uint32_t rid = s_next_res_id++;
    if (s_next_res_id == 0u) s_next_res_id = 1u;
    if (rid == 0u) rid = s_next_res_id++;
    bool created_3d = false;
    if (want_3d && s_virgl_ready) {
        vgpu_res_create_3d_t c3;
        memset(&c3, 0, sizeof(c3));
        c3.resource_id = rid;
        c3.target      = PIPE_TEXTURE_2D;
        c3.format      = VIRGL_FORMAT_B8G8R8X8_UNORM;
        c3.bind        = VIRGL_BIND_SCANOUT | VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
        c3.width       = (uint32_t)width;
        c3.height      = (uint32_t)height;
        c3.depth       = 1u;
        c3.array_size  = 1u;
        if (vgpu_ctrl_nodata(&c3, sizeof(c3), VGPU_CMD_RES_CREATE_3D, 0u, false) != 0) {
            kfree(raw);
            return false;
        }
        created_3d = true;
    } else {
        vgpu_res_create_2d_t c2;
        memset(&c2, 0, sizeof(c2));
        c2.resource_id = rid;
        c2.format      = VIRGL_FORMAT_B8G8R8X8_UNORM;
        c2.width       = (uint32_t)width;
        c2.height      = (uint32_t)height;
        if (vgpu_ctrl_nodata(&c2, sizeof(c2), VGPU_CMD_RES_CREATE_2D, 0u, false) != 0) {
            kfree(raw);
            return false;
        }
    }

    vgpu_res_attach_backing1_t ab;
    memset(&ab, 0, sizeof(ab));
    ab.hdr.type = VGPU_CMD_RES_ATTACH_BACK;
    ab.resource_id = rid;
    ab.nr_entries = 1u;
    ab.entry.addr = (uint64_t)(uintptr_t)back;
    ab.entry.length = bsz;
    vgpu_ctrl_hdr_t resp;
    if (vgpu_ctrl_exec(&ab, sizeof(ab), NULL, 0u, &resp, sizeof(resp)) != 0) {
        vgpu_res_id_cmd_t ur;
        ur.resource_id = rid;
        vgpu_ctrl_nodata(&ur, sizeof(ur), VGPU_CMD_RES_UNREF, 0u, false);
        kfree(raw);
        return false;
    }

    uint32_t rslot = s_res_cap;
    for (uint32_t i = 0u; i < s_res_cap; i++) {
        if (!s_ress[i].active) { rslot = i; break; }
    }
    if (rslot == s_res_cap) {
        uint32_t ncap = s_res_cap ? (s_res_cap * 2u) : 64u;
        vgpu_res_t *na = (vgpu_res_t *)krealloc(s_ress, (size_t)ncap * sizeof(vgpu_res_t));
        if (!na) {
            vgpu_res_id_cmd_t ur;
            ur.resource_id = rid;
            vgpu_ctrl_nodata(&ur, sizeof(ur), VGPU_CMD_RES_UNREF, 0u, false);
            kfree(raw);
            return false;
        }
        memset(&na[s_res_cap], 0, (size_t)(ncap - s_res_cap) * sizeof(vgpu_res_t));
        s_ress = na;
        s_res_cap = ncap;
    }

    vgpu_res_t *r = &s_ress[rslot];
    memset(r, 0, sizeof(*r));
    r->active = true; r->res_id = rid; r->format = IPO_GPU_FMT_BGRX8;
    r->virgl_fmt = VIRGL_FORMAT_B8G8R8X8_UNORM;
    r->width = (uint32_t)width; r->height = (uint32_t)height;
    r->stride_bytes = (uint32_t)width * 4u; r->byte_size = bsz;
    r->backing = back; r->backing_raw = raw; r->attached_backing = true;
    r->is_internal = true;

    uint32_t att_ctx = 0u;
    if (created_3d && s_wm_gpu_ctx_id != 0u) {
        vgpu_ctx_res_t cr;
        cr.resource_id = rid;
        if (vgpu_ctrl_nodata(&cr, sizeof(cr), VGPU_CMD_CTX_ATTACH_RES, s_wm_gpu_ctx_id, false) == 0) {
            att_ctx = s_wm_gpu_ctx_id;
            r->ctx_id = s_wm_gpu_ctx_id;
            r->attached_ctx = true;
        }
    }

    s_scanout_res_ids[slot_idx] = rid;
    s_scanout_slot_is_3d[slot_idx] = created_3d;
    s_scanout_slot_ctx[slot_idx] = att_ctx;
    s_scanout_slot_fence[slot_idx] = 0u;
    s_scanout_slot_dirty_all[slot_idx] = true;
    return true;
}

static void vgpu_destroy_scanout_unlocked(void) {
    vgpu_ctrl_drain_all();
    vgpu_set_scanout_t ss;
    memset(&ss, 0, sizeof(ss));
    vgpu_ctrl_nodata(&ss, sizeof(ss), VGPU_CMD_SET_SCANOUT, 0u, false);
    for (int i = 0; i < 2; i++) {
        if (s_scanout_res_ids[i] != 0u) {
            vgpu_res_t *sr = vgpu_find_res(s_scanout_res_ids[i], 0u, false);
            if (sr) vgpu_destroy_res_unlocked(sr, false);
            s_scanout_res_ids[i] = 0u;
            s_scanout_slot_is_3d[i] = false;
            s_scanout_slot_ctx[i] = 0u;
            s_scanout_slot_fence[i] = 0u;
            s_scanout_slot_dirty_all[i] = true;
        }
    }
    if (s_wm_ui_res_id != 0u) {
        vgpu_res_t *ur = vgpu_find_res(s_wm_ui_res_id, 0u, false);
        if (ur) vgpu_destroy_res_unlocked(ur, false);
        s_wm_ui_res_id = 0u;
        s_wm_ui_w = 0; s_wm_ui_h = 0;
    }
    s_scanout_res_id = 0u;
    s_scanout_is_3d = false;
    s_scanout_attached_ctx = 0u;
    s_scanout_front = -1;
    s_scanout_back = 0;
    s_scanout_w = 0;
    s_scanout_h = 0;
}

static bool vgpu_ensure_scanout_pair_unlocked(int width, int height) {
    if (s_scanout_res_ids[0] != 0u && s_scanout_res_ids[1] != 0u &&
        s_scanout_w == width && s_scanout_h == height) {
        return true;
    }
    if (s_scanout_res_ids[0] != 0u || s_scanout_res_ids[1] != 0u) {
        vgpu_destroy_scanout_unlocked();
    }
    bool want_3d = (s_virgl_ready && s_wm_gpu_ctx_id != 0u);
    if (!vgpu_create_scanout_slot_unlocked(0, width, height, want_3d)) {
        return false;
    }
    /* Slot 1 enables ping-pong double buffering; fall back gracefully to single buffer on OOM */
    if (!vgpu_create_scanout_slot_unlocked(1, width, height, want_3d)) {
        s_stat_oom_fallbacks++;
        s_scanout_res_ids[1] = 0u;
    }
    s_scanout_res_id = s_scanout_res_ids[0];
    s_scanout_is_3d = s_scanout_slot_is_3d[0];
    s_scanout_attached_ctx = s_scanout_slot_ctx[0];
    s_scanout_w = width;
    s_scanout_h = height;
    s_scanout_front = -1;
    s_scanout_back = 0;
    return true;
}

static void vgpu_copy_rect_xrgb(uint32_t *dst, int dst_w, const uint32_t *src, int src_stride,
                                int rx, int ry, int rw, int rh) {
    for (int r = 0; r < rh; r++) {
        memcpy(dst + (size_t)(ry + r) * (size_t)dst_w + (size_t)rx,
               src + (size_t)(ry + r) * (size_t)src_stride + (size_t)rx,
               (size_t)rw * 4u);
    }
}

bool virtio_gpu_scanout_present_xrgb8888(const uint32_t *xrgb, int width, int height,
                                         int stride_pixels, int rx, int ry, int rw, int rh) {
    if (!__atomic_load_n(&s_hw_detected, __ATOMIC_ACQUIRE) || !s_primary_scanout ||
        !xrgb || width <= 0 || height <= 0) {
        return false;
    }
    if (stride_pixels > 0 && stride_pixels < width) return false;
    if (s_force_cpu_fallback && vbe_bga_is_available()) {
        return false;
    }

    int64_t ix0 = (int64_t)rx, iy0 = (int64_t)ry;
    int64_t ix1 = ix0 + (int64_t)rw, iy1 = iy0 + (int64_t)rh;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > (int64_t)width)  ix1 = (int64_t)width;
    if (iy1 > (int64_t)height) iy1 = (int64_t)height;
    if (ix1 <= ix0 || iy1 <= iy0) return true;
    rx = (int)ix0; ry = (int)iy0; rw = (int)(ix1 - ix0); rh = (int)(iy1 - iy0);

    vgpu_lock();
    bool resized = (s_scanout_res_ids[0] == 0u || s_scanout_w != width || s_scanout_h != height);
    if (!vgpu_ensure_scanout_pair_unlocked(width, height)) {
        vgpu_unlock();
        return false;
    }

    bool partial_front = (!resized && s_scanout_front >= 0 &&
                          !s_scanout_slot_dirty_all[s_scanout_front] &&
                          !s_scanout_slot_is_3d[s_scanout_front] &&
                          ((uint64_t)rw * (uint64_t)rh * 2ULL < (uint64_t)width * (uint64_t)height));

    int slot = partial_front ? s_scanout_front
                             : ((s_scanout_res_ids[1] != 0u) ? s_scanout_back : 0);
    uint32_t rid = s_scanout_res_ids[slot];
    bool is_3d = s_scanout_slot_is_3d[slot];
    uint32_t xctx = s_scanout_slot_ctx[slot];
    if (is_3d && xctx == 0u) {
        vgpu_unlock();
        return false;
    }

    /* Wait before overwriting a buffer whose previous transfer fence is still in flight */
    vgpu_ctrl_poll_completions();
    if (s_scanout_slot_fence[slot] != 0u) {
        bool fence_live = false;
        for (uint16_t si = 0u; si < s_inflight_cap; si++) {
            if (s_inflight[si].in_use && s_inflight[si].fence_id == s_scanout_slot_fence[slot]) {
                fence_live = true;
                break;
            }
        }
        if (fence_live) {
            vgpu_wait_fence_unlocked(s_scanout_slot_fence[slot]);
        }
    }

    vgpu_res_t *sr = vgpu_find_res(rid, 0u, false);
    if (!sr || !sr->backing) { vgpu_unlock(); return false; }

    int sp = (stride_pixels > 0) ? stride_pixels : width;
    int tx = rx, ty = ry, tw = rw, th = rh;
    if (resized || s_scanout_slot_dirty_all[slot]) {
        tx = 0; ty = 0; tw = width; th = height;
        s_scanout_slot_dirty_all[slot] = false;
    } else if (!partial_front && s_scanout_prev_rw[slot] > 0 && s_scanout_prev_rh[slot] > 0) {
        /* Also sync the rect that changed on the opposite slot while this buffer was front */
        int ux0 = tx < s_scanout_prev_rx[slot] ? tx : s_scanout_prev_rx[slot];
        int uy0 = ty < s_scanout_prev_ry[slot] ? ty : s_scanout_prev_ry[slot];
        int ux1 = (tx + tw) > (s_scanout_prev_rx[slot] + s_scanout_prev_rw[slot])
                  ? (tx + tw) : (s_scanout_prev_rx[slot] + s_scanout_prev_rw[slot]);
        int uy1 = (ty + th) > (s_scanout_prev_ry[slot] + s_scanout_prev_rh[slot])
                  ? (ty + th) : (s_scanout_prev_ry[slot] + s_scanout_prev_rh[slot]);
        if (ux0 < 0) ux0 = 0;
        if (uy0 < 0) uy0 = 0;
        if (ux1 > width) ux1 = width;
        if (uy1 > height) uy1 = height;
        tx = ux0; ty = uy0; tw = ux1 - ux0; th = uy1 - uy0;
    }
    vgpu_copy_rect_xrgb((uint32_t *)sr->backing, width, xrgb, sp, tx, ty, tw, th);

    /* Track dirty rect on the OTHER slot (union across consecutive partial front updates) */
    int other = (s_scanout_res_ids[1] != 0u) ? (slot ^ 1) : 0;
    if (other != slot && !s_scanout_slot_dirty_all[other]) {
        if (partial_front && s_scanout_prev_rw[other] > 0 && s_scanout_prev_rh[other] > 0) {
            int ux0 = rx < s_scanout_prev_rx[other] ? rx : s_scanout_prev_rx[other];
            int uy0 = ry < s_scanout_prev_ry[other] ? ry : s_scanout_prev_ry[other];
            int ux1 = (rx + rw) > (s_scanout_prev_rx[other] + s_scanout_prev_rw[other])
                      ? (rx + rw) : (s_scanout_prev_rx[other] + s_scanout_prev_rw[other]);
            int uy1 = (ry + rh) > (s_scanout_prev_ry[other] + s_scanout_prev_rh[other])
                      ? (ry + rh) : (s_scanout_prev_ry[other] + s_scanout_prev_rh[other]);
            s_scanout_prev_rx[other] = ux0;
            s_scanout_prev_ry[other] = uy0;
            s_scanout_prev_rw[other] = ux1 - ux0;
            s_scanout_prev_rh[other] = uy1 - uy0;
        } else {
            s_scanout_prev_rx[other] = rx;
            s_scanout_prev_ry[other] = ry;
            s_scanout_prev_rw[other] = rw;
            s_scanout_prev_rh[other] = rh;
        }
    }

    /* Batch XFER + optional SET_SCANOUT + RES_FLUSH into a single virtqueue doorbell notify */
    s_ctrl_defer_notify = true;
    if (is_3d) {
        vgpu_xfer_3d_t x3;
        memset(&x3, 0, sizeof(x3));
        x3.resource_id  = rid;
        x3.box.x        = (uint32_t)tx; x3.box.y = (uint32_t)ty; x3.box.z = 0u;
        x3.box.w        = (uint32_t)tw; x3.box.h = (uint32_t)th; x3.box.d = 1u;
        x3.offset       = (uint64_t)ty * (uint64_t)width * 4u + (uint64_t)tx * 4u;
        x3.stride       = (uint32_t)width * 4u;
        vgpu_ctrl_nodata_async(&x3, sizeof(x3), VGPU_CMD_XFER_TO_HOST_3D, xctx);
    } else {
        vgpu_xfer_2d_t x2;
        memset(&x2, 0, sizeof(x2));
        x2.resource_id = rid;
        x2.r.x = (uint32_t)tx; x2.r.y = (uint32_t)ty;
        x2.r.width = (uint32_t)tw; x2.r.height = (uint32_t)th;
        x2.offset = (uint64_t)ty * (uint64_t)width * 4u + (uint64_t)tx * 4u;
        vgpu_ctrl_nodata_async(&x2, sizeof(x2), VGPU_CMD_XFER_TO_HOST_2D, 0u);
        s_stat_xfers_2d++;
    }

    if (s_scanout_front != slot || resized) {
        vgpu_set_scanout_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.r.width = (uint32_t)width; ss.r.height = (uint32_t)height;
        ss.scanout_id = 0u; ss.resource_id = rid;
        vgpu_ctrl_nodata_async(&ss, sizeof(ss), VGPU_CMD_SET_SCANOUT, 0u);
    }

    vgpu_res_flush_t fl;
    memset(&fl, 0, sizeof(fl));
    uint64_t fid = partial_front ? 0u : (s_next_fence++);
    fl.hdr.type = VGPU_CMD_RES_FLUSH;
    fl.hdr.flags = partial_front ? 0u : VGPU_FLAG_FENCE;
    fl.hdr.fence_id = fid;
    fl.resource_id = rid;
    fl.r.x = (uint32_t)tx; fl.r.y = (uint32_t)ty;
    fl.r.width = (uint32_t)tw; fl.r.height = (uint32_t)th;
    if (vgpu_ctrl_submit_ex(&fl, sizeof(fl), NULL, 0u, NULL, sizeof(vgpu_ctrl_hdr_t), false, NULL) == 0 && !partial_front) {
        s_scanout_slot_fence[slot] = fid;
    }
    s_ctrl_defer_notify = false;
    vgpu_ctrl_kick();

    s_scanout_res_id = rid;
    s_scanout_is_3d = is_3d;
    s_scanout_attached_ctx = xctx;
    s_scanout_front = slot;
    if (!partial_front && s_scanout_res_ids[1] != 0u) s_scanout_back = slot ^ 1;
    s_stat_blits++;
    s_stat_flushes++;

    vgpu_unlock();
    return true;
}

void virtio_gpu_scanout_disable(void) {
    if (!s_hw_detected || !s_primary_scanout) return;
    vgpu_lock();
    if (s_scanout_res_ids[0] != 0u || s_scanout_res_ids[1] != 0u) {
        vgpu_destroy_scanout_unlocked();
    }
    vgpu_unlock();
}

static bool vgpu_cursorq_submit(const vgpu_update_cursor_t *cmd) {
    if (!s_cursorq_ready || !s_cq_desc || !s_cq_avail || !s_cq_used || !s_cq_cmd_dma) return false;
    ipo_reg_t fl = spin_lock_irqsave(&s_cursorq_lock);
    vgpu_mb();
    while (s_cq_used_shadow != s_cq_used->idx) {
        s_cq_used_shadow++;
    }
    uint16_t inflight = (uint16_t)(s_cq_avail_shadow - s_cq_used_shadow);
    if (inflight >= s_cq_qsz) {
        spin_unlock_irqrestore(&s_cursorq_lock, fl);
        return false;
    }
    uint16_t d = (uint16_t)(s_cq_avail_shadow % s_cq_qsz);
    s_cq_cmd_dma[d] = *cmd;
    s_cq_desc[d].addr  = (uint64_t)(uintptr_t)&s_cq_cmd_dma[d];
    s_cq_desc[d].len   = (uint32_t)sizeof(*cmd);
    s_cq_desc[d].flags = 0u;
    s_cq_desc[d].next  = 0u;
    s_cq_avail->ring[d] = d;
    vgpu_mb();
    s_cq_avail_shadow++;
    s_cq_avail->idx = s_cq_avail_shadow;
    vgpu_mb();
    volatile uint16_t *notify = (volatile uint16_t *)(s_notify_base + (uint32_t)s_cq_notify_off * s_notify_mult);
    *notify = 1u;
    vgpu_mb();
    spin_unlock_irqrestore(&s_cursorq_lock, fl);
    return true;
}

bool virtio_gpu_cursor_supported(void) {
    return s_hw_detected && s_primary_scanout && !s_force_cpu_fallback && s_cursorq_ready;
}

bool virtio_gpu_cursor_set_image(const uint32_t *argb_64x64, uint32_t hot_x, uint32_t hot_y) {
    if (!virtio_gpu_cursor_supported() || !argb_64x64) return false;
    vgpu_lock();
    if (!vgpu_ensure_cursor_res_unlocked()) { vgpu_unlock(); return false; }
    vgpu_res_t *cr = vgpu_find_res(s_cursor_res_id, 0u, false);
    if (!cr || !cr->backing) { vgpu_unlock(); return false; }
    memcpy(cr->backing, argb_64x64, 64u * 64u * 4u);
    vgpu_xfer_2d_t x2;
    memset(&x2, 0, sizeof(x2));
    x2.resource_id = s_cursor_res_id;
    x2.r.width = 64u; x2.r.height = 64u;
    int rc = vgpu_ctrl_nodata(&x2, sizeof(x2), VGPU_CMD_XFER_TO_HOST_2D, 0u, true);
    s_cursor_hot_x = hot_x;
    s_cursor_hot_y = hot_y;
    s_cursor_image_dirty = true;
    vgpu_unlock();
    if (rc != 0) return false;
    s_stat_xfers_2d++;
    return true;
}

bool virtio_gpu_cursor_move(int32_t x, int32_t y, bool visible) {
    if (!virtio_gpu_cursor_supported()) return false;
    vgpu_lock();
    uint32_t rid = s_cursor_res_id;
    if (rid == 0u) { vgpu_unlock(); return false; }
    vgpu_update_cursor_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    bool need_update = (visible != s_cursor_visible) || s_cursor_image_dirty;
    cmd.hdr.type = need_update ? VGPU_CMD_UPDATE_CURSOR : VGPU_CMD_MOVE_CURSOR;
    cmd.pos.scanout_id = 0u;
    cmd.pos.x = (x < 0) ? 0u : (uint32_t)x;
    cmd.pos.y = (y < 0) ? 0u : (uint32_t)y;
    cmd.resource_id = visible ? rid : 0u;
    cmd.hot_x = s_cursor_hot_x;
    cmd.hot_y = s_cursor_hot_y;
    if (!vgpu_cursorq_submit(&cmd)) { vgpu_unlock(); return false; }
    s_cursor_visible = visible;
    if (need_update) s_cursor_image_dirty = false;
    s_stat_cursor_moves++;
    vgpu_unlock();
    return true;
}

bool virtio_gpu_wm_3d_compositor_ready(void) {
    return s_hw_detected && s_primary_scanout && !s_force_cpu_fallback &&
           s_virgl_ready && s_wm_gpu_ctx_id != 0u;
}

bool virtio_gpu_wm_present_3d_window(const uint32_t *ui_xrgb, int hw_w, int hw_h,
                                     struct wm_window *const *wins, int win_count,
                                     int max_py, bool top_fs) {
    if (!virtio_gpu_wm_3d_compositor_ready() || !ui_xrgb || hw_w <= 0 || hw_h <= 0) return false;
    vgpu_lock();
    if (!vgpu_ensure_scanout_pair_unlocked(hw_w, hw_h)) { vgpu_unlock(); return false; }

    int slot = (s_scanout_res_ids[1] != 0u) ? s_scanout_back : 0;
    uint32_t srid = s_scanout_res_ids[slot];
    if (!s_scanout_slot_is_3d[slot] || s_scanout_slot_ctx[slot] != s_wm_gpu_ctx_id) {
        vgpu_unlock();
        return false;
    }
    if (s_scanout_slot_fence[slot] != 0u) {
        vgpu_wait_fence_unlocked(s_scanout_slot_fence[slot]);
    }

    /* Ensure compositor UI overlay 3D texture matches resolution */
    if (s_wm_ui_res_id == 0u || s_wm_ui_w != hw_w || s_wm_ui_h != hw_h) {
        if (s_wm_ui_res_id != 0u) {
            vgpu_res_t *old_ui = vgpu_find_res(s_wm_ui_res_id, 0u, false);
            if (old_ui) vgpu_destroy_res_unlocked(old_ui, true);
            s_wm_ui_res_id = 0u;
        }
        ipo_gpu_res_desc_t ud;
        memset(&ud, 0, sizeof(ud));
        ud.struct_size  = sizeof(ud);
        ud.kind         = IPO_GPU_RES_TEX_2D;
        ud.format       = IPO_GPU_FMT_BGRX8;
        ud.flags        = IPO_GPU_RES_FLAG_SAMPLER;
        ud.width        = (uint32_t)hw_w;
        ud.height       = (uint32_t)hw_h;
        ud.stride_bytes = (uint32_t)hw_w * 4u;
        uint32_t new_ui = vgpu_res_create_unlocked(s_wm_gpu_ctx_id, 0u, &ud);
        if (!new_ui) { vgpu_unlock(); return false; }
        vgpu_res_t *ur = vgpu_find_res(new_ui, 0u, false);
        if (ur) ur->is_internal = true;
        s_wm_ui_res_id = new_ui;
        s_wm_ui_w = hw_w; s_wm_ui_h = hw_h;
    }

    vgpu_res_t *ui = vgpu_find_res(s_wm_ui_res_id, 0u, false);
    if (!ui || !ui->backing) { vgpu_unlock(); return false; }
    if (!top_fs) {
        vgpu_copy_rect_xrgb((uint32_t *)ui->backing, hw_w, ui_xrgb, hw_w, 0, 0, hw_w, hw_h);
        vgpu_xfer_3d_t x3;
        memset(&x3, 0, sizeof(x3));
        x3.resource_id = s_wm_ui_res_id;
        x3.box.w = (uint32_t)hw_w; x3.box.h = (uint32_t)hw_h; x3.box.d = 1u;
        x3.stride = (uint32_t)hw_w * 4u;
        vgpu_ctrl_nodata_async(&x3, sizeof(x3), VGPU_CMD_XFER_TO_HOST_3D, s_wm_gpu_ctx_id);

        uint32_t *pb = virgl_reserve(s_wm_gpu_ctx_id, 22u);
        if (pb) {
            pb[0]  = VIRGL_CMD0(VIRGL_CCMD_BLIT, 0u, 21u);
            pb[1]  = 0xFu | (PIPE_TEX_FILTER_NEAREST << 8);
            pb[2]  = 0u; pb[3] = 0u;
            pb[4]  = srid; pb[5] = 0u; pb[6] = VIRGL_FORMAT_B8G8R8X8_UNORM;
            pb[7]  = 0u; pb[8] = 0u; pb[9] = 0u;
            pb[10] = (uint32_t)hw_w; pb[11] = (uint32_t)hw_h; pb[12] = 1u;
            pb[13] = s_wm_ui_res_id; pb[14] = 0u; pb[15] = VIRGL_FORMAT_B8G8R8X8_UNORM;
            pb[16] = 0u; pb[17] = 0u; pb[18] = 0u;
            pb[19] = (uint32_t)hw_w; pb[20] = (uint32_t)hw_h; pb[21] = 1u;
            s_stat_blits++;
        }
    }

    int sw_log = 0, sh_log = 0;
    wm_get_screen_bounds(&sw_log, &sh_log);
    if (sw_log <= 0) sw_log = hw_w;
    if (sh_log <= 0) sh_log = hw_h;

    for (int i = 0; i < win_count; i++) {
        wm_window_t *w = wins[i];
        if (!w || !w->gpu_res_valid || w->gpu_res_id == 0u || w->minimized) continue;
        int64_t px = ((int64_t)w->x * (int64_t)hw_w) / (int64_t)sw_log;
        int64_t py = ((int64_t)w->y * (int64_t)hw_h) / (int64_t)sh_log;
        int64_t pw = ((int64_t)w->w * (int64_t)hw_w + (int64_t)sw_log - 1) / (int64_t)sw_log;
        int64_t ph = ((int64_t)w->h * (int64_t)hw_h + (int64_t)sh_log - 1) / (int64_t)sh_log;
        if (pw <= 0 || ph <= 0) continue;
        int64_t dx0 = px < 0 ? 0 : px;
        int64_t dy0 = py < 0 ? 0 : py;
        int64_t dx1 = (px + pw) > hw_w ? hw_w : (px + pw);
        int64_t dy1 = (py + ph) > max_py ? max_py : (py + ph);
        if (dx1 <= dx0 || dy1 <= dy0) continue;

        uint32_t sx0 = (uint32_t)(((dx0 - px) * (int64_t)w->gpu_w) / pw);
        uint32_t sy0 = (uint32_t)(((dy0 - py) * (int64_t)w->gpu_h) / ph);
        uint32_t sx1 = (uint32_t)(((dx1 - px) * (int64_t)w->gpu_w + pw - 1) / pw);
        uint32_t sy1 = (uint32_t)(((dy1 - py) * (int64_t)w->gpu_h + ph - 1) / ph);
        if (sx1 > w->gpu_w) sx1 = w->gpu_w;
        if (sy1 > w->gpu_h) sy1 = w->gpu_h;
        if (sx1 <= sx0 || sy1 <= sy0) continue;

        uint32_t flt = ((dx1 - dx0) == (int64_t)(sx1 - sx0) && (dy1 - dy0) == (int64_t)(sy1 - sy0))
                       ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
        uint32_t *pb = virgl_reserve(s_wm_gpu_ctx_id, 22u);
        if (pb) {
            pb[0]  = VIRGL_CMD0(VIRGL_CCMD_BLIT, 0u, 21u);
            pb[1]  = 0xFu | (flt << 8);
            pb[2]  = 0u; pb[3] = 0u;
            pb[4]  = srid; pb[5] = 0u; pb[6] = VIRGL_FORMAT_B8G8R8X8_UNORM;
            pb[7]  = (uint32_t)dx0; pb[8] = (uint32_t)dy0; pb[9] = 0u;
            pb[10] = (uint32_t)(dx1 - dx0); pb[11] = (uint32_t)(dy1 - dy0); pb[12] = 1u;
            pb[13] = w->gpu_res_id; pb[14] = 0u; pb[15] = w->gpu_fmt;
            pb[16] = sx0; pb[17] = sy0; pb[18] = 0u;
            pb[19] = (sx1 - sx0); pb[20] = (sy1 - sy0); pb[21] = 1u;
            w->gpu_dirty = false;
            s_stat_blits++;
        }
    }

    virgl_flush(s_wm_gpu_ctx_id);
    if (s_scanout_front != slot) {
        vgpu_set_scanout_t ss;
        memset(&ss, 0, sizeof(ss));
        ss.r.width = (uint32_t)hw_w; ss.r.height = (uint32_t)hw_h;
        ss.scanout_id = 0u; ss.resource_id = srid;
        vgpu_ctrl_nodata_async(&ss, sizeof(ss), VGPU_CMD_SET_SCANOUT, 0u);
    }
    vgpu_res_flush_t fl;
    memset(&fl, 0, sizeof(fl));
    uint64_t fid = s_next_fence++;
    fl.hdr.type = VGPU_CMD_RES_FLUSH;
    fl.hdr.flags = VGPU_FLAG_FENCE;
    fl.hdr.fence_id = fid;
    fl.resource_id = srid;
    fl.r.width = (uint32_t)hw_w; fl.r.height = (uint32_t)hw_h;
    if (vgpu_ctrl_submit_ex(&fl, sizeof(fl), NULL, 0u, NULL, sizeof(vgpu_ctrl_hdr_t), false, NULL) == 0) {
        s_scanout_slot_fence[slot] = fid;
    }
    s_scanout_res_id = srid;
    s_scanout_front = slot;
    if (s_scanout_res_ids[1] != 0u) {
        s_scanout_back = slot ^ 1;
        s_scanout_slot_dirty_all[slot ^ 1] = true;
    }
    s_stat_flushes++;
    vgpu_unlock();
    extern void vga_gfx_invalidate_hw_shadow_ext(void);
    vga_gfx_invalidate_hw_shadow_ext();
    return true;
}

void virtio_gpu_release_window_resource(uint32_t gpu_res_id) {
    if (!s_hw_detected || gpu_res_id == 0u) return;
    vgpu_lock();
    vgpu_res_t *r = vgpu_find_res(gpu_res_id, 0u, false);
    if (r) {
        vgpu_destroy_res_unlocked(r, true);
    }
    vgpu_unlock();
}

void virtio_gpu_get_telemetry(ipo_gpu_telemetry_t *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    vgpu_lock();
    if (!s_hw_detected || s_force_cpu_fallback) out->backend_mode = 0u;
    else if (s_virgl_ready) out->backend_mode = 2u;
    else out->backend_mode = 1u;
    out->wm_active       = (s_hw_detected && s_primary_scanout && !s_force_cpu_fallback) ? 1u : 0u;
    out->cursorq_active  = virtio_gpu_cursor_supported() ? 1u : 0u;
    out->double_buffered = (s_scanout_res_ids[1] != 0u) ? 1u : 0u;
    out->blits_gpu_to_gpu = s_stat_blits;
    out->readbacks_cpu    = s_stat_readbacks;
    out->xfers_2d         = s_stat_xfers_2d;
    out->flushes          = s_stat_flushes;
    out->cursor_moves     = s_stat_cursor_moves;
    out->inflight_peak    = s_stat_inflight_peak;
    out->timeouts         = s_stat_timeouts;
    out->oom_fallbacks    = s_stat_oom_fallbacks;
    vgpu_unlock();
}
