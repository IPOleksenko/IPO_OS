#include <kernel/smp.h>
#include <kernel/process.h>
#include <kernel/ipc.h>
#include <memory/address_space.h>
#include <driver/audio_core.h>
#include <file_system/ipo_fs.h>
#include <wm.h>
#include <memory/kmalloc.h>
#include <memory/memory_map.h>
#include <system/timer.h>
#include <stdio.h>
#include <string.h>
#include <ioport.h>
#include <syscall.h>
#include <arch/cpu_regs.h>
#include "x86_intrinsics.h"

#define LAPIC_DEFAULT_BASE   0xFEE00000u
#define LAPIC_ID_REG         0x0020u
#define LAPIC_TPR_REG        0x0080u
#define LAPIC_EOI_REG        0x00B0u
#define LAPIC_SVR_REG        0x00F0u
#define LAPIC_ICR_LOW        0x0300u
#define LAPIC_ICR_HIGH       0x0310u
#define LAPIC_LINT0_REG      0x0350u
#define LAPIC_LINT1_REG      0x0360u

#define IA32_APIC_BASE_MSR   0x1Bu
#define APIC_BASE_ENABLE_BIT (1u << 11)
#define APIC_BASE_X2APIC_BIT (1u << 10)
#define X2APIC_MSR_ID        0x802u
#define X2APIC_MSR_TPR       0x808u
#define X2APIC_MSR_EOI       0x80Bu
#define X2APIC_MSR_SVR       0x80Fu
#define X2APIC_MSR_ICR       0x830u
#define X2APIC_MSR_LINT0     0x835u
#define X2APIC_MSR_LINT1     0x836u

volatile uint32_t smp_x2apic_active = 0u;
static bool s_x2apic_supported = false;

#define SMP_TRAMPOLINE_ADDR  0x8000u
#define SMP_BOOT_STACK_ADDR  0x8180u
#define SMP_BOOT_FN_ADDR     0x8188u
#define SMP_BOOT_CR3_ADDR    0x8190u
#define SMP_BOOT_CPUID_ADDR  0x8198u
#define SMP_BOOT_DONE_ADDR   0x819Cu
#define SMP_BOOT_BITS_ADDR   0x81A0u
#define SMP_BOOT_LA57_ADDR   0x81A4u

#define SMP_IPI_VECTOR       0xE0u

/* Packed ACPI and MP table header sizes in bytes */
#define ACPI_RSDP_V1_HW_SIZE         20
#define ACPI_SDT_HEADER_HW_SIZE      36
#define ACPI_MADT_HW_SIZE            (ACPI_SDT_HEADER_HW_SIZE + 8)
#define MP_FLOATING_POINTER_HW_SIZE  16

typedef struct {
    char     *signature;
    size_t   signature_len;
    size_t   signature_cap;
    uint8_t  checksum;
    char     *oem_id;
    size_t   oem_id_len;
    size_t   oem_id_cap;
    uint8_t  revision;
    uint32_t rsdt_addr;
    uint32_t length;
    uint64_t xsdt_addr;
    uint8_t  ext_checksum;
    uint8_t  *reserved;
    size_t   reserved_len;
    size_t   reserved_cap;
} acpi_rsdp_t;

typedef struct {
    char     *signature;
    size_t   signature_len;
    size_t   signature_cap;
    uint32_t length;
    uint8_t  revision;
    uint8_t  checksum;
    char     *oem_id;
    size_t   oem_id_len;
    size_t   oem_id_cap;
    char     *oem_table_id;
    size_t   oem_table_id_len;
    size_t   oem_table_id_cap;
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} acpi_sdt_header_t;

typedef struct {
    acpi_sdt_header_t header;
    uint32_t          lapic_addr;
    uint32_t          flags;
} acpi_madt_t;

typedef struct {
    char     *signature;
    size_t   signature_len;
    size_t   signature_cap;
    uint32_t phys_addr;
    uint8_t  length;
    uint8_t  spec_rev;
    uint8_t  checksum;
    uint8_t  *feature;
    size_t   feature_len;
    size_t   feature_cap;
} mp_floating_pointer_t;

static int smp_dyn_str_set(char **dst, size_t *len, size_t *cap, const char *src, size_t max_src) {
    size_t slen = 0;
    while (slen < max_src && src && src[slen]) slen++;
    if (slen + 1 > *cap || !*dst) {
        char *nb = (char *)krealloc(*dst, slen + 1);
        if (!nb) return -1;
        *dst = nb;
        *cap = slen + 1;
    }
    if (src && slen) memcpy(*dst, src, slen);
    (*dst)[slen] = 0;
    *len = slen;
    return 0;
}

static int smp_dyn_buf_set(uint8_t **dst, size_t *len, size_t *cap, const uint8_t *src, size_t n) {
    if (n > *cap || !*dst) {
        size_t nc = n ? n : 1;
        uint8_t *nb = (uint8_t *)krealloc(*dst, nc);
        if (!nb) return -1;
        *dst = nb;
        *cap = nc;
    }
    if (src && n) memcpy(*dst, src, n);
    *len = n;
    return 0;
}

static void acpi_rsdp_init(acpi_rsdp_t *r) { if (r) memset(r, 0, sizeof(*r)); }
static void acpi_rsdp_free(acpi_rsdp_t *r) {
    if (!r) return;
    if (r->signature) kfree(r->signature);
    if (r->oem_id) kfree(r->oem_id);
    if (r->reserved) kfree(r->reserved);
    memset(r, 0, sizeof(*r));
}
static void acpi_rsdp_from_raw(acpi_rsdp_t *dst, const void *raw_bytes) {
    if (!dst || !raw_bytes) return;
    const uint8_t *b = (const uint8_t *)raw_bytes;
    smp_dyn_str_set(&dst->signature, &dst->signature_len, &dst->signature_cap, (const char *)(b + 0), 8);
    dst->checksum = b[8];
    smp_dyn_str_set(&dst->oem_id, &dst->oem_id_len, &dst->oem_id_cap, (const char *)(b + 9), 6);
    dst->revision = b[15];
    dst->rsdt_addr = *(const uint32_t *)(b + 16);
    if (dst->revision >= 2) {
        dst->length = *(const uint32_t *)(b + 20);
        dst->xsdt_addr = *(const uint64_t *)(b + 24);
        dst->ext_checksum = b[32];
        smp_dyn_buf_set(&dst->reserved, &dst->reserved_len, &dst->reserved_cap, b + 33, 3);
    } else {
        dst->length = ACPI_RSDP_V1_HW_SIZE;
        dst->xsdt_addr = 0;
        dst->ext_checksum = 0;
        smp_dyn_buf_set(&dst->reserved, &dst->reserved_len, &dst->reserved_cap, NULL, 0);
    }
}

static void acpi_sdt_header_init(acpi_sdt_header_t *h) { if (h) memset(h, 0, sizeof(*h)); }
static void acpi_sdt_header_free(acpi_sdt_header_t *h) {
    if (!h) return;
    if (h->signature) kfree(h->signature);
    if (h->oem_id) kfree(h->oem_id);
    if (h->oem_table_id) kfree(h->oem_table_id);
    memset(h, 0, sizeof(*h));
}
static void acpi_sdt_header_from_raw(acpi_sdt_header_t *dst, const void *raw_bytes) {
    if (!dst || !raw_bytes) return;
    const uint8_t *b = (const uint8_t *)raw_bytes;
    smp_dyn_str_set(&dst->signature, &dst->signature_len, &dst->signature_cap, (const char *)(b + 0), 4);
    dst->length = *(const uint32_t *)(b + 4);
    dst->revision = b[8];
    dst->checksum = b[9];
    smp_dyn_str_set(&dst->oem_id, &dst->oem_id_len, &dst->oem_id_cap, (const char *)(b + 10), 6);
    smp_dyn_str_set(&dst->oem_table_id, &dst->oem_table_id_len, &dst->oem_table_id_cap, (const char *)(b + 16), 8);
    dst->oem_revision = *(const uint32_t *)(b + 24);
    dst->creator_id = *(const uint32_t *)(b + 28);
    dst->creator_revision = *(const uint32_t *)(b + 32);
}

static void acpi_madt_init(acpi_madt_t *m) {
    if (!m) return;
    memset(m, 0, sizeof(*m));
    acpi_sdt_header_init(&m->header);
}
static void acpi_madt_free(acpi_madt_t *m) {
    if (!m) return;
    acpi_sdt_header_free(&m->header);
    memset(m, 0, sizeof(*m));
}
static void acpi_madt_from_raw(acpi_madt_t *dst, const void *raw_bytes) {
    if (!dst || !raw_bytes) return;
    const uint8_t *b = (const uint8_t *)raw_bytes;
    acpi_sdt_header_from_raw(&dst->header, b);
    dst->lapic_addr = *(const uint32_t *)(b + ACPI_SDT_HEADER_HW_SIZE);
    dst->flags = *(const uint32_t *)(b + ACPI_SDT_HEADER_HW_SIZE + 4);
}

static void mp_floating_pointer_init(mp_floating_pointer_t *mp) { if (mp) memset(mp, 0, sizeof(*mp)); }
static void mp_floating_pointer_free(mp_floating_pointer_t *mp) {
    if (!mp) return;
    if (mp->signature) kfree(mp->signature);
    if (mp->feature) kfree(mp->feature);
    memset(mp, 0, sizeof(*mp));
}
static void mp_floating_pointer_from_raw(mp_floating_pointer_t *dst, const void *raw_bytes) {
    if (!dst || !raw_bytes) return;
    const uint8_t *b = (const uint8_t *)raw_bytes;
    smp_dyn_str_set(&dst->signature, &dst->signature_len, &dst->signature_cap, (const char *)(b + 0), 4);
    dst->phys_addr = *(const uint32_t *)(b + 4);
    dst->length = b[8];
    dst->spec_rev = b[9];
    dst->checksum = b[10];
    smp_dyn_buf_set(&dst->feature, &dst->feature_len, &dst->feature_cap, b + 11, 5);
}

volatile ipo_paddr_t smp_lapic_base = LAPIC_DEFAULT_BASE;
static cpu_info_t *cpus = NULL;
static uint32_t cpu_count = 0;
static uint32_t cpu_capacity = 0;
static uint32_t active_cpu_count = 0;

static volatile bool smp_running = true;
static volatile uint32_t smp_ap_boot_done = 0;
static volatile uint32_t *ipi_received_count = NULL;

static bool smp_add_cpu(uint32_t lapic_id, bool is_bsp) {
    if (cpu_count >= cpu_capacity) {
        uint32_t new_cap = (cpu_capacity == 0) ? 8 : (cpu_capacity * 2);
        cpu_info_t *new_cpus = (cpu_info_t *)krealloc(cpus, new_cap * sizeof(cpu_info_t));
        if (!new_cpus) return false;
        cpus = new_cpus;

        volatile uint32_t *new_ipis = (volatile uint32_t *)krealloc((void *)ipi_received_count, new_cap * sizeof(uint32_t));
        if (!new_ipis) return false;
        memset((void *)(new_ipis + cpu_capacity), 0, (new_cap - cpu_capacity) * sizeof(uint32_t));
        ipi_received_count = new_ipis;
        cpu_capacity = new_cap;
    }
    uint32_t id = cpu_count;
    memset(&cpus[id], 0, sizeof(cpus[id]));
    cpus[id].cpu_id = id;
    cpus[id].lapic_id = lapic_id;
    cpus[id].is_bsp = is_bsp;
    cpus[id].is_online = is_bsp;
    ipi_received_count[id] = 0;
    cpu_count++;
    return true;
}

extern uint8_t smp_trampoline_start[];
extern uint8_t smp_trampoline_end[];

static smp_architecture_status_t arch_status = {0};

static bool s_has_cpuid = false;
static bool s_has_apic = false;
static bool s_has_htt = false;
static char   *s_cpu_vendor = NULL;
static size_t s_cpu_vendor_len = 0;
static size_t s_cpu_vendor_cap = 0;
static bool s_madt_enumerated = false;
static uint32_t s_madt_cpu_count = 0;
static uint32_t s_madt_addr = 0;
static bool s_mp_table_enumerated = false;
static uint32_t s_mp_cpu_count = 0;
static uint32_t s_mp_table_addr = 0;
static bool s_stacks_allocated = false;
static bool s_atomic_locks_verified = false;

static inline void cpuid(uint32_t leaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx) {
    __asm__ volatile("cpuid"
                     : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                     : "a"(leaf));
}

static inline void cpu_get_msr(uint32_t msr, uint32_t *lo, uint32_t *hi) {
    __asm__ volatile("rdmsr" : "=a"(*lo), "=d"(*hi) : "c"(msr));
}

static inline void cpu_set_msr(uint32_t msr, uint32_t lo, uint32_t hi) {
    __asm__ volatile("wrmsr" : : "a"(lo), "d"(hi), "c"(msr));
}

static inline bool smp_hw_has_x2apic(void) {
    if (!s_has_cpuid) return false;
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    cpuid(1u, &eax, &ebx, &ecx, &edx);
    return (ecx & (1u << 21)) != 0u;
}

