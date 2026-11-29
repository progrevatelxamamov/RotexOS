/*
 * RotexOS - SMP Atomic Primitives, Ticket Spinlocks, Mutexes, and Semaphores
 *
 * Uses pure baseline x86_64 instructions (LOCK XADD, PAUSE, PUSHFQ/CLI)
 * so it operates identically on Windows 7-era Core 2 Duo / Phenom II CPUs
 * and modern Zen / Core Ultra processors.
 */

#ifndef ROTEX_SYNC_H
#define ROTEX_SYNC_H

#include <rotex/types.h>
#include <rotex/list.h>

typedef struct {
    volatile uint32_t next_ticket;
    volatile uint32_t now_serving;
} spinlock_t;

#define SPINLOCK_INIT { 0, 0 }

static inline uint64_t irq_save_disable(void) {
    uint64_t rflags;
    __asm__ volatile(
        "pushfq\n\t"
        "popq %0\n\t"
        "cli"
        : "=r"(rflags)
        :
        : "memory"
    );
    return rflags;
}

static inline void irq_restore(uint64_t rflags) {
    __asm__ volatile(
        "pushq %0\n\t"
        "popfq"
        :
        : "r"(rflags)
        : "memory", "cc"
    );
}

static inline void cpu_relax(void) {
    __asm__ volatile("pause" ::: "memory");
}

static inline void spinlock_init(spinlock_t *lock) {
    lock->next_ticket = 0;
    lock->now_serving = 0;
}

static inline void spin_lock(spinlock_t *lock) {
    uint32_t ticket = __atomic_fetch_add(&lock->next_ticket, 1, __ATOMIC_RELAXED);
    while (__atomic_load_n(&lock->now_serving, __ATOMIC_ACQUIRE) != ticket) {
        cpu_relax();
    }
}

static inline bool spin_trylock(spinlock_t *lock) {
    uint32_t current = __atomic_load_n(&lock->now_serving, __ATOMIC_RELAXED);
    return __atomic_compare_exchange_n(&lock->next_ticket, &current, current + 1,
                                       false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static inline void spin_unlock(spinlock_t *lock) {
    __atomic_fetch_add(&lock->now_serving, 1, __ATOMIC_RELEASE);
}

static inline uint64_t spin_lock_irqsave(spinlock_t *lock) {
    uint64_t flags = irq_save_disable();
    spin_lock(lock);
    return flags;
}

static inline void spin_unlock_irqrestore(spinlock_t *lock, uint64_t flags) {
    spin_unlock(lock);
    irq_restore(flags);
}

/* Counting semaphore (used by uACPI, subsystems, and driver wait paths) */
typedef struct ksemaphore {
    spinlock_t lock;
    volatile uint32_t count;
    struct list_head waiters;
} ksemaphore_t;

void ksem_init(ksemaphore_t *sem, uint32_t initial_count);
int  ksem_wait_timeout(ksemaphore_t *sem, uint64_t timeout_ms);
void ksem_wait(ksemaphore_t *sem);
bool ksem_trywait(ksemaphore_t *sem);
void ksem_signal(ksemaphore_t *sem);

/* Sleeping mutex */
typedef struct kmutex {
    ksemaphore_t sem;
    volatile tid_t owner_tid;
} kmutex_t;

void kmutex_init(kmutex_t *mtx);
void kmutex_lock(kmutex_t *mtx);
bool kmutex_trylock(kmutex_t *mtx);
void kmutex_unlock(kmutex_t *mtx);

#endif /* ROTEX_SYNC_H */
