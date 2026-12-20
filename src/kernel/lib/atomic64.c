#include <stdbool.h>
#include <stdint.h>

/*
 * 64-bit atomic libcall fallbacks for 32-bit x86 targets compiled without
 * CMPXCHG8B (e.g. -march=i486). Uses a test-and-set spinlock with IRQ masking.
 */
static volatile uint32_t s_atomic64_lock = 0;

static inline uint32_t atomic64_lock_irqsave(void) {
    uint32_t eflags;
    __asm__ volatile("pushfl; popl %0; cli" : "=r"(eflags) :: "memory");
    while (true) {
        uint32_t prev = 1;
        __asm__ volatile("xchgl %0, %1"
                         : "+r"(prev), "+m"(s_atomic64_lock)
                         :
                         : "memory");
        if (prev == 0) {
            break;
        }
        __asm__ volatile("pause" ::: "memory");
    }
    return eflags;
}

static inline void atomic64_unlock_irqrestore(uint32_t eflags) {
    __asm__ volatile("movl $0, %0" : "=m"(s_atomic64_lock) :: "memory");
    if (eflags & (1u << 9)) {
        __asm__ volatile("sti" ::: "memory");
    }
}

uint64_t __atomic_load_8(const volatile void *ptr, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    uint64_t val = *(const volatile uint64_t *)ptr;
    atomic64_unlock_irqrestore(f);
    return val;
}

void __atomic_store_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    *(volatile uint64_t *)ptr = val;
    atomic64_unlock_irqrestore(f);
}

uint64_t __atomic_exchange_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t old = *p;
    *p = val;
    atomic64_unlock_irqrestore(f);
    return old;
}

bool __atomic_compare_exchange_8(volatile void *ptr, void *expected, uint64_t desired,
                                 bool weak, int success_memorder, int failure_memorder) {
    (void)weak;
    (void)success_memorder;
    (void)failure_memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t *exp = (uint64_t *)expected;
    uint64_t cur = *p;
    bool ok = (cur == *exp);
    if (ok) {
        *p = desired;
    } else {
        *exp = cur;
    }
    atomic64_unlock_irqrestore(f);
    return ok;
}

uint64_t __atomic_fetch_add_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t old = *p;
    *p = old + val;
    atomic64_unlock_irqrestore(f);
    return old;
}

uint64_t __atomic_fetch_sub_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t old = *p;
    *p = old - val;
    atomic64_unlock_irqrestore(f);
    return old;
}

uint64_t __atomic_fetch_and_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t old = *p;
    *p = old & val;
    atomic64_unlock_irqrestore(f);
    return old;
}

uint64_t __atomic_fetch_or_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t old = *p;
    *p = old | val;
    atomic64_unlock_irqrestore(f);
    return old;
}

uint64_t __atomic_fetch_xor_8(volatile void *ptr, uint64_t val, int memorder) {
    (void)memorder;
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t old = *p;
    *p = old ^ val;
    atomic64_unlock_irqrestore(f);
    return old;
}

uint64_t __sync_fetch_and_add_8(volatile void *ptr, uint64_t val) {
    return __atomic_fetch_add_8(ptr, val, 0);
}

uint64_t __sync_fetch_and_sub_8(volatile void *ptr, uint64_t val) {
    return __atomic_fetch_sub_8(ptr, val, 0);
}

uint64_t __sync_add_and_fetch_8(volatile void *ptr, uint64_t val) {
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t nv = *p + val;
    *p = nv;
    atomic64_unlock_irqrestore(f);
    return nv;
}

uint64_t __sync_sub_and_fetch_8(volatile void *ptr, uint64_t val) {
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t nv = *p - val;
    *p = nv;
    atomic64_unlock_irqrestore(f);
    return nv;
}

uint64_t __sync_val_compare_and_swap_8(volatile void *ptr, uint64_t oldval, uint64_t newval) {
    uint32_t f = atomic64_lock_irqsave();
    volatile uint64_t *p = (volatile uint64_t *)ptr;
    uint64_t cur = *p;
    if (cur == oldval) *p = newval;
    atomic64_unlock_irqrestore(f);
    return cur;
}

bool __sync_bool_compare_and_swap_8(volatile void *ptr, uint64_t oldval, uint64_t newval) {
    return __atomic_compare_exchange_8(ptr, &oldval, newval, false, 0, 0);
}