static inline uint32_t smp_read_bsp_apic_id_cpuid(void) {
    if (!s_has_cpuid) return 0u;
    uint32_t eax = 0u, ebx = 0u, ecx = 0u, edx = 0u;
    cpuid(0u, &eax, &ebx, &ecx, &edx);
    if (eax >= 0x0Bu) {
        uint32_t c0 = 0u, b0 = 0u, a0 = 0u, d0 = 0u;
        __asm__ volatile("cpuid" : "=a"(a0), "=b"(b0), "=c"(c0), "=d"(d0) : "a"(0x0Bu), "c"(0u));
        if (b0 != 0u) return d0; /* full 32-bit x2APIC ID */
    }
    if (eax >= 1u) {
        cpuid(1u, &eax, &ebx, &ecx, &edx);
        return (ebx >> 24) & 0xFFu;
    }
    return 0u;
}

static void smp_delay_us(uint32_t us) {
    for (volatile uint32_t i = 0; i < us; i++) {
        io_wait();
    }
}

static void smp_delay_ms(uint32_t ms) {
    for (volatile uint32_t i = 0; i < ms; i++) {
        smp_delay_us(1000);
    }
}

static bool check_cpuid_supported(void) {
    return x86_has_cpuid();
}

static uint8_t checksum_calc(const uint8_t *data, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += data[i];
    }
    return sum;
}

static const void *find_acpi_rsdp_raw(void) {
    /* Scan first 1 KiB of EBDA */
    uint16_t ebda_seg = *(const volatile uint16_t *)0x040E;
    uint32_t ebda_addr = ((uint32_t)ebda_seg) << 4;
    if (ebda_addr >= 0x80000u && ebda_addr <= 0x9FFFFu) {
        uint32_t ebda_end = ebda_addr + 1024u;
        if (ebda_end > 0xA0000u) ebda_end = 0xA0000u;
        for (uint32_t p = ebda_addr; p + 20u <= ebda_end; p += 16u) {
            if (memcmp((const void *)(uintptr_t)p, "RSD PTR ", 8) == 0) {
                if (checksum_calc((const uint8_t *)(uintptr_t)p, 20) == 0) {
                    return (const void *)(uintptr_t)p;
                }
            }
        }
    }

    /* Scan BIOS ROM area 0x000E0000 - 0x000FFFFF */
    for (uint32_t p = 0x000E0000u; p < 0x00100000u; p += 16) {
        if (memcmp((const void *)(uintptr_t)p, "RSD PTR ", 8) == 0) {
            if (checksum_calc((const uint8_t *)(uintptr_t)p, 20) == 0) {
                return (const void *)(uintptr_t)p;
            }
        }
    }

    return NULL;
}

static bool parse_acpi_madt(void) {
    const void *raw_rsdp = find_acpi_rsdp_raw();
    if (!raw_rsdp) {
        serial_printf("[smp] ACPI RSDP not found\n");
        return false;
    }

    acpi_rsdp_t rsdp;
    acpi_rsdp_init(&rsdp);
    acpi_rsdp_from_raw(&rsdp, raw_rsdp);

    serial_printf("[smp] Found ACPI RSDP at 0x%x (OEM: %s)\n", (uint32_t)(uintptr_t)raw_rsdp, rsdp.oem_id ? rsdp.oem_id : "");

    const uint8_t *raw_rsdt = (const uint8_t *)(uintptr_t)rsdp.rsdt_addr;
    if (!raw_rsdt || memcmp(raw_rsdt, "RSDT", 4) != 0) {
        serial_printf("[smp] Invalid RSDT at 0x%x\n", rsdp.rsdt_addr);
        acpi_rsdp_free(&rsdp);
        return false;
    }

    acpi_sdt_header_t rsdt;
    acpi_sdt_header_init(&rsdt);
    acpi_sdt_header_from_raw(&rsdt, raw_rsdt);

    if (rsdt.length < ACPI_SDT_HEADER_HW_SIZE || rsdt.length > 0x00100000u ||
        checksum_calc(raw_rsdt, rsdt.length) != 0) {
        serial_printf("[smp] Invalid RSDT checksum at 0x%x\n", rsdp.rsdt_addr);
        acpi_sdt_header_free(&rsdt);
        acpi_rsdp_free(&rsdp);
        return false;
    }

    uint32_t entry_count = (rsdt.length > ACPI_SDT_HEADER_HW_SIZE) ? ((rsdt.length - ACPI_SDT_HEADER_HW_SIZE) / sizeof(uint32_t)) : 0;
    const uint32_t *tables = (const uint32_t *)(raw_rsdt + ACPI_SDT_HEADER_HW_SIZE);

    const void *raw_madt = NULL;
    for (uint32_t i = 0; i < entry_count; i++) {
        const uint8_t *tbl = (const uint8_t *)(uintptr_t)tables[i];
        if (tbl && memcmp(tbl, "APIC", 4) == 0) {
            uint32_t tbl_len = *(const uint32_t *)(tbl + 4);
            if (tbl_len >= ACPI_SDT_HEADER_HW_SIZE && tbl_len <= 0x00100000u &&
                checksum_calc(tbl, tbl_len) == 0) {
                raw_madt = tbl;
                break;
            }
        }
    }

    if (!raw_madt) {
        serial_printf("[smp] MADT (APIC table) not found in RSDT\n");
        acpi_sdt_header_free(&rsdt);
        acpi_rsdp_free(&rsdp);
        return false;
    }

    acpi_madt_t madt;
    acpi_madt_init(&madt);
    acpi_madt_from_raw(&madt, raw_madt);

    s_madt_addr = (uint32_t)(uintptr_t)raw_madt;
    smp_lapic_base = madt.lapic_addr ? madt.lapic_addr : LAPIC_DEFAULT_BASE;
    serial_printf("[smp] Found ACPI MADT at 0x%x, LAPIC Base = 0x%x\n",
                  (uint32_t)(uintptr_t)raw_madt, smp_lapic_base);

    uint32_t bsp_lapic_id = smp_read_bsp_apic_id_cpuid();
    bool have_bsp_id = s_has_cpuid;

    /* Check if bios left x2APIC enabled or if MADT carries Type 9 entries */
    if (s_has_cpuid) {
        s_x2apic_supported = smp_hw_has_x2apic();
        if (s_x2apic_supported) {
            uint32_t alo = 0u, ahi = 0u;
            cpu_get_msr(IA32_APIC_BASE_MSR, &alo, &ahi);
            if ((alo & APIC_BASE_X2APIC_BIT) != 0u) {
                smp_x2apic_active = 1u;
            }
        }
    }

    const uint8_t *ptr = (const uint8_t *)raw_madt + ACPI_MADT_HW_SIZE;
    const uint8_t *end = (const uint8_t *)raw_madt + madt.header.length;
    uint32_t prev_cpu_count = cpu_count;
    bool found_bsp = false;

    while (ptr < end) {
        uint8_t type = ptr[0];
        uint8_t len = ptr[1];
        if (len < 2 || ptr + len > end) break;

        if (type == 0 && len >= 8) {
            uint8_t acpi_id = ptr[2];
            uint8_t apic_id = ptr[3];
            uint32_t flags = *(const uint32_t *)(ptr + 4);

            bool enabled = (flags & 1) != 0;
            if (cpu_count < 8u || apic_id == bsp_lapic_id) {
                serial_printf("[smp]   ACPI Processor ID=%u, APIC ID=%u, Enabled=%s\n",
                              acpi_id, apic_id, enabled ? "yes" : "no");
            }

            if (enabled) {
                bool dup = false;
                for (uint32_t k = prev_cpu_count; k < cpu_count; k++) {
                    if (cpus[k].lapic_id == apic_id) { dup = true; break; }
                }
                if (!dup) {
                    bool is_bsp = have_bsp_id ? (apic_id == bsp_lapic_id) : (cpu_count == prev_cpu_count);
                    if (is_bsp) found_bsp = true;
                    smp_add_cpu(apic_id, is_bsp);
                }
            }
        } else if (type == 9 && len >= 16) {
            uint32_t x2apic_id = *(const uint32_t *)(ptr + 4);
            uint32_t flags = *(const uint32_t *)(ptr + 8);
            uint32_t acpi_uid = *(const uint32_t *)(ptr + 12);
            bool enabled = (flags & 1u) != 0u;
            if (enabled) {
                if (s_x2apic_supported) {
                    smp_x2apic_active = 1u;
                }
                bool dup = false;
                for (uint32_t k = prev_cpu_count; k < cpu_count; k++) {
                    if (cpus[k].lapic_id == x2apic_id) { dup = true; break; }
                }
                if (!dup) {
                    if (cpu_count < 8u || x2apic_id == bsp_lapic_id) {
                        serial_printf("[smp]   ACPI x2APIC UID=%u, x2APIC ID=%u, Enabled=yes\n",
                                      acpi_uid, x2apic_id);
                    }
                    bool is_bsp = have_bsp_id ? (x2apic_id == bsp_lapic_id) : (cpu_count == prev_cpu_count);
                    if (is_bsp) found_bsp = true;
                    smp_add_cpu(x2apic_id, is_bsp);
                }
            }
        }
        ptr += len;
    }

    if (!found_bsp && cpu_count > prev_cpu_count) {
        cpus[prev_cpu_count].is_bsp = true;
        cpus[prev_cpu_count].is_online = true;
    }

    acpi_madt_free(&madt);
    acpi_sdt_header_free(&rsdt);
    acpi_rsdp_free(&rsdp);

    if (cpu_count > prev_cpu_count) {
        s_madt_enumerated = true;
        s_madt_cpu_count = cpu_count - prev_cpu_count;
        arch_status.acpi_madt_enumeration = SMP_STATUS_ACTIVE;
        return true;
    }

    arch_status.acpi_madt_enumeration = SMP_STATUS_INACTIVE;
    return false;
}

static bool parse_mp_table(void) {
    /* Scan 0x000F0000 - 0x000FFFFF for "_MP_" */
    const void *raw_mp = NULL;
    for (uint32_t p = 0x000F0000u; p < 0x00100000u; p += 16) {
        if (memcmp((const void *)(uintptr_t)p, "_MP_", 4) == 0) {
            if (checksum_calc((const uint8_t *)(uintptr_t)p, MP_FLOATING_POINTER_HW_SIZE) == 0) {
                raw_mp = (const void *)(uintptr_t)p;
                break;
            }
        }
    }

    if (!raw_mp) {
        return false;
    }

    mp_floating_pointer_t mp;
    mp_floating_pointer_init(&mp);
    mp_floating_pointer_from_raw(&mp, raw_mp);

    s_mp_table_addr = (uint32_t)(uintptr_t)raw_mp;
    serial_printf("[smp] Found MP Floating Pointer at 0x%x\n", (uint32_t)(uintptr_t)raw_mp);
    if (mp.phys_addr != 0) {
        const uint8_t *cfg = (const uint8_t *)(uintptr_t)mp.phys_addr;
        if (memcmp(cfg, "PCMP", 4) == 0) {
            uint16_t cfg_len = *(const uint16_t *)(cfg + 4);
            if (cfg_len >= 44 && checksum_calc(cfg, cfg_len) == 0) {
            uint16_t count = *(const uint16_t *)(cfg + 34);
            const uint8_t *entry = cfg + 44;
            const uint8_t *cfg_end = cfg + cfg_len;
            uint32_t prev_cpu_count = cpu_count;
            bool found_bsp = false;
            for (uint16_t i = 0; i < count && entry < cfg_end; i++) {
                size_t elen = (entry[0] == 0) ? 20u : 8u;
                if ((size_t)(cfg_end - entry) < elen) break;
                if (entry[0] == 0) {
                    uint8_t flags = entry[3];
                    if (flags & 1) {
                        bool is_bsp = (flags & 2) != 0;
                        if (is_bsp) found_bsp = true;
                        smp_add_cpu(entry[1], is_bsp);
                    }
                }
                entry += elen;
            }
            if (!found_bsp && cpu_count > prev_cpu_count) {
                cpus[prev_cpu_count].is_bsp = true;
                cpus[prev_cpu_count].is_online = true;
            }
            if (cpu_count > prev_cpu_count) {
                s_mp_table_enumerated = true;
                s_mp_cpu_count = cpu_count - prev_cpu_count;
                arch_status.mp_table_fallback = SMP_STATUS_ACTIVE;
                mp_floating_pointer_free(&mp);
                return true;
            }
            }
        }
    }

    mp_floating_pointer_free(&mp);
    arch_status.mp_table_fallback = SMP_STATUS_INACTIVE;
    return false;
}

static void probe_cpuid_capabilities(void) {
    if (!check_cpuid_supported()) {
        s_has_cpuid = false;
        s_has_apic = false;
        s_has_htt = false;
        arch_status.cpu_capability_detection = SMP_STATUS_BLOCKED;
        return;
    }

    s_has_cpuid = true;
    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);

    char *vbuf = (char *)kmalloc(13u);
    if (vbuf) {
        *(uint32_t *)(vbuf + 0) = ebx;
        *(uint32_t *)(vbuf + 4) = edx;
        *(uint32_t *)(vbuf + 8) = ecx;
        vbuf[12] = '\0';
        smp_dyn_str_set(&s_cpu_vendor, &s_cpu_vendor_len, &s_cpu_vendor_cap, vbuf, 12);
        kfree(vbuf);
    }

    if (eax >= 1) {
        cpuid(1, &eax, &ebx, &ecx, &edx);
        s_has_apic = (edx & (1 << 9)) != 0;
        s_has_htt  = (edx & (1 << 28)) != 0;
    }

    arch_status.cpu_capability_detection = (s_has_cpuid && s_has_apic) ? SMP_STATUS_ACTIVE : SMP_STATUS_BLOCKED;
}

static void detect_via_cpuid(void) {
    probe_cpuid_capabilities();
    if (!s_has_cpuid) {
        serial_printf("[smp] CPUID instruction not supported\n");
        return;
    }

    serial_printf("[smp] CPUID Vendor: %s\n", s_cpu_vendor ? s_cpu_vendor : "Unknown");

    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);
    if (eax >= 1) {
        cpuid(1, &eax, &ebx, &ecx, &edx);
        uint32_t max_cores = (ebx >> 16) & 0xFF;

        serial_printf("[smp] CPUID Features: APIC=%s, HTT=%s, Max Logical CPUs=%u\n",
                      s_has_apic ? "yes" : "no", s_has_htt ? "yes" : "no", max_cores);

        if (cpu_count == 0) {
            uint32_t detected = (max_cores > 0) ? max_cores : 1;
            for (uint32_t i = 0; i < detected; i++) {
                smp_add_cpu(i, (i == 0));
            }
        }
    }
}

static void verify_per_cpu_stacks(void) {
    if (cpu_count == 0) {
        s_stacks_allocated = false;
        arch_status.per_cpu_structures = SMP_STATUS_BLOCKED;
        return;
    }
    uint32_t valid = 0;
    for (uint32_t i = 0; i < cpu_count; i++) {
        if (cpus[i].stack_base != 0 && cpus[i].stack_top > cpus[i].stack_base) {
            valid++;
        }
    }
    s_stacks_allocated = (valid == cpu_count);
    arch_status.per_cpu_structures = s_stacks_allocated ? SMP_STATUS_ACTIVE : SMP_STATUS_BLOCKED;
}

static void verify_atomic_spinlocks(void) {
    spinlock_t test_lock = {0};
    s_atomic_locks_verified = false;
    if (spin_trylock(&test_lock)) {
        if (!spin_trylock(&test_lock)) {
            spin_unlock(&test_lock);
            if (test_lock.lock == 0) {
                s_atomic_locks_verified = true;
            }
        } else {
            spin_unlock(&test_lock);
        }
    }
    arch_status.atomic_spinlocks = s_atomic_locks_verified ? SMP_STATUS_ACTIVE : SMP_STATUS_BLOCKED;
}

static void init_per_cpu_stacks(void) {
    uint32_t ap_fallback_idx = 0;
    for (uint32_t i = 0; i < cpu_count; i++) {
        if (cpus[i].is_bsp) {
            cpus[i].stack_base = 0x4FC000u;
            cpus[i].stack_top = 0x500000u;
            continue;
        }
        void *stack = memory_map_alloc(16384, 4096);
        if (stack) {
            cpus[i].stack_base = (ipo_vaddr_t)(uintptr_t)stack;
            cpus[i].stack_top = cpus[i].stack_base + 16384u;
        } else {
            cpus[i].stack_base = (ipo_vaddr_t)(0x500000u + ap_fallback_idx * 0x10000u);
            cpus[i].stack_top = cpus[i].stack_base + 0x10000u;
            ap_fallback_idx++;
        }
    }
}

static void smp_lapic_enable(void) {
    if (!s_has_cpuid || !s_has_apic) return;
    uint32_t lo, hi;
    cpu_get_msr(IA32_APIC_BASE_MSR, &lo, &hi);
    /* Intel SDM Vol. 3A §10.12.1: never transition (EN=0,EXTD=0) directly to (EN=1,EXTD=1) */
    if ((lo & APIC_BASE_ENABLE_BIT) == 0u) {
        lo |= APIC_BASE_ENABLE_BIT;
        cpu_set_msr(IA32_APIC_BASE_MSR, lo, hi);
    }
    if (smp_x2apic_active && s_x2apic_supported && (lo & APIC_BASE_X2APIC_BIT) == 0u) {
        lo |= APIC_BASE_X2APIC_BIT;
        cpu_set_msr(IA32_APIC_BASE_MSR, lo, hi);
    }

    if (smp_x2apic_active) {
        uint32_t slo = 0u, shi = 0u;
        cpu_get_msr(X2APIC_MSR_SVR, &slo, &shi);
        cpu_set_msr(X2APIC_MSR_SVR, (slo & ~0xFFu) | 0x1FFu, 0u);
        cpu_set_msr(X2APIC_MSR_TPR, 0u, 0u);
        return;
    }

    volatile uint32_t *svr = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_SVR_REG);
    *svr = (*svr & ~0xFFu) | 0x1FFu;

    volatile uint32_t *tpr = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_TPR_REG);
    *tpr = 0;
}

static void smp_prepare_trampoline(void) {
    uint32_t len = (uint32_t)(smp_trampoline_end - smp_trampoline_start);
    if (len > 0u && len <= 0x180u) {
        memset((void *)(ipo_vaddr_t)SMP_TRAMPOLINE_ADDR, 0, 512u);
        memcpy((void *)(ipo_vaddr_t)SMP_TRAMPOLINE_ADDR, smp_trampoline_start, len);
        serial_printf("[smp] Copied AP trampoline (%u bytes) to physical 0x%08x\n",
                      len, SMP_TRAMPOLINE_ADDR);
    } else {
        serial_printf("[smp] Warning: AP trampoline size %u exceeds 0x180 mailbox offset!\n", len);
    }
}

static void smp_lapic_wait_icr(volatile uint32_t *icr_low) {
    uint32_t timeout = 50000;
    while ((*icr_low & (1u << 12)) && timeout > 0) {
        __builtin_ia32_pause();
        timeout--;
    }
}

static spinlock_t s_ipi_lock = {0};

void smp_send_ipi(uint32_t target_lapic_id, uint8_t vector) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_ipi_lock);
    if (smp_x2apic_active) {
        __asm__ volatile("mfence" ::: "memory");
        cpu_set_msr(X2APIC_MSR_ICR, (0x00004000u | vector), target_lapic_id);
        spin_unlock_irqrestore(&s_ipi_lock, irq_flags);
        return;
    }
    volatile uint32_t *icr_high = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_HIGH);
    volatile uint32_t *icr_low  = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_LOW);

    smp_lapic_wait_icr(icr_low);

    *icr_high = (target_lapic_id << 24);
    *icr_low  = (0x00004000u | vector);

    smp_lapic_wait_icr(icr_low);
    spin_unlock_irqrestore(&s_ipi_lock, irq_flags);
}

void smp_send_broadcast_ipi(uint8_t vector) {
    ipo_reg_t irq_flags = spin_lock_irqsave(&s_ipi_lock);
    if (smp_x2apic_active) {
        /* Destination Shorthand 11b: all excluding self */
        __asm__ volatile("mfence" ::: "memory");
        cpu_set_msr(X2APIC_MSR_ICR, (0x000C4000u | vector), 0u);
        spin_unlock_irqrestore(&s_ipi_lock, irq_flags);
        return;
    }
    volatile uint32_t *icr_low = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_LOW);

    smp_lapic_wait_icr(icr_low);

    /* Destination Shorthand 11b: all excluding self */
    *icr_low = (0x000C4000u | vector);

    smp_lapic_wait_icr(icr_low);
    spin_unlock_irqrestore(&s_ipi_lock, irq_flags);
}

typedef struct {
    volatile uint32_t state;
    uint32_t          task_id;
    uint32_t          requested_cpu;
    uint32_t          assigned_cpu;
    volatile uint32_t executed_cpu;
    volatile uint32_t executed_lapic_id;
    volatile ipo_uarg_t return_value;
    volatile uint32_t exec_ticks;
    volatile uint8_t  orphaned;
    volatile uint32_t waiters;
    volatile uint8_t  in_work_item;
    ipo_paddr_t       caller_cr3;
    smp_work_fn_t     fn;
    uintptr_t         arg;
} smp_work_item_t;

typedef struct {
    volatile smp_par_fn_t fn;
    void                 *ctx;
    volatile uint32_t     total_items;
    volatile uint32_t     chunk_size;
    volatile uint32_t     next_item;
    volatile uint32_t     in_flight;
    volatile bool         active;
} smp_par_job_t;

static smp_par_job_t s_par_job = {0};
static volatile uint32_t s_par_busy = 0u;
static volatile int32_t  s_par_owner = -1;
static volatile uint32_t s_tlb_owner = 0xFFFFFFFFu;
static volatile uint32_t s_wake_rr_cursor = 1u;
static volatile uint32_t s_work_active_cpus_cap = 0u;
static volatile uint8_t *s_cpu_in_work_item = NULL;

typedef struct {
    volatile smp_task_fn_t fn;
    void *arg;
    volatile uint8_t *done_flags;
    size_t flags_cap;
    volatile uint32_t in_flight;
    volatile bool active;
} smp_task_desc_t;

typedef struct {
    volatile ipo_paddr_t root_paddr;
    volatile ipo_vaddr_t vaddr;
    volatile bool        flush_all;
    volatile bool        check_cr3_in_use;
    volatile uint32_t    cr3_in_use_matches;
    volatile bool        active;
    volatile uint32_t    in_flight;
    volatile uint8_t    *ack_flags;
    size_t               ack_cap;
} smp_tlb_shootdown_req_t;

static smp_task_desc_t s_broadcast_task = {0};
static spinlock_t s_task_lock = {0};
static smp_tlb_shootdown_req_t s_tlb_req = {0};
static volatile uint32_t s_tlb_busy = 0u;
static volatile uint32_t s_preempt_bsp_depth = 0u;
static volatile uint32_t *s_preempt_depth = NULL;
static size_t s_preempt_depth_cap = 0u;
static volatile ipo_paddr_t s_smp_kernel_cr3 = 0u;
static volatile uint32_t s_ap_preempt_mask = 0u;

static void smp_init_preempt_depth(uint32_t count) {
    if (count == 0u) count = 1u;
    if (count <= s_preempt_depth_cap && s_preempt_depth) return;
    size_t ncap = (s_preempt_depth_cap == 0u) ? 4u : s_preempt_depth_cap;
    while (ncap < (size_t)count) ncap *= 2u;
    volatile uint32_t *arr = (volatile uint32_t *)kmalloc(ncap * sizeof(uint32_t));
    if (!arr) return;
    memset((void *)arr, 0, ncap * sizeof(uint32_t));
    if (s_preempt_depth && s_preempt_depth_cap > 0u) {
        memcpy((void *)arr, (const void *)s_preempt_depth, s_preempt_depth_cap * sizeof(uint32_t));
        kfree((void *)s_preempt_depth);
    } else {
        arr[0] = s_preempt_bsp_depth;
    }
    __atomic_store_n(&s_preempt_depth_cap, ncap, __ATOMIC_RELEASE);
    __atomic_store_n(&s_preempt_depth, arr, __ATOMIC_RELEASE);
}

static inline volatile uint32_t *smp_preempt_slot(uint32_t cpu) {
    volatile uint32_t *arr = __atomic_load_n(&s_preempt_depth, __ATOMIC_ACQUIRE);
    size_t cap = __atomic_load_n(&s_preempt_depth_cap, __ATOMIC_ACQUIRE);
    if (arr && (size_t)cpu < cap) return &arr[cpu];
    return (cpu == 0u) ? &s_preempt_bsp_depth : NULL;
}

void smp_preempt_disable(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    volatile uint32_t *slot = smp_preempt_slot(cpu);
    if (slot) {
        __atomic_add_fetch(slot, 1u, __ATOMIC_ACQ_REL);
    }
    irq_restore(flags);
}

void smp_preempt_enable(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    volatile uint32_t *slot = smp_preempt_slot(cpu);
    if (slot) {
        uint32_t cur = __atomic_load_n(slot, __ATOMIC_RELAXED);
        if (cur > 0u) {
            __atomic_sub_fetch(slot, 1u, __ATOMIC_ACQ_REL);
        }
    }
    irq_restore(flags);
}

bool smp_is_preempt_disabled(void) {
    ipo_reg_t flags = irq_save();
    uint32_t cpu = smp_get_current_cpu_id();
    volatile uint32_t *slot = smp_preempt_slot(cpu);
    bool dis = slot && (__atomic_load_n(slot, __ATOMIC_ACQUIRE) != 0u);
    irq_restore(flags);
    return dis;
}

static void smp_service_tlb_shootdown(uint32_t self_id) {
    if (!__atomic_load_n(&s_tlb_req.active, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_fetch_add(&s_tlb_req.in_flight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_tlb_req.active, __ATOMIC_ACQUIRE)) {
        if (s_tlb_req.ack_flags && self_id < s_tlb_req.ack_cap &&
            !__atomic_load_n(&s_tlb_req.ack_flags[self_id], __ATOMIC_ACQUIRE)) {
            if (arch_mmu_is_paging_enabled()) {
                ipo_paddr_t target_root = s_tlb_req.root_paddr & ~(ipo_paddr_t)0xFFFu;
                ipo_paddr_t cur_root = arch_mmu_get_root() & ~(ipo_paddr_t)0xFFFu;
                if (target_root == 0u || cur_root == target_root) {
                    if (s_tlb_req.flush_all) {
                        arch_mmu_flush_all();
                    } else {
                        arch_mmu_flush_page(s_tlb_req.vaddr);
                    }
                    if (s_tlb_req.check_cr3_in_use && target_root != 0u && cur_root == target_root) {
                        bool running_work = (s_cpu_in_work_item && self_id < s_work_active_cpus_cap &&
                                             __atomic_load_n(&s_cpu_in_work_item[self_id], __ATOMIC_ACQUIRE) != 0u);
                        if (!process_get_current() && !running_work &&
                            s_smp_kernel_cr3 != 0u && s_smp_kernel_cr3 != target_root) {
                            arch_mmu_set_root(s_smp_kernel_cr3);
                        } else {
                            __atomic_fetch_add(&s_tlb_req.cr3_in_use_matches, 1u, __ATOMIC_SEQ_CST);
                        }
                    }
                }
            }
            __atomic_store_n(&s_tlb_req.ack_flags[self_id], 1u, __ATOMIC_RELEASE);
        }
    }
    __atomic_fetch_sub(&s_tlb_req.in_flight, 1u, __ATOMIC_SEQ_CST);
}

static volatile uint8_t *s_ap_preempt_flags = NULL;
static uint32_t          s_ap_preempt_cap = 0u;

void smp_send_ap_preempt_ipi(void) {
    if (smp_lapic_base && active_cpu_count > 1u) {
        if (s_ap_preempt_flags) {
            for (uint32_t i = 1u; i < s_ap_preempt_cap; i++) {
                if (i < cpu_count && __atomic_load_n(&cpus[i].is_online, __ATOMIC_RELAXED)) {
                    __atomic_store_n(&s_ap_preempt_flags[i], 1u, __ATOMIC_RELEASE);
                }
            }
        }
        smp_send_broadcast_ipi(SMP_IPI_VECTOR);
    }
}

static void smp_service_par_job(uint32_t self_id) {
    if (!__atomic_load_n(&s_par_job.active, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_fetch_add(&s_par_job.in_flight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_par_job.active, __ATOMIC_ACQUIRE)) {
        smp_par_fn_t fn = __atomic_load_n(&s_par_job.fn, __ATOMIC_ACQUIRE);
        void *ctx = s_par_job.ctx;
        uint32_t total = __atomic_load_n(&s_par_job.total_items, __ATOMIC_ACQUIRE);
        uint32_t chunk = __atomic_load_n(&s_par_job.chunk_size, __ATOMIC_ACQUIRE);
        if (fn && chunk > 0u) {
            for (;;) {
                uint32_t start = __atomic_fetch_add(&s_par_job.next_item, chunk, __ATOMIC_RELAXED);
                if (start >= total) break;
                uint32_t end = start + chunk;
                if (end < start || end > total) end = total;
                fn(start, end, self_id, ctx);
                if (self_id < cpu_count) {
                    __atomic_fetch_add(&cpus[self_id].parallel_strips_run, 1u, __ATOMIC_RELAXED);
                }
            }
        }
    }
    __atomic_fetch_sub(&s_par_job.in_flight, 1u, __ATOMIC_SEQ_CST);
}

static void smp_service_broadcast_task(uint32_t cpu_id) {
    if (!__atomic_load_n(&s_broadcast_task.active, __ATOMIC_ACQUIRE)) {
        return;
    }
    __atomic_fetch_add(&s_broadcast_task.in_flight, 1u, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&s_broadcast_task.active, __ATOMIC_ACQUIRE) &&
        s_broadcast_task.fn && s_broadcast_task.done_flags &&
        cpu_id < s_broadcast_task.flags_cap && cpu_id < cpu_count &&
        !__atomic_load_n(&s_broadcast_task.done_flags[cpu_id], __ATOMIC_ACQUIRE)) {
        s_broadcast_task.fn(cpu_id, s_broadcast_task.arg);
        __atomic_store_n(&s_broadcast_task.done_flags[cpu_id], 1u, __ATOMIC_SEQ_CST);
    }
    __atomic_fetch_sub(&s_broadcast_task.in_flight, 1u, __ATOMIC_SEQ_CST);
}

void smp_set_cpu_idle(uint32_t cpu_id, bool idle) {
    if (cpu_id < cpu_count) {
        __atomic_store_n(&cpus[cpu_id].is_idle, idle ? 1u : 0u, __ATOMIC_RELEASE);
    }
}

void smp_note_cpu_sched_thread(uint32_t cpu_id) {
    if (cpu_id < cpu_count) {
        __atomic_fetch_add(&cpus[cpu_id].sched_threads_run, 1u, __ATOMIC_RELAXED);
    }
}

bool smp_wake_one_idle_ap(void) {
    if (!smp_lapic_base || active_cpu_count <= 1u || cpu_count <= 1u) return false;
    uint32_t self_id = smp_get_current_cpu_id();
    uint32_t start = __atomic_load_n(&s_wake_rr_cursor, __ATOMIC_RELAXED);
    if (start == 0u || start >= cpu_count) start = 1u;
    for (uint32_t step = 0u; step < cpu_count; step++) {
        uint32_t cand = (start + step) % cpu_count;
        if (cand == 0u || cand == self_id) continue;
        if (!__atomic_load_n(&cpus[cand].is_online, __ATOMIC_ACQUIRE)) continue;
        if (__atomic_exchange_n(&cpus[cand].is_idle, 0u, __ATOMIC_ACQ_REL) != 0u) {
            uint32_t next_c = cand + 1u;
            if (next_c >= cpu_count) next_c = 1u;
            __atomic_store_n(&s_wake_rr_cursor, next_c, __ATOMIC_RELAXED);
            __atomic_fetch_add(&cpus[cand].idle_wake_ipis, 1u, __ATOMIC_RELAXED);
            smp_send_ipi(cpus[cand].lapic_id, SMP_IPI_VECTOR);
            return true;
        }
    }
    return false;
}

void smp_wake_up_to_idle_aps(uint32_t max_aps) {
    if (!smp_lapic_base || active_cpu_count <= 1u || cpu_count <= 1u || max_aps == 0u) return;
    uint32_t self_id = smp_get_current_cpu_id();
    uint32_t woken = 0u;
    for (uint32_t cand = 1u; cand < cpu_count && woken < max_aps; cand++) {
        if (cand == self_id) continue;
        if (!__atomic_load_n(&cpus[cand].is_online, __ATOMIC_ACQUIRE)) continue;
        if (__atomic_exchange_n(&cpus[cand].is_idle, 0u, __ATOMIC_ACQ_REL) != 0u) {
            __atomic_fetch_add(&cpus[cand].idle_wake_ipis, 1u, __ATOMIC_RELAXED);
            smp_send_ipi(cpus[cand].lapic_id, SMP_IPI_VECTOR);
            woken++;
        }
    }
    /* If fewer idle APs than needed, nudge additional online APs (not exceeding max_aps) */
    for (uint32_t cand = 1u; cand < cpu_count && woken < max_aps; cand++) {
        if (cand == self_id) continue;
        if (!__atomic_load_n(&cpus[cand].is_online, __ATOMIC_ACQUIRE)) continue;
        __atomic_fetch_add(&cpus[cand].idle_wake_ipis, 1u, __ATOMIC_RELAXED);
        smp_send_ipi(cpus[cand].lapic_id, SMP_IPI_VECTOR);
        woken++;
    }
}

void smp_parallel_for(uint32_t total_items, uint32_t min_chunk, smp_par_fn_t fn, void *ctx) {
    if (!fn || total_items == 0u) return;
    if (min_chunk == 0u) min_chunk = 1u;
    uint32_t self_id = smp_get_current_cpu_id();

    if (total_items <= min_chunk || active_cpu_count <= 1u || !smp_lapic_base) {
        fn(0u, total_items, self_id, ctx);
        if (self_id < cpu_count) {
            __atomic_fetch_add(&cpus[self_id].parallel_strips_run, 1u, __ATOMIC_RELAXED);
        }
        return;
    }

    ipo_reg_t fl = irq_save();
    bool irq_on = ((fl & 0x200u) != 0u);
    irq_restore(fl);
    if (!irq_on ||
        __atomic_load_n(&s_par_owner, __ATOMIC_ACQUIRE) == (int32_t)self_id ||
        __atomic_exchange_n(&s_par_busy, 1u, __ATOMIC_ACQUIRE) != 0u) {
        fn(0u, total_items, self_id, ctx);
        if (self_id < cpu_count) {
            __atomic_fetch_add(&cpus[self_id].parallel_strips_run, 1u, __ATOMIC_RELAXED);
        }
        return;
    }

    __atomic_store_n(&s_par_owner, (int32_t)self_id, __ATOMIC_RELEASE);
    uint32_t max_chunks = total_items / min_chunk;
    if (max_chunks == 0u) max_chunks = 1u;
    uint32_t want_workers = active_cpu_count;
    if (want_workers > max_chunks) want_workers = max_chunks;
    uint32_t chunk = min_chunk;
    if (want_workers > 1u) {
        /* Aim for ~2 chunks/worker for dynamic load balance without excessive atomic traffic */
        uint32_t target = (total_items + (want_workers * 2u - 1u)) / (want_workers * 2u);
        if (target > chunk) chunk = target;
    }

    s_par_job.ctx = ctx;
    __atomic_store_n(&s_par_job.total_items, total_items, __ATOMIC_RELEASE);
    __atomic_store_n(&s_par_job.chunk_size, chunk, __ATOMIC_RELEASE);
    __atomic_store_n(&s_par_job.next_item, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_par_job.fn, fn, __ATOMIC_RELEASE);
    __atomic_store_n(&s_par_job.active, true, __ATOMIC_RELEASE);

    if (want_workers > 1u) {
        smp_wake_up_to_idle_aps(want_workers - 1u);
    }

    for (;;) {
        uint32_t start = __atomic_fetch_add(&s_par_job.next_item, chunk, __ATOMIC_RELAXED);
        if (start >= total_items) break;
        uint32_t end = start + chunk;
        if (end < start || end > total_items) end = total_items;
        fn(start, end, self_id, ctx);
        if (self_id < cpu_count) {
            __atomic_fetch_add(&cpus[self_id].parallel_strips_run, 1u, __ATOMIC_RELAXED);
        }
    }

    __atomic_store_n(&s_par_job.active, false, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_par_job.in_flight, __ATOMIC_SEQ_CST) > 0u) {
        __builtin_ia32_pause();
    }
    __atomic_store_n(&s_par_job.fn, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&s_par_owner, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&s_par_busy, 0u, __ATOMIC_RELEASE);
}

void smp_ipi_handler(void) {
    uint32_t id = smp_get_current_cpu_id();
    if (ipi_received_count != NULL && id < cpu_count) {
        __atomic_fetch_add(&ipi_received_count[id], 1, __ATOMIC_SEQ_CST);
    }
    smp_service_tlb_shootdown(id);
    smp_service_broadcast_task(id);
    smp_service_par_job(id);
    bool preempt_due = (id != 0u && s_ap_preempt_flags && id < s_ap_preempt_cap &&
                        __atomic_exchange_n(&s_ap_preempt_flags[id], 0u, __ATOMIC_ACQ_REL) != 0u);
    if (preempt_due && process_in_process_context() &&
        !smp_is_preempt_disabled() &&
        !putchar_is_locked() && !audio_is_locked() && !wm_is_locked_by_current_cpu() &&
        !ipc_is_locked() && !ipo_fs_is_locked()) {
        process_yield_kernel();
    }
}

uint32_t smp_get_ipi_count(uint32_t cpu_id) {
    if (ipi_received_count != NULL && cpu_id < cpu_count) return ipi_received_count[cpu_id];
    return 0;
}
static spinlock_t s_work_lock = {0};
static smp_work_item_t **s_work_items = NULL;
static uint32_t s_work_cap = 0u;
static uint32_t s_next_work_task_id = 1u;
static uint32_t s_rr_ap_cursor = 1u;

uint32_t smp_get_hw_lapic_id(void) {
    if (smp_x2apic_active) {
        uint32_t lo = 0u, hi = 0u;
        cpu_get_msr(X2APIC_MSR_ID, &lo, &hi);
        return lo;
    }
    if (smp_lapic_base) {
        volatile uint32_t *lapic_id_reg = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ID_REG);
        return (*lapic_id_reg >> 24) & 0xFFu;
    }
    return 0u;
}

static void smp_execute_queued_work_for_cpu(uint32_t cpu_id) {
    for (;;) {
        smp_work_item_t *item = NULL;
        ipo_reg_t irq_flags = spin_lock_irqsave(&s_work_lock);
        for (uint32_t i = 0; i < s_work_cap; i++) {
            smp_work_item_t *cand = s_work_items[i];
            if (cand &&
                (cand->assigned_cpu == cpu_id || cand->requested_cpu == SMP_CPU_ANY) &&
                __atomic_load_n(&cand->state, __ATOMIC_ACQUIRE) == SMP_TASK_STATE_QUEUED) {
                if (cand->assigned_cpu != cpu_id) {
                    if (cand->assigned_cpu < cpu_count && cpus[cand->assigned_cpu].tasks_queued > 0u) {
                        __atomic_fetch_sub(&cpus[cand->assigned_cpu].tasks_queued, 1u, __ATOMIC_SEQ_CST);
                    }
                    cand->assigned_cpu = cpu_id;
                    __atomic_fetch_add(&cpus[cpu_id].tasks_queued, 1u, __ATOMIC_SEQ_CST);
                }
                __atomic_store_n(&cand->state, SMP_TASK_STATE_RUNNING, __ATOMIC_RELEASE);
                item = cand;
                break;
            }
        }
        spin_unlock_irqrestore(&s_work_lock, irq_flags);

        if (!item) {
            break;
        }
        if (cpu_id < cpu_count) {
            __atomic_store_n(&cpus[cpu_id].busy, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&cpus[cpu_id].current_task_id, item->task_id, __ATOMIC_RELEASE);
        }

        uint32_t start_ticks = (cpu_id < cpu_count) ? cpus[cpu_id].ticks : 0u;
        uint32_t hw_lapic = smp_get_hw_lapic_id();

        ipo_paddr_t old_root = 0u;
        bool paging_on = arch_mmu_is_paging_enabled();
        bool switched_cr3 = false;

        if (s_cpu_in_work_item && cpu_id < s_work_active_cpus_cap) {
            __atomic_store_n(&s_cpu_in_work_item[cpu_id], 1u, __ATOMIC_RELEASE);
        }
        if (paging_on && item->caller_cr3 != 0u) {
            old_root = arch_mmu_get_root();
            if (old_root != (item->caller_cr3 & ~(ipo_paddr_t)0xFFFu)) {
                arch_mmu_set_root(item->caller_cr3);
                switched_cr3 = true;
            }
        }

        ipo_uarg_t ret = 0u;
        if (item->fn) {
            ret = item->fn(cpu_id, item->arg);
        }

        if (switched_cr3 && old_root != 0u) {
            arch_mmu_set_root(old_root);
        }
        if (s_cpu_in_work_item && cpu_id < s_work_active_cpus_cap) {
            __atomic_store_n(&s_cpu_in_work_item[cpu_id], 0u, __ATOMIC_RELEASE);
        }

        uint32_t end_ticks = (cpu_id < cpu_count) ? cpus[cpu_id].ticks : 0u;
        item->return_value = ret;
        item->executed_cpu = cpu_id;
        item->executed_lapic_id = hw_lapic;
        item->exec_ticks = (end_ticks >= start_ticks) ? (end_ticks - start_ticks + 1u) : 1u;

        if (cpu_id < cpu_count) {
            __atomic_fetch_add(&cpus[cpu_id].tasks_executed, 1u, __ATOMIC_SEQ_CST);
            if (cpus[cpu_id].tasks_queued > 0u) {
                __atomic_fetch_sub(&cpus[cpu_id].tasks_queued, 1u, __ATOMIC_SEQ_CST);
            }
            __atomic_store_n(&cpus[cpu_id].current_task_id, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&cpus[cpu_id].busy, 0u, __ATOMIC_RELEASE);
        }

        ipo_reg_t done_flags = spin_lock_irqsave(&s_work_lock);
        __atomic_store_n(&item->state, SMP_TASK_STATE_COMPLETED, __ATOMIC_SEQ_CST);
        bool drop = (__atomic_load_n(&item->orphaned, __ATOMIC_ACQUIRE) != 0u &&
                     __atomic_load_n(&item->waiters, __ATOMIC_ACQUIRE) == 0u);
        spin_unlock_irqrestore(&s_work_lock, done_flags);
        if (drop) {
            kfree(item);
        }
    }
}

static void smp_check_and_execute_task(uint32_t cpu_id) {
    smp_service_tlb_shootdown(cpu_id);
    smp_service_broadcast_task(cpu_id);
    smp_service_par_job(cpu_id);
    smp_execute_queued_work_for_cpu(cpu_id);
}

void smp_poll_local_tasks(void) {
    uint32_t self_id = smp_get_current_cpu_id();
    smp_execute_queued_work_for_cpu(self_id);
}

static void smp_enable_paging_cb(uint32_t cpu_id, void *arg) {
    if (cpu_id == 0u) return; /* BSP already enabled paging */
    ipo_paddr_t page_dir = (ipo_paddr_t)(uintptr_t)arg;
    if (page_dir == 0u) return;
    uint32_t levels = arch_mmu_get_paging_levels();
    arch_mmu_enable_paging(page_dir, levels ? levels : 2u);
}

void smp_sync_paging(ipo_paddr_t kernel_cr3) {
    s_smp_kernel_cr3 = kernel_cr3;
    if (active_cpu_count > 1u && kernel_cr3 != 0u) {
        smp_broadcast_task(smp_enable_paging_cb, (void *)(uintptr_t)kernel_cr3);
        serial_printf("[smp] Synchronized hardware paging (CR3=0x%llx) across %u online cores\n",
                      (unsigned long long)kernel_cr3, active_cpu_count);
    }
}

static uint32_t smp_select_auto_cpu_locked(void) {
    if (cpu_count <= 1u || active_cpu_count <= 1u) {
        return 0u;
    }

    uint32_t best_cpu = 0u;
    uint32_t best_score = 0xFFFFFFFFu;
    uint32_t start = s_rr_ap_cursor;
    if (start == 0u || start >= cpu_count) start = 1u;

    for (uint32_t step = 0; step < cpu_count; step++) {
        uint32_t cand = (start + step) % cpu_count;
        if (cand == 0u) continue; /* Prefer secondary AP cores first */
        if (!cpus[cand].is_online) continue;
        uint32_t score = (cpus[cand].busy * 1000u) +
                         (cpus[cand].tasks_queued * 100u) +
                         (cpus[cand].tasks_executed & 0x3Fu);
        if (score < best_score) {
            best_score = score;
            best_cpu = cand;
        }
    }

    if (best_cpu != 0u) {
        s_rr_ap_cursor = best_cpu + 1u;
        if (s_rr_ap_cursor >= cpu_count) s_rr_ap_cursor = 1u;
        return best_cpu;
    }
    return 0u;
}

int smp_submit_task(uint32_t target_cpu, smp_work_fn_t fn, uintptr_t arg,
                    uint32_t flags, uint32_t *out_task_id) {
    (void)flags;
    if (!fn || (uintptr_t)fn < 0x1000u) {
        return SMP_ERR_INVALID_PARAM;
    }

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_work_lock);
    uint32_t assigned = 0u;

    if (target_cpu == SMP_CPU_ANY) {
        assigned = smp_select_auto_cpu_locked();
    } else {
        if (target_cpu >= cpu_count) {
            spin_unlock_irqrestore(&s_work_lock, irq_flags);
            return SMP_ERR_INVALID_CPU;
        }
        if (!cpus[target_cpu].is_online) {
            spin_unlock_irqrestore(&s_work_lock, irq_flags);
            return SMP_ERR_CPU_OFFLINE;
        }
        assigned = target_cpu;
    }

    uint32_t slot = s_work_cap;
    for (uint32_t i = 0; i < s_work_cap; i++) {
        if (s_work_items[i] == NULL) {
            slot = i;
            break;
        }
    }
    if (slot == s_work_cap) {
        uint32_t ncap = (s_work_cap == 0u) ? 16u : (s_work_cap * 2u);
        smp_work_item_t **narr = (smp_work_item_t **)krealloc(
            s_work_items, (size_t)ncap * sizeof(smp_work_item_t *));
        if (!narr) {
            spin_unlock_irqrestore(&s_work_lock, irq_flags);
            return SMP_ERR_QUEUE_FULL;
        }
        memset(&narr[s_work_cap], 0, (size_t)(ncap - s_work_cap) * sizeof(smp_work_item_t *));
        s_work_items = narr;
        slot = s_work_cap;
        s_work_cap = ncap;
    }

    smp_work_item_t *item = (smp_work_item_t *)kmalloc(sizeof(smp_work_item_t));
    if (!item) {
        spin_unlock_irqrestore(&s_work_lock, irq_flags);
        return SMP_ERR_QUEUE_FULL;
    }

    ipo_paddr_t cur_cr3 = arch_mmu_is_paging_enabled() ? arch_mmu_get_root() : 0u;

    memset(item, 0, sizeof(*item));
    item->task_id       = s_next_work_task_id++;
    if (s_next_work_task_id == 0u) s_next_work_task_id = 1u;
    item->requested_cpu = target_cpu;
    item->assigned_cpu  = assigned;
    item->executed_cpu  = 0xFFFFFFFFu;
    item->caller_cr3    = (ipo_paddr_t)cur_cr3;
    item->fn            = fn;
    item->arg           = arg;
    s_work_items[slot]  = item;
    __atomic_fetch_add(&cpus[assigned].tasks_queued, 1u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&item->state, SMP_TASK_STATE_QUEUED, __ATOMIC_SEQ_CST);

    uint32_t tid = item->task_id;
    spin_unlock_irqrestore(&s_work_lock, irq_flags);

    if (out_task_id) *out_task_id = tid;

    if (assigned == smp_get_current_cpu_id()) {
        smp_execute_queued_work_for_cpu(assigned);
    } else if (assigned < cpu_count && cpus[assigned].is_online) {
        smp_send_ipi(cpus[assigned].lapic_id, 0xE0u);
    }

    return SMP_ERR_OK;
}

int smp_wait_task(uint32_t task_id, uint32_t timeout_ms, smp_task_result_t *out_res) {
    if (task_id == 0u) return SMP_ERR_INVALID_PARAM;

    ipo_reg_t irq_flags = spin_lock_irqsave(&s_work_lock);
    smp_work_item_t *target = NULL;
    for (uint32_t i = 0; i < s_work_cap; i++) {
        if (s_work_items[i] && s_work_items[i]->task_id == task_id) {
            target = s_work_items[i];
            __atomic_fetch_add(&target->waiters, 1u, __ATOMIC_ACQ_REL);
            break;
        }
    }
    spin_unlock_irqrestore(&s_work_lock, irq_flags);
    if (!target) return SMP_ERR_NOT_FOUND;

    uint32_t self_id = smp_get_current_cpu_id();
    uint32_t loops = (timeout_ms == 0u) ? 500000u
                   : ((timeout_ms > UINT32_MAX / 2000u) ? UINT32_MAX : (timeout_ms * 2000u));
    while (__atomic_load_n(&target->state, __ATOMIC_ACQUIRE) != SMP_TASK_STATE_COMPLETED) {
        if (target->assigned_cpu == self_id) {
            smp_execute_queued_work_for_cpu(self_id);
        }
        if (loops == 0u) {
            bool free_now = false;
            irq_flags = spin_lock_irqsave(&s_work_lock);
            uint32_t st = __atomic_load_n(&target->state, __ATOMIC_ACQUIRE);
            if (st == SMP_TASK_STATE_COMPLETED) {
                spin_unlock_irqrestore(&s_work_lock, irq_flags);
                break;
            }
            for (uint32_t i = 0; i < s_work_cap; i++) {
                if (s_work_items[i] == target) {
                    s_work_items[i] = NULL;
                    break;
                }
            }
            if (st == SMP_TASK_STATE_QUEUED) {
                if (target->assigned_cpu < cpu_count && cpus[target->assigned_cpu].tasks_queued > 0u) {
                    __atomic_fetch_sub(&cpus[target->assigned_cpu].tasks_queued, 1u, __ATOMIC_SEQ_CST);
                }
                __atomic_store_n(&target->orphaned, 1u, __ATOMIC_SEQ_CST);
            } else {
                __atomic_store_n(&target->orphaned, 1u, __ATOMIC_SEQ_CST);
            }
            uint32_t rem_w = __atomic_sub_fetch(&target->waiters, 1u, __ATOMIC_ACQ_REL);
            if (rem_w == 0u && st != SMP_TASK_STATE_RUNNING) {
                free_now = true;
            }
            spin_unlock_irqrestore(&s_work_lock, irq_flags);
            if (free_now) kfree(target);
            return SMP_ERR_TIMEOUT;
        }
        __builtin_ia32_pause();
        loops--;
    }

    if (out_res) {
        memset(out_res, 0, sizeof(*out_res));
        out_res->task_id           = target->task_id;
        out_res->requested_cpu     = target->requested_cpu;
        out_res->assigned_cpu      = target->assigned_cpu;
        out_res->executed_cpu      = target->executed_cpu;
        out_res->executed_lapic_id = target->executed_lapic_id;
        out_res->state             = target->state;
        out_res->return_value      = target->return_value;
        out_res->exec_ticks        = target->exec_ticks;
    }

    bool free_now = false;
    irq_flags = spin_lock_irqsave(&s_work_lock);
    bool in_table = false;
    for (uint32_t i = 0; i < s_work_cap; i++) {
        if (s_work_items[i] == target) {
            s_work_items[i] = NULL;
            in_table = true;
            break;
        }
    }
    if (in_table) {
        __atomic_store_n(&target->orphaned, 1u, __ATOMIC_SEQ_CST);
    }
    uint32_t rem_w = __atomic_sub_fetch(&target->waiters, 1u, __ATOMIC_ACQ_REL);
    if (rem_w == 0u && __atomic_load_n(&target->orphaned, __ATOMIC_ACQUIRE) != 0u) {
        free_now = true;
    }
    spin_unlock_irqrestore(&s_work_lock, irq_flags);
    if (free_now) kfree(target);
    return SMP_ERR_OK;
}

void smp_broadcast_task(smp_task_fn_t fn, void *arg) {
    if (!fn) return;
    uint32_t self_id = smp_get_current_cpu_id();
    ipo_reg_t irq_flags;
    for (;;) {
        irq_flags = irq_save();
        if (spin_trylock(&s_task_lock)) break;
        irq_restore(irq_flags);
        smp_service_tlb_shootdown(self_id);
        smp_service_broadcast_task(self_id);
        __builtin_ia32_pause();
    }

    if (cpu_count > s_broadcast_task.flags_cap || !s_broadcast_task.done_flags) {
        size_t new_cap = (s_broadcast_task.flags_cap == 0) ? 8 : s_broadcast_task.flags_cap;
        while (new_cap < cpu_count) new_cap *= 2;
        volatile uint8_t *new_f = (volatile uint8_t *)krealloc((void *)s_broadcast_task.done_flags, new_cap);
        if (!new_f) {
            spin_unlock_irqrestore(&s_task_lock, irq_flags);
            return;
        }
        s_broadcast_task.done_flags = new_f;
        s_broadcast_task.flags_cap = new_cap;
    }

    memset((void *)s_broadcast_task.done_flags, 0, cpu_count);
    s_broadcast_task.fn = fn;
    s_broadcast_task.arg = arg;
    __atomic_store_n(&s_broadcast_task.active, true, __ATOMIC_RELEASE);
    if (smp_lapic_base && active_cpu_count > 1u) {
        smp_send_broadcast_ipi(SMP_IPI_VECTOR);
    }

    fn(self_id, arg);
    if (self_id < cpu_count) {
        __atomic_store_n(&s_broadcast_task.done_flags[self_id], 1, __ATOMIC_SEQ_CST);
    }

    uint32_t timeout = 100000u + (cpu_count * 4000u);
    while (timeout > 0) {
        bool all_done = true;
        for (uint32_t i = 0; i < cpu_count; i++) {
            if (cpus[i].is_online && !s_broadcast_task.done_flags[i]) {
                all_done = false;
                break;
            }
        }
        if (all_done) break;
        __builtin_ia32_pause();
        timeout--;
    }

    __atomic_store_n(&s_broadcast_task.active, false, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_broadcast_task.in_flight, __ATOMIC_SEQ_CST) > 0u) {
        __builtin_ia32_pause();
    }
    s_broadcast_task.fn = NULL;
    spin_unlock_irqrestore(&s_task_lock, irq_flags);
}

static void smp_tlb_shootdown_impl(ipo_paddr_t root_paddr, ipo_vaddr_t vaddr,
                                   bool flush_all, bool check_in_use,
                                   uint32_t *out_matches) {
    if (out_matches) *out_matches = 0u;
    if (!arch_mmu_is_paging_enabled()) return;
    if (active_cpu_count <= 1u || cpu_count <= 1u || !smp_lapic_base) {
        if (check_in_use && out_matches && root_paddr != 0u &&
            (arch_mmu_get_root() & ~(ipo_paddr_t)0xFFFu) == (root_paddr & ~(ipo_paddr_t)0xFFFu)) {
            *out_matches = 1u;
        }
        return;
    }

    smp_preempt_disable();
    uint32_t self_id = smp_get_current_cpu_id();
    if (__atomic_load_n(&s_tlb_owner, __ATOMIC_ACQUIRE) == self_id) {
        ipo_paddr_t target_root = root_paddr & ~(ipo_paddr_t)0xFFFu;
        ipo_paddr_t cur_root = arch_mmu_get_root() & ~(ipo_paddr_t)0xFFFu;
        if (target_root == 0u || cur_root == target_root) {
            if (flush_all) arch_mmu_flush_all();
            else arch_mmu_flush_page(vaddr);
            if (check_in_use && out_matches && target_root != 0u && cur_root == target_root) {
                *out_matches = 1u;
            }
        }
        smp_preempt_enable();
        return;
    }
    while (__atomic_exchange_n(&s_tlb_busy, 1u, __ATOMIC_ACQUIRE) != 0u) {
        smp_service_tlb_shootdown(self_id);
        __builtin_ia32_pause();
    }
    __atomic_store_n(&s_tlb_owner, self_id, __ATOMIC_RELEASE);

    if (cpu_count > s_tlb_req.ack_cap || !s_tlb_req.ack_flags) {
        size_t ncap = (s_tlb_req.ack_cap == 0u) ? 4u : s_tlb_req.ack_cap;
        while (ncap < cpu_count) ncap *= 2u;
        volatile uint8_t *narr = (volatile uint8_t *)krealloc((void *)s_tlb_req.ack_flags, ncap);
        if (!narr) {
            if (check_in_use && out_matches) *out_matches = 1u;
            __atomic_store_n(&s_tlb_owner, 0xFFFFFFFFu, __ATOMIC_RELEASE);
            __atomic_store_n(&s_tlb_busy, 0u, __ATOMIC_RELEASE);
            smp_preempt_enable();
            return;
        }
        s_tlb_req.ack_flags = narr;
        s_tlb_req.ack_cap = ncap;
    }

    memset((void *)s_tlb_req.ack_flags, 0, cpu_count);
    if (self_id < cpu_count) {
        s_tlb_req.ack_flags[self_id] = 1u;
    }
    s_tlb_req.root_paddr = root_paddr & ~(ipo_paddr_t)0xFFFu;
    s_tlb_req.vaddr = vaddr;
    s_tlb_req.flush_all = flush_all;
    s_tlb_req.check_cr3_in_use = check_in_use;
    __atomic_store_n(&s_tlb_req.cr3_in_use_matches, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s_tlb_req.active, true, __ATOMIC_RELEASE);

    smp_send_broadcast_ipi(SMP_IPI_VECTOR);

    bool all_done = false;
    uint32_t timeout = 500000u + (cpu_count * 8000u);
    while (timeout > 0u) {
        all_done = true;
        for (uint32_t i = 0u; i < cpu_count; i++) {
            if (i != self_id && cpus[i].is_online &&
                !__atomic_load_n(&s_tlb_req.ack_flags[i], __ATOMIC_ACQUIRE)) {
                all_done = false;
                break;
            }
        }
        if (all_done) break;
        __builtin_ia32_pause();
        timeout--;
    }

    __atomic_store_n(&s_tlb_req.active, false, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&s_tlb_req.in_flight, __ATOMIC_SEQ_CST) > 0u) {
        __builtin_ia32_pause();
    }
    if (out_matches) {
        uint32_t m = __atomic_load_n(&s_tlb_req.cr3_in_use_matches, __ATOMIC_ACQUIRE);
        /* Safe conservative result: if any online AP timed out, report in-use so CR3 is not freed */
        *out_matches = (!all_done && check_in_use) ? 1u : m;
    }
    __atomic_store_n(&s_tlb_owner, 0xFFFFFFFFu, __ATOMIC_RELEASE);
    __atomic_store_n(&s_tlb_busy, 0u, __ATOMIC_RELEASE);
    smp_preempt_enable();
}

void smp_tlb_shootdown(ipo_paddr_t root_paddr, ipo_vaddr_t vaddr, bool flush_all) {
    smp_tlb_shootdown_impl(root_paddr, vaddr, flush_all, false, NULL);
}

bool smp_is_cr3_in_use_remote(ipo_paddr_t root_paddr) {
    if (root_paddr == 0u) return false;
    uint32_t matches = 0u;
    smp_tlb_shootdown_impl(root_paddr, 0u, true, true, &matches);
    return matches > 0u;
}

static void ap_main(uint32_t cpu_id) {
    if (cpu_id >= cpu_count || cpus[cpu_id].is_bsp) {
        while (1) { __asm__ volatile("cli; hlt"); }
    }

    if (!syscall_init_cpu(cpu_id)) {
        while (1) { __asm__ volatile("cli; hlt"); }
    }

    smp_lapic_enable();
    extern void address_space_pat_init_cpu(void);
    address_space_pat_init_cpu();

    uint32_t hw_lapic_id = 0u;
    if (smp_x2apic_active) {
        /* Mask LINT0/LINT1 via x2APIC MSRs so PIC IRQs remain routed to BSP */
        cpu_set_msr(X2APIC_MSR_LINT0, 0x00010000u, 0u);
        cpu_set_msr(X2APIC_MSR_LINT1, 0x00010000u, 0u);
        uint32_t id_lo = 0u, id_hi = 0u;
        cpu_get_msr(X2APIC_MSR_ID, &id_lo, &id_hi);
        hw_lapic_id = id_lo;
    } else {
        /* Mask LINT0/LINT1 so PIC IRQs remain routed to the BSP */
        volatile uint32_t *lint0 = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_LINT0_REG);
        volatile uint32_t *lint1 = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_LINT1_REG);
        *lint0 = 0x00010000u;
        *lint1 = 0x00010000u;

        volatile uint32_t *lapic_id_reg = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ID_REG);
        hw_lapic_id = (*lapic_id_reg >> 24) & 0xFFu;
    }
    if (cpus[cpu_id].lapic_id != hw_lapic_id) {
        while (1) { __asm__ volatile("cli; hlt"); }
    }

    if (!__atomic_exchange_n(&cpus[cpu_id].is_online, true, __ATOMIC_SEQ_CST)) {
        __atomic_fetch_add(&active_cpu_count, 1, __ATOMIC_SEQ_CST);
    }

    *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_DONE_ADDR = 1;
    __atomic_store_n(&smp_ap_boot_done, 1, __ATOMIC_SEQ_CST);

    if (cpu_count <= 8u) {
        serial_printf("[smp] AP core %u online (LAPIC ID=%u, stack=0x%llx)\n",
                      cpu_id, hw_lapic_id, (unsigned long long)cpus[cpu_id].stack_top);
    }

    __asm__ volatile("sti");

    while (smp_running) {
        __atomic_fetch_add(&cpus[cpu_id].ticks, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&cpus[cpu_id].is_idle, 0u, __ATOMIC_RELEASE);

        smp_check_and_execute_task(cpu_id);
        process_ap_schedule_loop(cpu_id);
        if (wm_session_active()) {
            wm_independent_service_tick_from_ap();
        }

        if (!smp_running) break;

        __asm__ volatile("cli");
        bool has_work = (__atomic_load_n(&s_tlb_req.active, __ATOMIC_ACQUIRE) &&
                         s_tlb_req.ack_flags &&
                         cpu_id < s_tlb_req.ack_cap &&
                         !s_tlb_req.ack_flags[cpu_id]) ||
                        (__atomic_load_n(&s_broadcast_task.active, __ATOMIC_ACQUIRE) &&
                         s_broadcast_task.done_flags &&
                         cpu_id < s_broadcast_task.flags_cap &&
                         !s_broadcast_task.done_flags[cpu_id]) ||
                        __atomic_load_n(&s_par_job.active, __ATOMIC_ACQUIRE) ||
                        (__atomic_load_n(&cpus[cpu_id].tasks_queued, __ATOMIC_ACQUIRE) > 0u) ||
                        process_ap_has_pending_work();
        if (!has_work) {
            __atomic_store_n(&cpus[cpu_id].is_idle, 1u, __ATOMIC_RELEASE);
            __asm__ volatile("sti; hlt");
        } else {
            __asm__ volatile("sti");
        }
    }

    while (1) {
        __asm__ volatile("cli; hlt");
    }
}

static bool smp_boot_ap(uint32_t cpu_id) {
    if (cpu_id >= cpu_count || cpus[cpu_id].is_bsp) return false;

    uint32_t target_lapic = cpus[cpu_id].lapic_id;

    *(volatile uint64_t *)(ipo_vaddr_t)SMP_BOOT_STACK_ADDR = (uint64_t)cpus[cpu_id].stack_top;
    *(volatile uint64_t *)(ipo_vaddr_t)SMP_BOOT_FN_ADDR    = (uint64_t)(uintptr_t)ap_main;
    *(volatile uint64_t *)(ipo_vaddr_t)SMP_BOOT_CR3_ADDR   = (uint64_t)x86_read_cr3();
    *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_CPUID_ADDR = cpu_id;
    *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_DONE_ADDR  = 0u;
    *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_BITS_ADDR  = (arch_mmu_get_paging_levels() >= 4u) ? 64u : 32u;
    *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_LA57_ADDR  = ((x86_read_cr4() & (ipo_reg_t)(1ULL << 12)) != 0u) ? 1u : 0u;
    smp_ap_boot_done = 0;

    serial_printf("[smp] Booting AP core %u (LAPIC ID=%u, stack=0x%llx)...\n",
                  cpu_id, target_lapic, (unsigned long long)cpus[cpu_id].stack_top);

    if (smp_x2apic_active) {
        /* x2APIC ICR MSR 0x830: assert INIT (no de-assert in x2APIC) then SIPI */
        cpu_set_msr(X2APIC_MSR_ICR, 0x00004500u, target_lapic);
        smp_delay_ms(10);
        cpu_set_msr(X2APIC_MSR_ICR, 0x00004608u, target_lapic);
        smp_delay_us(500);
        for (int t = 0; t < 100; t++) {
            if (smp_ap_boot_done || *(volatile uint32_t *)SMP_BOOT_DONE_ADDR) break;
            smp_delay_us(10);
        }
        if (!smp_ap_boot_done && !(*(volatile uint32_t *)SMP_BOOT_DONE_ADDR)) {
            cpu_set_msr(X2APIC_MSR_ICR, 0x00004608u, target_lapic);
            smp_delay_us(500);
            for (int t = 0; t < 20000; t++) {
                if (smp_ap_boot_done || *(volatile uint32_t *)SMP_BOOT_DONE_ADDR) break;
                smp_delay_us(10);
            }
        }
    } else {
        volatile uint32_t *icr_high = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_HIGH);
        volatile uint32_t *icr_low  = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_LOW);

        /* Assert INIT IPI */
        *icr_high = (target_lapic << 24);
        *icr_low  = 0x00004500u;
        smp_delay_us(200);
        smp_lapic_wait_icr(icr_low);

        smp_delay_ms(10);

        /* De-assert INIT IPI */
        *icr_high = (target_lapic << 24);
        *icr_low  = 0x00008500u;
        smp_delay_us(200);
        smp_lapic_wait_icr(icr_low);

        /* First Startup IPI (vector 0x08 -> 0x8000) */
        *icr_high = (target_lapic << 24);
        *icr_low  = 0x00004608u;
        smp_delay_us(500);
        smp_lapic_wait_icr(icr_low);

        for (int t = 0; t < 100; t++) {
            if (smp_ap_boot_done || *(volatile uint32_t *)SMP_BOOT_DONE_ADDR) break;
            smp_delay_us(10);
        }

        /* Second Startup IPI if AP has not checked in yet */
        if (!smp_ap_boot_done && !(*(volatile uint32_t *)SMP_BOOT_DONE_ADDR)) {
            *icr_high = (target_lapic << 24);
            *icr_low  = 0x00004608u;
            smp_delay_us(500);
            smp_lapic_wait_icr(icr_low);

            for (int t = 0; t < 20000; t++) {
                if (smp_ap_boot_done || *(volatile uint32_t *)SMP_BOOT_DONE_ADDR) break;
                smp_delay_us(10);
            }
        }
    }

    if (smp_ap_boot_done || *(volatile uint32_t *)SMP_BOOT_DONE_ADDR) {
        if (!__atomic_exchange_n(&cpus[cpu_id].is_online, true, __ATOMIC_SEQ_CST)) {
            __atomic_fetch_add(&active_cpu_count, 1, __ATOMIC_SEQ_CST);
        }
        serial_printf("[smp] AP core %u successfully booted and verified ONLINE\n", cpu_id);
        return true;
    }

    serial_printf("[smp] AP core %u timed out during INIT-SIPI-SIPI sequence\n", cpu_id);
    return false;
}

void smp_init(void) {
    cpu_count = 0;
    active_cpu_count = 1;

    probe_cpuid_capabilities();
    verify_atomic_spinlocks();

    if (!parse_acpi_madt()) {
        arch_status.acpi_madt_enumeration = SMP_STATUS_INACTIVE;
        if (!parse_mp_table()) {
            arch_status.mp_table_fallback = SMP_STATUS_INACTIVE;
            detect_via_cpuid();
        }
    } else {
        arch_status.mp_table_fallback = SMP_STATUS_INACTIVE;
    }

    if (cpu_count == 0) {
        smp_add_cpu(0, true);
    }

    smp_init_preempt_depth(cpu_count);
    if (cpu_count > s_ap_preempt_cap) {
        uint8_t *pf = (uint8_t *)kmalloc(cpu_count);
        if (pf) {
            memset(pf, 0, cpu_count);
            s_ap_preempt_flags = pf;
            s_ap_preempt_cap = cpu_count;
        }
    }
    if (cpu_count > s_work_active_cpus_cap) {
        uint8_t *wf = (uint8_t *)kmalloc(cpu_count);
        if (wf) {
            memset(wf, 0, cpu_count);
            s_cpu_in_work_item = wf;
            s_work_active_cpus_cap = cpu_count;
        }
    }
    address_space_kmap_ensure_cpus(cpu_count);
    init_per_cpu_stacks();
    verify_per_cpu_stacks();

    if (!syscall_prepare_cpu_exceptions(cpu_count)) {
        serial_printf("[smp] Failed to install per-CPU exception task gates\n");
        return;
    }

    if (s_has_cpuid && s_has_apic && smp_lapic_base) {
        if (cpu_count > s_broadcast_task.flags_cap || !s_broadcast_task.done_flags) {
            volatile uint8_t *bf = (volatile uint8_t *)krealloc((void *)s_broadcast_task.done_flags, cpu_count);
            if (bf) {
                memset((void *)bf, 0, cpu_count);
                s_broadcast_task.done_flags = bf;
                s_broadcast_task.flags_cap = cpu_count;
            }
        }
        if (cpu_count > s_tlb_req.ack_cap || !s_tlb_req.ack_flags) {
            volatile uint8_t *af = (volatile uint8_t *)krealloc((void *)s_tlb_req.ack_flags, cpu_count);
            if (af) {
                memset((void *)af, 0, cpu_count);
                s_tlb_req.ack_flags = af;
                s_tlb_req.ack_cap = cpu_count;
            }
        }
        smp_lapic_enable();
        /* In Virtual Wire Mode (PIC active, IOAPIC masked), route 8259 INTR through BSP LVT0 (ExtINT) */
        if (smp_x2apic_active) {
            cpu_set_msr(X2APIC_MSR_LINT0, 0x00000700u, 0u);
        } else {
            volatile uint32_t *bsp_lint0 = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_LINT0_REG);
            *bsp_lint0 = 0x00000700u;
        }
    }
    smp_prepare_trampoline();

    if (cpu_count > 1u) {
        typedef struct {
            uint32_t lapic_id;
            uint32_t cpu_id;
            uint64_t stack_top;
        } smp_ap_boot_slot_t;

        uint32_t ap_total = 0u;
        for (uint32_t i = 0; i < cpu_count; i++) {
            if (!cpus[i].is_bsp) ap_total++;
        }

        smp_ap_boot_slot_t *ap_table = (smp_ap_boot_slot_t *)kmalloc((size_t)cpu_count * sizeof(smp_ap_boot_slot_t));
        if (ap_table && ap_total > 0u) {
            for (uint32_t i = 0; i < cpu_count; i++) {
                ap_table[i].lapic_id  = cpus[i].lapic_id;
                ap_table[i].cpu_id    = i;
                ap_table[i].stack_top = (uint64_t)cpus[i].stack_top;
            }
            *(volatile uint64_t *)(ipo_vaddr_t)SMP_BOOT_FN_ADDR   = (uint64_t)(uintptr_t)ap_main;
            *(volatile uint64_t *)(ipo_vaddr_t)SMP_BOOT_CR3_ADDR  = (uint64_t)x86_read_cr3();
            *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_BITS_ADDR = (arch_mmu_get_paging_levels() >= 4u) ? 64u : 32u;
            *(volatile uint32_t *)(ipo_vaddr_t)SMP_BOOT_LA57_ADDR = ((x86_read_cr4() & (ipo_reg_t)(1ULL << 12)) != 0u) ? 1u : 0u;
            *(volatile uint32_t *)(ipo_vaddr_t)0x000081A8u        = (uint32_t)(uintptr_t)ap_table;
            *(volatile uint32_t *)(ipo_vaddr_t)0x000081ACu        = cpu_count;
            __asm__ volatile("mfence" ::: "memory");

            volatile uint32_t *icr_high = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_HIGH);
            volatile uint32_t *icr_low  = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ICR_LOW);

            /* Phase 1: directed INIT to every enabled AP simultaneously */
            for (uint32_t i = 0; i < cpu_count; i++) {
                if (cpus[i].is_bsp) continue;
                uint32_t tid = cpus[i].lapic_id;
                if (smp_x2apic_active) {
                    cpu_set_msr(X2APIC_MSR_ICR, 0x00004500u, tid);
                } else {
                    smp_lapic_wait_icr(icr_low);
                    *icr_high = (tid << 24);
                    *icr_low  = 0x0000C500u; /* INIT level assert */
                }
            }
            if (!smp_x2apic_active) smp_lapic_wait_icr(icr_low);

            /* One shared 10 ms INIT wait for all cores instead of N x 10 ms */
            smp_delay_ms(10);

            if (!smp_x2apic_active) {
                for (uint32_t i = 0; i < cpu_count; i++) {
                    if (cpus[i].is_bsp) continue;
                    smp_lapic_wait_icr(icr_low);
                    *icr_high = (cpus[i].lapic_id << 24);
                    *icr_low  = 0x00008500u; /* INIT level de-assert */
                }
                smp_lapic_wait_icr(icr_low);
            }

            /* Phase 2: first SIPI (vector 0x08 -> 0x8000) to all APs */
            for (uint32_t i = 0; i < cpu_count; i++) {
                if (cpus[i].is_bsp) continue;
                uint32_t tid = cpus[i].lapic_id;
                if (smp_x2apic_active) {
                    __asm__ volatile("mfence" ::: "memory");
                    cpu_set_msr(X2APIC_MSR_ICR, 0x00004608u, tid);
                } else {
                    smp_lapic_wait_icr(icr_low);
                    *icr_high = (tid << 24);
                    *icr_low  = 0x00004608u;
                }
            }
            if (!smp_x2apic_active) smp_lapic_wait_icr(icr_low);
            smp_delay_us(200);

            /* Phase 3: second SIPI only for stragglers not yet online */
            uint32_t online_aps = 0u;
            for (uint32_t i = 0; i < cpu_count; i++) {
                if (cpus[i].is_bsp) continue;
                if (__atomic_load_n(&cpus[i].is_online, __ATOMIC_ACQUIRE)) {
                    online_aps++;
                    continue;
                }
                uint32_t tid = cpus[i].lapic_id;
                if (smp_x2apic_active) {
                    __asm__ volatile("mfence" ::: "memory");
                    cpu_set_msr(X2APIC_MSR_ICR, 0x00004608u, tid);
                } else {
                    smp_lapic_wait_icr(icr_low);
                    *icr_high = (tid << 24);
                    *icr_low  = 0x00004608u;
                }
            }
            if (!smp_x2apic_active) smp_lapic_wait_icr(icr_low);

            uint32_t wait_start_ms = timer_millis();
            while (online_aps < ap_total) {
                online_aps = 0u;
                for (uint32_t i = 0; i < cpu_count; i++) {
                    if (!cpus[i].is_bsp && __atomic_load_n(&cpus[i].is_online, __ATOMIC_ACQUIRE)) {
                        online_aps++;
                    }
                }
                if (online_aps >= ap_total) break;
                if ((uint32_t)(timer_millis() - wait_start_ms) >= 1500u) break;
                __builtin_ia32_pause();
            }

            if (online_aps >= ap_total) {
                kfree(ap_table);
                *(volatile uint32_t *)(ipo_vaddr_t)0x000081A8u = 0u;
                *(volatile uint32_t *)(ipo_vaddr_t)0x000081ACu = 0u;
            }
            if (cpu_count > 8u) {
                serial_printf("[smp] Parallel INIT-SIPI-SIPI complete: %u/%u AP(s) online in %u ms\n",
                              online_aps, ap_total, (uint32_t)(timer_millis() - wait_start_ms));
            }
        } else {
            if (ap_table) kfree(ap_table);
            *(volatile uint32_t *)(ipo_vaddr_t)0x000081A8u = 0u;
            *(volatile uint32_t *)(ipo_vaddr_t)0x000081ACu = 0u;
            for (uint32_t i = 0; i < cpu_count; i++) {
                if (!cpus[i].is_bsp) {
                    smp_boot_ap(i);
                }
            }
        }
    }

    uint32_t counted_online = 0;
    for (uint32_t i = 0; i < cpu_count; i++) {
        if (__atomic_load_n(&cpus[i].is_online, __ATOMIC_SEQ_CST)) counted_online++;
    }
    if (counted_online > active_cpu_count) {
        __atomic_store_n(&active_cpu_count, counted_online, __ATOMIC_SEQ_CST);
    }

    if (cpu_count <= 1) {
        arch_status.ap_boot_sequence = SMP_STATUS_INACTIVE;
    } else if (active_cpu_count > 1) {
        arch_status.ap_boot_sequence = SMP_STATUS_ACTIVE;
    } else {
        arch_status.ap_boot_sequence = SMP_STATUS_BLOCKED;
    }

    if (active_cpu_count <= 1) {
        arch_status.driver_reentrancy = SMP_STATUS_INACTIVE;
        arch_status.ipi_cross_core_reschedule = SMP_STATUS_INACTIVE;
        arch_status.cross_core_scheduler = SMP_STATUS_INACTIVE;
    } else {
        arch_status.driver_reentrancy = SMP_STATUS_ACTIVE;
        arch_status.ipi_cross_core_reschedule = SMP_STATUS_ACTIVE;
        arch_status.cross_core_scheduler = SMP_STATUS_ACTIVE;
    }

    printf("[smp] SMP Initialization Complete: %u core(s) detected, %u core(s) active\n",
                  cpu_count, active_cpu_count);

    smp_print_summary();
}

uint32_t smp_get_cpu_count(void) {
    return cpu_count;
}

uint32_t smp_get_active_cpu_count(void) {
    return active_cpu_count;
}

const cpu_info_t *smp_get_cpu_info(uint32_t cpu_id) {
    if (cpu_id >= cpu_count) return NULL;
    if (cpus[cpu_id].is_bsp) {
        cpus[cpu_id].ticks = timer_millis();
    }
    return &cpus[cpu_id];
}

uint32_t smp_get_current_cpu_id(void) {
    uint16_t gs_sel = 0u;
    __asm__ volatile("movw %%gs, %0" : "=r"(gs_sel));
    if (gs_sel == 0x18u) {
        uint32_t magic = 0u;
        __asm__ volatile("mov %%gs:20, %0" : "=r"(magic));
        if (magic == 0x595e9fbdU) {
            uint32_t cpu_id = 0u;
            __asm__ volatile("mov %%gs:0, %0" : "=r"(cpu_id));
            if (cpu_id < cpu_count) {
                return cpu_id;
            }
            return 0u;
        }
    }
    if (s_has_cpuid && cpu_count > 1u) {
        uint32_t hw_id = smp_x2apic_active ? smp_get_hw_lapic_id() : smp_read_bsp_apic_id_cpuid();
        for (uint32_t i = 0u; i < cpu_count; i++) {
            if (cpus[i].lapic_id == hw_id) return cpus[i].cpu_id;
        }
    }
    if (smp_lapic_base) {
        volatile uint32_t *lapic_id_reg = (volatile uint32_t *)(ipo_vaddr_t)(smp_lapic_base + LAPIC_ID_REG);
        uint32_t hw_id = (*lapic_id_reg >> 24) & 0xFFu;
        for (uint32_t i = 0u; i < cpu_count; i++) {
            if (cpus[i].lapic_id == hw_id) return cpus[i].cpu_id;
        }
    }
    return 0u;
}

const smp_architecture_status_t *smp_get_architecture_status(void) {
    return &arch_status;
}

ipo_paddr_t smp_get_lapic_base(void) {
    return smp_lapic_base;
}

void smp_print_summary(void) {
    serial_printf("=== SMP Architectural & Capability Report ===\n");
    serial_printf("  Detected CPUs:             %u\n", cpu_count);
    serial_printf("  Active CPUs:               %u\n", active_cpu_count);
    serial_printf("  LAPIC Base:                0x%x\n", smp_lapic_base);
    serial_printf("  Subsystem Status:\n");

    if (arch_status.cpu_capability_detection == SMP_STATUS_ACTIVE) {
        serial_printf("    CPU Capability (CPUID):  ACTIVE (Vendor: %s, APIC: %s, HTT: %s)\n",
                      s_cpu_vendor ? s_cpu_vendor : "Unknown", s_has_apic ? "yes" : "no", s_has_htt ? "yes" : "no");
    } else {
        serial_printf("    CPU Capability (CPUID):  BLOCKED (CPUID or APIC unsupported)\n");
    }

    if (arch_status.acpi_madt_enumeration == SMP_STATUS_ACTIVE) {
        serial_printf("    ACPI MADT Enumeration:   ACTIVE (%u CPU(s) discovered at 0x%x)\n",
                      s_madt_cpu_count, s_madt_addr);
    } else {
        serial_printf("    ACPI MADT Enumeration:   INACTIVE (ACPI MADT table not found)\n");
    }

    if (arch_status.mp_table_fallback == SMP_STATUS_ACTIVE) {
        serial_printf("    MP Table Fallback:       ACTIVE (%u CPU(s) discovered at 0x%x)\n",
                      s_mp_cpu_count, s_mp_table_addr);
    } else if (s_madt_enumerated) {
        serial_printf("    MP Table Fallback:       INACTIVE (Bypassed: ACPI MADT succeeded)\n");
    } else {
        serial_printf("    MP Table Fallback:       INACTIVE (MP floating pointer not found)\n");
    }

    if (arch_status.per_cpu_structures == SMP_STATUS_ACTIVE) {
        serial_printf("    Per-CPU Stacks & State:  ACTIVE (%u stack(s) allocated, 16KiB/core)\n", cpu_count);
    } else {
        serial_printf("    Per-CPU Stacks & State:  BLOCKED (Stack allocation failure)\n");
    }

    if (arch_status.atomic_spinlocks == SMP_STATUS_ACTIVE) {
        serial_printf("    Atomic Bus Spinlocks:    ACTIVE (Hardware test-and-set verified)\n");
    } else {
        serial_printf("    Atomic Bus Spinlocks:    BLOCKED (Atomic lock self-test failed)\n");
    }

    if (arch_status.ap_boot_sequence == SMP_STATUS_ACTIVE) {
        serial_printf("    AP Boot Sequence (ICR):  ACTIVE (Trampoline at 0x%x, %u/%u core(s) booted)\n",
                      SMP_TRAMPOLINE_ADDR, active_cpu_count, cpu_count);
    } else if (arch_status.ap_boot_sequence == SMP_STATUS_INACTIVE) {
        serial_printf("    AP Boot Sequence (ICR):  INACTIVE (Uniprocessor system, no AP cores to boot)\n");
    } else {
        serial_printf("    AP Boot Sequence (ICR):  BLOCKED (INIT-SIPI-SIPI timeout, 0/%u AP cores booted)\n",
                      cpu_count > 1 ? cpu_count - 1 : 0);
    }

    if (arch_status.driver_reentrancy == SMP_STATUS_ACTIVE) {
        serial_printf("    Driver Reentrancy:       ACTIVE\n");
    } else if (arch_status.driver_reentrancy == SMP_STATUS_INACTIVE) {
        serial_printf("    Driver Reentrancy:       INACTIVE (Single-core mode, concurrent driver access not present)\n");
    } else {
        serial_printf("    Driver Reentrancy:       BLOCKED (ATA/VGA/Net drivers use static non-reentrant state)\n");
    }

    if (arch_status.ipi_cross_core_reschedule == SMP_STATUS_ACTIVE) {
        serial_printf("    IPI Cross-Core Preempt:  ACTIVE (Vector 0x%x registered)\n", SMP_IPI_VECTOR);
    } else if (arch_status.ipi_cross_core_reschedule == SMP_STATUS_INACTIVE) {
        serial_printf("    IPI Cross-Core Preempt:  INACTIVE (Single-core mode, cross-core IPI not needed)\n");
    } else {
        serial_printf("    IPI Cross-Core Preempt:  BLOCKED (Requires per-CPU APIC timer preemptive vector)\n");
    }

    if (arch_status.cross_core_scheduler == SMP_STATUS_ACTIVE) {
        serial_printf("    Multi-Queue SMP Sched:   ACTIVE\n");
    } else if (arch_status.cross_core_scheduler == SMP_STATUS_INACTIVE) {
        serial_printf("    Multi-Queue SMP Sched:   INACTIVE (Single-core mode, cooperative scheduler active)\n");
    } else {
        serial_printf("    Multi-Queue SMP Sched:   BLOCKED (Requires non-blocking multi-core runqueue)\n");
    }

    serial_printf("=============================================\n");
}

void smp_get_cpu_vendor(char *buf, size_t max_len) {
    if (!buf || max_len == 0) return;
    buf[0] = '\0';
    if (!check_cpuid_supported()) {
        strncpy(buf, "Unknown", max_len - 1);
        buf[max_len - 1] = '\0';
        return;
    }
    if (s_cpu_vendor && s_cpu_vendor[0]) {
        strncpy(buf, s_cpu_vendor, max_len - 1);
        buf[max_len - 1] = '\0';
        return;
    }
    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);
    char *vendor = (char *)kmalloc(13u);
    if (vendor) {
        memcpy(vendor + 0, &ebx, 4);
        memcpy(vendor + 4, &edx, 4);
        memcpy(vendor + 8, &ecx, 4);
        vendor[12] = '\0';
        strncpy(buf, vendor[0] ? vendor : "Unknown", max_len - 1);
        buf[max_len - 1] = '\0';
        kfree(vendor);
    } else {
        strncpy(buf, "Unknown", max_len - 1);
        buf[max_len - 1] = '\0';
    }
}

void smp_get_cpu_brand(char *buf, size_t max_len) {
    if (!buf || max_len == 0) return;
    buf[0] = '\0';
    if (!check_cpuid_supported()) {
        strncpy(buf, "Unknown", max_len - 1);
        buf[max_len - 1] = '\0';
        return;
    }

    uint32_t eax, ebx, ecx, edx;
    cpuid(0x80000000u, &eax, &ebx, &ecx, &edx);
    if (eax >= 0x80000004u) {
        char *brand = (char *)kmalloc(49u);
        if (brand) {
            memset(brand, 0, 49u);
            cpuid(0x80000002u, (uint32_t *)(brand + 0),  (uint32_t *)(brand + 4),  (uint32_t *)(brand + 8),  (uint32_t *)(brand + 12));
            cpuid(0x80000003u, (uint32_t *)(brand + 16), (uint32_t *)(brand + 20), (uint32_t *)(brand + 24), (uint32_t *)(brand + 28));
            cpuid(0x80000004u, (uint32_t *)(brand + 32), (uint32_t *)(brand + 36), (uint32_t *)(brand + 40), (uint32_t *)(brand + 44));
            brand[48] = '\0';

            const char *p = brand;
            while (*p == ' ' || *p == '\t') p++;
            if (*p != '\0') {
                strncpy(buf, p, max_len - 1);
                buf[max_len - 1] = '\0';
                kfree(brand);
                return;
            }
            kfree(brand);
        }
    }

    strncpy(buf, "Unknown", max_len - 1);
    buf[max_len - 1] = '\0';
}

void smp_get_cpu_model_info(uint32_t *family, uint32_t *model, uint32_t *stepping) {
    if (family) *family = 0;
    if (model) *model = 0;
    if (stepping) *stepping = 0;
    if (!check_cpuid_supported()) return;

    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);
    if (eax >= 1) {
        cpuid(1, &eax, &ebx, &ecx, &edx);
        uint32_t step = eax & 0x0F;
        uint32_t mod  = (eax >> 4) & 0x0F;
        uint32_t fam  = (eax >> 8) & 0x0F;
        uint32_t ext_mod = (eax >> 16) & 0x0F;
        uint32_t ext_fam = (eax >> 20) & 0xFF;

        if (fam == 6 || fam == 15) {
            mod += (ext_mod << 4);
        }
        if (fam == 15) {
            fam += ext_fam;
        }

        if (stepping) *stepping = step;
        if (model)    *model = mod;
        if (family)   *family = fam;
    }
}

void smp_get_cpu_features_str(char *buf, size_t max_len) {
    if (!buf || max_len == 0) return;
    buf[0] = '\0';
    if (!check_cpuid_supported()) {
        strncpy(buf, "Unknown", max_len - 1);
        buf[max_len - 1] = '\0';
        return;
    }

    uint32_t eax, ebx, ecx, edx;
    cpuid(0, &eax, &ebx, &ecx, &edx);
    if (eax < 1) {
        strncpy(buf, "Unknown", max_len - 1);
        buf[max_len - 1] = '\0';
        return;
    }

    cpuid(1, &eax, &ebx, &ecx, &edx);

    static const struct {
        bool in_ecx;
        uint32_t bit;
        const char *name;
    } feature_list[] = {
        {false, 0,  "FPU"},    {false, 1,  "VME"},    {false, 2,  "DE"},
        {false, 3,  "PSE"},    {false, 4,  "TSC"},    {false, 5,  "MSR"},
        {false, 6,  "PAE"},    {false, 7,  "MCE"},    {false, 8,  "CX8"},
        {false, 9,  "APIC"},   {false, 11, "SEP"},    {false, 12, "MTRR"},
        {false, 13, "PGE"},    {false, 14, "MCA"},    {false, 15, "CMOV"},
        {false, 16, "PAT"},    {false, 17, "PSE36"},  {false, 19, "CLFSH"},
        {false, 23, "MMX"},    {false, 24, "FXSR"},   {false, 25, "SSE"},
        {false, 26, "SSE2"},   {false, 28, "HTT"},
        {true,  0,  "SSE3"},   {true,  1,  "PCLMUL"}, {true,  3,  "MONITOR"},
        {true,  9,  "SSSE3"},  {true,  12, "FMA"},    {true,  13, "CX16"},
        {true,  19, "SSE4.1"}, {true,  20, "SSE4.2"}, {true,  21, "x2APIC"},
        {true,  22, "MOVBE"},  {true,  23, "POPCNT"}, {true,  25, "AES"},
        {true,  26, "XSAVE"},  {true,  28, "AVX"},    {true,  30, "RDRAND"}
    };

    size_t pos = 0;
    bool first = true;
    for (size_t i = 0; i < sizeof(feature_list) / sizeof(feature_list[0]); i++) {
        uint32_t reg = feature_list[i].in_ecx ? ecx : edx;
        if (reg & (1u << feature_list[i].bit)) {
            if (!first && pos < max_len - 2) {
                buf[pos++] = ' ';
            }
            first = false;
            const char *fn = feature_list[i].name;
            while (*fn && pos < max_len - 1) {
                buf[pos++] = *fn++;
            }
            buf[pos] = '\0';
        }
    }
}

char *smp_get_cpu_vendor_dyn(void) {
    size_t sz = 64;
    char *buf = (char *)kmalloc(sz);
    if (!buf) return NULL;
    smp_get_cpu_vendor(buf, sz);
    return buf;
}

char *smp_get_cpu_brand_dyn(void) {
    size_t sz = 128;
    char *buf = (char *)kmalloc(sz);
    if (!buf) return NULL;
    smp_get_cpu_brand(buf, sz);
    return buf;
}

char *smp_get_cpu_features_str_dyn(void) {
    size_t sz = 64u;
    for (;;) {
        char *buf = (char *)kmalloc(sz);
        if (!buf) return NULL;
        smp_get_cpu_features_str(buf, sz);
        if (strlen(buf) + 16u < sz || sz > SIZE_MAX / 2u) {
            return buf;
        }
        kfree(buf);
        sz *= 2u;
    }
}
