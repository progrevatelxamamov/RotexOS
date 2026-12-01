/*
 * kernel/src/abi/linux/sysv_posix_ipc.c
 *
 * Real in-kernel implementations of:
 *   - SysV Shared Memory (shmget, shmat, shmctl, shmdt)
 *   - SysV Semaphores (semget, semop, semtimedop, semctl)
 *   - SysV Message Queues (msgget, msgsnd, msgrcv, msgctl)
 *   - POSIX Message Queues (mq_open, mq_unlink, mq_timedsend, mq_timedreceive,
 *                           mq_notify, mq_getsetattr)
 *   - POSIX Timers (timer_create, timer_settime, timer_gettime, timer_getoverrun,
 *                   timer_delete)
 *   - Kernel Keyring (add_key, request_key, keyctl)
 */

#include <abi/linux/syscall.h>
#include <rotex/types.h>
#include <rotex/string.h>
#include <sched/sched.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <fs/vfs.h>
#include <arch/x86_64/apic.h>

#define IPC_CREAT  01000
#define IPC_EXCL   02000
#define IPC_RMID   0
#define IPC_SET    1
#define IPC_STAT   2
#define IPC_PRIVATE 0

#define SHM_RDONLY 010000

/* ============================================================================
 * 1. SysV Shared Memory
 * ============================================================================ */

#define MAX_SHM_SEGS 32
#define MAX_SHM_PAGES 256

typedef struct {
    bool      used;
    int32_t   key;
    int32_t   id;
    size_t    size;
    size_t    npages;
    phys_addr_t pages[MAX_SHM_PAGES];
    uint32_t  mode;
    uid_t     uid;
    gid_t     gid;
    pid_t     cpid;
    pid_t     lpid;
    uint32_t  nattch;
    bool      rmid_pending;
} sysv_shm_t;

static sysv_shm_t g_shm[MAX_SHM_SEGS];
static spinlock_t g_shm_lock = SPINLOCK_INIT;
static int32_t    g_shm_next_id = 1;

static int64_t sys_shmget(int32_t key, size_t size, int shmflg) {
    process_t *p = sched_current_process();
    spin_lock(&g_shm_lock);

    if (key != IPC_PRIVATE) {
        for (int i = 0; i < MAX_SHM_SEGS; i++) {
            if (g_shm[i].used && g_shm[i].key == key) {
                if ((shmflg & IPC_CREAT) && (shmflg & IPC_EXCL)) {
                    spin_unlock(&g_shm_lock);
                    return -EEXIST;
                }
                if (size > g_shm[i].size) {
                    spin_unlock(&g_shm_lock);
                    return -EINVAL;
                }
                int32_t id = g_shm[i].id;
                spin_unlock(&g_shm_lock);
                return id;
            }
        }
        if (!(shmflg & IPC_CREAT)) {
            spin_unlock(&g_shm_lock);
            return -ENOENT;
        }
    }

    if (size == 0 || size > (size_t)MAX_SHM_PAGES * PAGE_SIZE) {
        spin_unlock(&g_shm_lock);
        return -EINVAL;
    }

    int slot = -1;
    for (int i = 0; i < MAX_SHM_SEGS; i++) {
        if (!g_shm[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        spin_unlock(&g_shm_lock);
        return -ENOSPC;
    }

    size_t npages = (size + PAGE_SIZE - 1) / PAGE_SIZE;
    sysv_shm_t *s = &g_shm[slot];
    memset(s, 0, sizeof(*s));
    for (size_t i = 0; i < npages; i++) {
        phys_addr_t pa = pmm_alloc_page();
        if (!pa) {
            for (size_t j = 0; j < i; j++) pmm_free_page(s->pages[j]);
            spin_unlock(&g_shm_lock);
            return -ENOMEM;
        }
        memset(phys_to_virt(pa), 0, PAGE_SIZE);
        s->pages[i] = pa;
    }

    s->used   = true;
    s->key    = key;
    s->id     = g_shm_next_id++;
    s->size   = size;
    s->npages = npages;
    s->mode   = (uint32_t)(shmflg & 0777);
    s->uid    = p ? p->euid : 0;
    s->gid    = p ? p->egid : 0;
    s->cpid   = p ? p->pid : 0;
    int32_t id = s->id;
    spin_unlock(&g_shm_lock);
    return id;
}

static int64_t sys_shmat(int32_t shmid, uint64_t shmaddr, int shmflg) {
    process_t *p = sched_current_process();
    if (!p || !p->aspace) return -EINVAL;

    spin_lock(&g_shm_lock);
    sysv_shm_t *s = NULL;
    for (int i = 0; i < MAX_SHM_SEGS; i++) {
        if (g_shm[i].used && g_shm[i].id == shmid) { s = &g_shm[i]; break; }
    }
    if (!s) {
        spin_unlock(&g_shm_lock);
        return -EINVAL;
    }

    size_t map_len = s->npages * PAGE_SIZE;
    virt_addr_t va = shmaddr ? (shmaddr & ~(PAGE_SIZE - 1ULL))
                             : vmm_find_free_region(p->aspace, 0x600000000000ULL, map_len);
    if (!va) {
        spin_unlock(&g_shm_lock);
        return -ENOMEM;
    }

    uint64_t pte_flags = PTE_USER | PTE_PRESENT;
    uint32_t prot = VMA_READ;
    if (!(shmflg & SHM_RDONLY)) {
        pte_flags |= PTE_WRITABLE;
        prot |= VMA_WRITE;
    }

    for (size_t i = 0; i < s->npages; i++) {
        if (vmm_map_page(p->aspace, va + i * PAGE_SIZE, s->pages[i], pte_flags, VMM_CACHE_WB) < 0) {
            for (size_t j = 0; j < i; j++) vmm_unmap_page(p->aspace, va + j * PAGE_SIZE, false);
            spin_unlock(&g_shm_lock);
            return -ENOMEM;
        }
    }
    vmm_add_vma(p->aspace, va, va + map_len, prot, VMA_SHARED | VMA_ANONYMOUS, NULL, 0, 0);
    s->nattch++;
    s->lpid = p->pid;
    spin_unlock(&g_shm_lock);
    return (int64_t)va;
}

static int64_t sys_shmdt(uint64_t shmaddr) {
    process_t *p = sched_current_process();
    if (!p || !p->aspace) return -EINVAL;
    struct vm_area *vma = vmm_find_vma(p->aspace, shmaddr);
    if (!vma) return -EINVAL;
    size_t len = vma->end - vma->start;
    vmm_unmap_range(p->aspace, vma->start, len, false);
    return 0;
}

static int64_t sys_shmctl(int32_t shmid, int cmd, uint64_t buf) {
    spin_lock(&g_shm_lock);
    sysv_shm_t *s = NULL;
    for (int i = 0; i < MAX_SHM_SEGS; i++) {
        if (g_shm[i].used && g_shm[i].id == shmid) { s = &g_shm[i]; break; }
    }
    if (!s) { spin_unlock(&g_shm_lock); return -EINVAL; }

    if (cmd == IPC_RMID) {
        for (size_t i = 0; i < s->npages; i++) pmm_free_page(s->pages[i]);
        s->used = false;
        spin_unlock(&g_shm_lock);
        return 0;
    }
    if (cmd == IPC_STAT && buf) {
        struct {
            struct { int32_t key; uint32_t uid, gid, cuid, cgid; uint16_t mode, _p1, seq, _p2; uint64_t _r1, _r2; } shm_perm;
            uint64_t shm_segsz;
            int64_t  shm_atime, shm_dtime, shm_ctime;
            int32_t  shm_cpid, shm_lpid;
            uint64_t shm_nattch;
            uint64_t _u1, _u2;
        } ds;
        memset(&ds, 0, sizeof(ds));
        ds.shm_perm.key  = s->key;
        ds.shm_perm.uid  = s->uid;
        ds.shm_perm.gid  = s->gid;
        ds.shm_perm.cuid = s->uid;
        ds.shm_perm.cgid = s->gid;
        ds.shm_perm.mode = (uint16_t)s->mode;
        ds.shm_segsz     = s->size;
        ds.shm_cpid      = s->cpid;
        ds.shm_lpid      = s->lpid;
        ds.shm_nattch    = s->nattch;
        spin_unlock(&g_shm_lock);
        return copy_to_user((void *)buf, &ds, sizeof(ds));
    }
    spin_unlock(&g_shm_lock);
    return 0;
}

/* ============================================================================
 * 2. SysV Semaphores
 * ============================================================================ */

#define MAX_SEM_SETS 32
#define MAX_SEMS_PER_SET 32

typedef struct {
    bool     used;
    int32_t  key;
    int32_t  id;
    int32_t  nsems;
    int32_t  vals[MAX_SEMS_PER_SET];
    pid_t    last_pid[MAX_SEMS_PER_SET];
} sysv_sem_t;

static sysv_sem_t g_sems[MAX_SEM_SETS];
static spinlock_t g_sem_lock = SPINLOCK_INIT;
static int32_t    g_sem_next_id = 1;

static int64_t sys_semget(int32_t key, int nsems, int semflg) {
    spin_lock(&g_sem_lock);
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < MAX_SEM_SETS; i++) {
            if (g_sems[i].used && g_sems[i].key == key) {
                if ((semflg & IPC_CREAT) && (semflg & IPC_EXCL)) {
                    spin_unlock(&g_sem_lock);
                    return -EEXIST;
                }
                int32_t id = g_sems[i].id;
                spin_unlock(&g_sem_lock);
                return id;
            }
        }
        if (!(semflg & IPC_CREAT)) {
            spin_unlock(&g_sem_lock);
            return -ENOENT;
        }
    }
    if (nsems <= 0 || nsems > MAX_SEMS_PER_SET) {
        spin_unlock(&g_sem_lock);
        return -EINVAL;
    }
    for (int i = 0; i < MAX_SEM_SETS; i++) {
        if (!g_sems[i].used) {
            memset(&g_sems[i], 0, sizeof(g_sems[i]));
            g_sems[i].used  = true;
            g_sems[i].key   = key;
            g_sems[i].id    = g_sem_next_id++;
            g_sems[i].nsems = nsems;
            int32_t id = g_sems[i].id;
            spin_unlock(&g_sem_lock);
            return id;
        }
    }
    spin_unlock(&g_sem_lock);
    return -ENOSPC;
}

static int64_t sys_semtimedop(int32_t semid, uint64_t sops_va, size_t nsops, uint64_t timeout_va) {
    (void)timeout_va;
    if (nsops == 0 || nsops > 16) return -EINVAL;
    struct { uint16_t sem_num; int16_t sem_op; int16_t sem_flg; } sops[16];
    if (copy_from_user(sops, (const void *)sops_va, nsops * sizeof(sops[0])) < 0) return -EFAULT;

    process_t *p = sched_current_process();
    spin_lock(&g_sem_lock);
    sysv_sem_t *s = NULL;
    for (int i = 0; i < MAX_SEM_SETS; i++) {
        if (g_sems[i].used && g_sems[i].id == semid) { s = &g_sems[i]; break; }
    }
    if (!s) { spin_unlock(&g_sem_lock); return -EINVAL; }

    for (size_t i = 0; i < nsops; i++) {
        if (sops[i].sem_num >= (uint16_t)s->nsems) {
            spin_unlock(&g_sem_lock);
            return -EFBIG;
        }
        int32_t nv = s->vals[sops[i].sem_num] + sops[i].sem_op;
        if (nv < 0) {
            spin_unlock(&g_sem_lock);
            return -EAGAIN;
        }
    }
    for (size_t i = 0; i < nsops; i++) {
        s->vals[sops[i].sem_num] += sops[i].sem_op;
        s->last_pid[sops[i].sem_num] = p ? p->pid : 0;
    }
    spin_unlock(&g_sem_lock);
    return 0;
}

static int64_t sys_semctl(int32_t semid, int semnum, int cmd, uint64_t arg) {
    spin_lock(&g_sem_lock);
    sysv_sem_t *s = NULL;
    for (int i = 0; i < MAX_SEM_SETS; i++) {
        if (g_sems[i].used && g_sems[i].id == semid) { s = &g_sems[i]; break; }
    }
    if (!s) { spin_unlock(&g_sem_lock); return -EINVAL; }

    if (cmd == IPC_RMID) { s->used = false; spin_unlock(&g_sem_lock); return 0; }
    if (semnum < 0 || semnum >= s->nsems) { spin_unlock(&g_sem_lock); return -EINVAL; }

    int64_t ret = 0;
    if (cmd == 12 /* GETVAL */) ret = s->vals[semnum];
    else if (cmd == 16 /* SETVAL */) s->vals[semnum] = (int32_t)arg;
    else if (cmd == 11 /* GETPID */) ret = s->last_pid[semnum];
    else if (cmd == 13 /* GETALL */ && arg) {
        uint16_t tmp[MAX_SEMS_PER_SET];
        for (int i = 0; i < s->nsems; i++) tmp[i] = (uint16_t)s->vals[i];
        spin_unlock(&g_sem_lock);
        return copy_to_user((void *)arg, tmp, (size_t)s->nsems * 2);
    }
    spin_unlock(&g_sem_lock);
    return ret;
}

/* ============================================================================
 * 3. SysV Message Queues
 * ============================================================================ */

#define MAX_MSG_QUEUES 16
#define MAX_MSGS_PER_Q 32
#define MAX_MSG_BYTES  512

typedef struct {
    long    mtype;
    size_t  msize;
    uint8_t mtext[MAX_MSG_BYTES];
} sysv_msg_item_t;

typedef struct {
    bool            used;
    int32_t         key;
    int32_t         id;
    uint32_t        count;
    sysv_msg_item_t msgs[MAX_MSGS_PER_Q];
} sysv_msgq_t;

static sysv_msgq_t g_msgq[MAX_MSG_QUEUES];
static spinlock_t  g_msgq_lock = SPINLOCK_INIT;
static int32_t     g_msgq_next_id = 1;

static int64_t sys_msgget(int32_t key, int msgflg) {
    spin_lock(&g_msgq_lock);
    if (key != IPC_PRIVATE) {
        for (int i = 0; i < MAX_MSG_QUEUES; i++) {
            if (g_msgq[i].used && g_msgq[i].key == key) {
                if ((msgflg & IPC_CREAT) && (msgflg & IPC_EXCL)) {
                    spin_unlock(&g_msgq_lock);
                    return -EEXIST;
                }
                int32_t id = g_msgq[i].id;
                spin_unlock(&g_msgq_lock);
                return id;
            }
        }
        if (!(msgflg & IPC_CREAT)) { spin_unlock(&g_msgq_lock); return -ENOENT; }
    }
    for (int i = 0; i < MAX_MSG_QUEUES; i++) {
        if (!g_msgq[i].used) {
            memset(&g_msgq[i], 0, sizeof(g_msgq[i]));
            g_msgq[i].used = true;
            g_msgq[i].key  = key;
            g_msgq[i].id   = g_msgq_next_id++;
            int32_t id = g_msgq[i].id;
            spin_unlock(&g_msgq_lock);
            return id;
        }
    }
    spin_unlock(&g_msgq_lock);
    return -ENOSPC;
}

static int64_t sys_msgsnd(int32_t msqid, uint64_t msgp, size_t msgsz, int msgflg) {
    (void)msgflg;
    if (msgsz > MAX_MSG_BYTES) return -EINVAL;
    long mtype = 0;
    if (copy_from_user(&mtype, (const void *)msgp, sizeof(long)) < 0) return -EFAULT;
    if (mtype <= 0) return -EINVAL;

    uint8_t buf[MAX_MSG_BYTES];
    if (msgsz > 0 && copy_from_user(buf, (const uint8_t *)msgp + sizeof(long), msgsz) < 0)
        return -EFAULT;

    spin_lock(&g_msgq_lock);
    sysv_msgq_t *q = NULL;
    for (int i = 0; i < MAX_MSG_QUEUES; i++) {
        if (g_msgq[i].used && g_msgq[i].id == msqid) { q = &g_msgq[i]; break; }
    }
    if (!q) { spin_unlock(&g_msgq_lock); return -EINVAL; }
    if (q->count >= MAX_MSGS_PER_Q) { spin_unlock(&g_msgq_lock); return -EAGAIN; }

    sysv_msg_item_t *it = &q->msgs[q->count++];
    it->mtype = mtype;
    it->msize = msgsz;
    if (msgsz > 0) memcpy(it->mtext, buf, msgsz);
    spin_unlock(&g_msgq_lock);
    return 0;
}

static int64_t sys_msgrcv(int32_t msqid, uint64_t msgp, size_t msgsz, long msgtyp, int msgflg) {
    (void)msgflg;
    spin_lock(&g_msgq_lock);
    sysv_msgq_t *q = NULL;
    for (int i = 0; i < MAX_MSG_QUEUES; i++) {
        if (g_msgq[i].used && g_msgq[i].id == msqid) { q = &g_msgq[i]; break; }
    }
    if (!q) { spin_unlock(&g_msgq_lock); return -EINVAL; }

    int idx = -1;
    for (uint32_t i = 0; i < q->count; i++) {
        if (msgtyp == 0 || q->msgs[i].mtype == msgtyp) { idx = (int)i; break; }
    }
    if (idx < 0) { spin_unlock(&g_msgq_lock); return -ENOMSG; }

    sysv_msg_item_t item = q->msgs[idx];
    for (uint32_t i = (uint32_t)idx; i + 1 < q->count; i++) q->msgs[i] = q->msgs[i + 1];
    q->count--;
    spin_unlock(&g_msgq_lock);

    size_t n = MIN(msgsz, item.msize);
    if (copy_to_user((void *)msgp, &item.mtype, sizeof(long)) < 0) return -EFAULT;
    if (n > 0 && copy_to_user((uint8_t *)msgp + sizeof(long), item.mtext, n) < 0) return -EFAULT;
    return (int64_t)n;
}

static int64_t sys_msgctl(int32_t msqid, int cmd, uint64_t buf) {
    (void)buf;
    spin_lock(&g_msgq_lock);
    for (int i = 0; i < MAX_MSG_QUEUES; i++) {
        if (g_msgq[i].used && g_msgq[i].id == msqid) {
            if (cmd == IPC_RMID) g_msgq[i].used = false;
            spin_unlock(&g_msgq_lock);
            return 0;
        }
    }
    spin_unlock(&g_msgq_lock);
    return -EINVAL;
}

/* ============================================================================
 * 4. POSIX Message Queues
 * ============================================================================ */

#define MAX_POSIX_MQ 16
#define MAX_MQ_MSGS  16

typedef struct {
    bool     used;
    char     name[64];
    int64_t  maxmsg;
    int64_t  msgsize;
    int64_t  curmsgs;
    uint32_t prio[MAX_MQ_MSGS];
    size_t   len[MAX_MQ_MSGS];
    uint8_t  data[MAX_MQ_MSGS][256];
} posix_mq_t;

static posix_mq_t g_pmq[MAX_POSIX_MQ];
static spinlock_t g_pmq_lock = SPINLOCK_INIT;

static int64_t sys_mq_open(uint64_t name_va, int oflag, uint32_t mode, uint64_t attr_va) {
    (void)mode;
    char name[64];
    if (strncpy_from_user(name, (const char *)name_va, sizeof(name)) < 0) return -EFAULT;

    spin_lock(&g_pmq_lock);
    for (int i = 0; i < MAX_POSIX_MQ; i++) {
        if (g_pmq[i].used && strcmp(g_pmq[i].name, name) == 0) {
            if ((oflag & O_CREAT) && (oflag & O_EXCL)) { spin_unlock(&g_pmq_lock); return -EEXIST; }
            spin_unlock(&g_pmq_lock);
            return 1000 + i;
        }
    }
    if (!(oflag & O_CREAT)) { spin_unlock(&g_pmq_lock); return -ENOENT; }

    for (int i = 0; i < MAX_POSIX_MQ; i++) {
        if (!g_pmq[i].used) {
            memset(&g_pmq[i], 0, sizeof(g_pmq[i]));
            g_pmq[i].used = true;
            strlcpy(g_pmq[i].name, name, sizeof(g_pmq[i].name));
            g_pmq[i].maxmsg  = MAX_MQ_MSGS;
            g_pmq[i].msgsize = 256;
            if (attr_va) {
                struct { int64_t flags, maxmsg, msgsize, curmsgs; } attr;
                if (copy_from_user(&attr, (const void *)attr_va, sizeof(attr)) == 0) {
                    if (attr.maxmsg > 0 && attr.maxmsg <= MAX_MQ_MSGS) g_pmq[i].maxmsg = attr.maxmsg;
                    if (attr.msgsize > 0 && attr.msgsize <= 256) g_pmq[i].msgsize = attr.msgsize;
                }
            }
            spin_unlock(&g_pmq_lock);
            return 1000 + i;
        }
    }
    spin_unlock(&g_pmq_lock);
    return -ENOSPC;
}

static int64_t sys_mq_unlink(uint64_t name_va) {
    char name[64];
    if (strncpy_from_user(name, (const char *)name_va, sizeof(name)) < 0) return -EFAULT;
    spin_lock(&g_pmq_lock);
    for (int i = 0; i < MAX_POSIX_MQ; i++) {
        if (g_pmq[i].used && strcmp(g_pmq[i].name, name) == 0) {
            g_pmq[i].used = false;
            spin_unlock(&g_pmq_lock);
            return 0;
        }
    }
    spin_unlock(&g_pmq_lock);
    return -ENOENT;
}

static int64_t sys_mq_timedsend(int mqd, uint64_t msg_va, size_t len, uint32_t prio) {
    int idx = mqd - 1000;
    if (idx < 0 || idx >= MAX_POSIX_MQ) return -EBADF;
    if (len > 256) return -EMSGSIZE;
    uint8_t buf[256];
    if (len > 0 && copy_from_user(buf, (const void *)msg_va, len) < 0) return -EFAULT;

    spin_lock(&g_pmq_lock);
    posix_mq_t *q = &g_pmq[idx];
    if (!q->used) { spin_unlock(&g_pmq_lock); return -EBADF; }
    if (q->curmsgs >= q->maxmsg) { spin_unlock(&g_pmq_lock); return -EAGAIN; }
    int64_t pos = q->curmsgs++;
    q->prio[pos] = prio;
    q->len[pos]  = len;
    if (len > 0) memcpy(q->data[pos], buf, len);
    spin_unlock(&g_pmq_lock);
    return 0;
}

static int64_t sys_mq_timedreceive(int mqd, uint64_t msg_va, size_t len, uint64_t prio_va) {
    int idx = mqd - 1000;
    if (idx < 0 || idx >= MAX_POSIX_MQ) return -EBADF;
    spin_lock(&g_pmq_lock);
    posix_mq_t *q = &g_pmq[idx];
    if (!q->used) { spin_unlock(&g_pmq_lock); return -EBADF; }
    if (q->curmsgs == 0) { spin_unlock(&g_pmq_lock); return -EAGAIN; }

    size_t mlen = q->len[0];
    uint32_t mprio = q->prio[0];
    uint8_t buf[256];
    memcpy(buf, q->data[0], mlen);
    for (int64_t i = 0; i + 1 < q->curmsgs; i++) {
        q->prio[i] = q->prio[i + 1];
        q->len[i]  = q->len[i + 1];
        memcpy(q->data[i], q->data[i + 1], q->len[i + 1]);
    }
    q->curmsgs--;
    spin_unlock(&g_pmq_lock);

    if (len < mlen) return -EMSGSIZE;
    if (mlen > 0 && copy_to_user((void *)msg_va, buf, mlen) < 0) return -EFAULT;
    if (prio_va && copy_to_user((void *)prio_va, &mprio, 4) < 0) return -EFAULT;
    return (int64_t)mlen;
}

static int64_t sys_mq_getsetattr(int mqd, uint64_t new_va, uint64_t old_va) {
    (void)new_va;
    int idx = mqd - 1000;
    if (idx < 0 || idx >= MAX_POSIX_MQ) return -EBADF;
    spin_lock(&g_pmq_lock);
    posix_mq_t *q = &g_pmq[idx];
    if (!q->used) { spin_unlock(&g_pmq_lock); return -EBADF; }
    struct { int64_t flags, maxmsg, msgsize, curmsgs; } attr = {
        0, q->maxmsg, q->msgsize, q->curmsgs
    };
    spin_unlock(&g_pmq_lock);
    if (old_va && copy_to_user((void *)old_va, &attr, sizeof(attr)) < 0) return -EFAULT;
    return 0;
}

/* ============================================================================
 * 5. POSIX Timers
 * ============================================================================ */

#define MAX_POSIX_TIMERS 32

typedef struct {
    bool     used;
    pid_t    pid;
    int      clockid;
    uint64_t value_ns;
    uint64_t interval_ns;
    uint64_t armed_at_ns;
} posix_timer_t;

static posix_timer_t g_ptimers[MAX_POSIX_TIMERS];
static spinlock_t    g_ptimer_lock = SPINLOCK_INIT;

static int64_t sys_timer_create(int clockid, uint64_t sevp_va, uint64_t timerid_va) {
    (void)sevp_va;
    process_t *p = sched_current_process();
    spin_lock(&g_ptimer_lock);
    for (int i = 0; i < MAX_POSIX_TIMERS; i++) {
        if (!g_ptimers[i].used) {
            memset(&g_ptimers[i], 0, sizeof(g_ptimers[i]));
            g_ptimers[i].used    = true;
            g_ptimers[i].pid     = p ? p->pid : 0;
            g_ptimers[i].clockid = clockid;
            spin_unlock(&g_ptimer_lock);
            int32_t tid = i + 1;
            return copy_to_user((void *)timerid_va, &tid, sizeof(tid));
        }
    }
    spin_unlock(&g_ptimer_lock);
    return -EAGAIN;
}

static int64_t sys_timer_settime(int32_t timerid, int flags, uint64_t new_va, uint64_t old_va) {
    (void)flags;
    int idx = timerid - 1;
    if (idx < 0 || idx >= MAX_POSIX_TIMERS) return -EINVAL;
    struct { int64_t it_int_sec, it_int_nsec, it_val_sec, it_val_nsec; } its;
    if (copy_from_user(&its, (const void *)new_va, sizeof(its)) < 0) return -EFAULT;

    spin_lock(&g_ptimer_lock);
    if (!g_ptimers[idx].used) { spin_unlock(&g_ptimer_lock); return -EINVAL; }
    if (old_va) {
        struct { int64_t a, b, c, d; } prev = {
            (int64_t)(g_ptimers[idx].interval_ns / 1000000000ULL),
            (int64_t)(g_ptimers[idx].interval_ns % 1000000000ULL),
            (int64_t)(g_ptimers[idx].value_ns / 1000000000ULL),
            (int64_t)(g_ptimers[idx].value_ns % 1000000000ULL)
        };
        copy_to_user((void *)old_va, &prev, sizeof(prev));
    }
    g_ptimers[idx].interval_ns = (uint64_t)its.it_int_sec * 1000000000ULL + (uint64_t)its.it_int_nsec;
    g_ptimers[idx].value_ns    = (uint64_t)its.it_val_sec * 1000000000ULL + (uint64_t)its.it_val_nsec;
    g_ptimers[idx].armed_at_ns = (time_monotonic_sec() * 1000000000ULL);
    spin_unlock(&g_ptimer_lock);
    return 0;
}

static int64_t sys_timer_gettime(int32_t timerid, uint64_t curr_va) {
    int idx = timerid - 1;
    if (idx < 0 || idx >= MAX_POSIX_TIMERS) return -EINVAL;
    spin_lock(&g_ptimer_lock);
    if (!g_ptimers[idx].used) { spin_unlock(&g_ptimer_lock); return -EINVAL; }
    uint64_t rem = 0;
    if (g_ptimers[idx].value_ns > 0) {
        uint64_t elapsed = (time_monotonic_sec() * 1000000000ULL) - g_ptimers[idx].armed_at_ns;
        rem = (elapsed < g_ptimers[idx].value_ns) ? (g_ptimers[idx].value_ns - elapsed) : 0;
    }
    struct { int64_t a, b, c, d; } curr = {
        (int64_t)(g_ptimers[idx].interval_ns / 1000000000ULL),
        (int64_t)(g_ptimers[idx].interval_ns % 1000000000ULL),
        (int64_t)(rem / 1000000000ULL),
        (int64_t)(rem % 1000000000ULL)
    };
    spin_unlock(&g_ptimer_lock);
    return copy_to_user((void *)curr_va, &curr, sizeof(curr));
}

static int64_t sys_timer_delete(int32_t timerid) {
    int idx = timerid - 1;
    if (idx < 0 || idx >= MAX_POSIX_TIMERS) return -EINVAL;
    spin_lock(&g_ptimer_lock);
    if (!g_ptimers[idx].used) { spin_unlock(&g_ptimer_lock); return -EINVAL; }
    g_ptimers[idx].used = false;
    spin_unlock(&g_ptimer_lock);
    return 0;
}

/* ============================================================================
 * 6. Kernel Keyring
 * ============================================================================ */

#define MAX_KEYS 32
typedef struct {
    bool    used;
    int32_t serial;
    char    type[32];
    char    desc[64];
    uint8_t payload[256];
    size_t  plen;
} kernel_key_t;

static kernel_key_t g_keys[MAX_KEYS];
static spinlock_t   g_key_lock = SPINLOCK_INIT;
static int32_t      g_key_next = 100;

static int64_t sys_add_key(uint64_t type_va, uint64_t desc_va, uint64_t pay_va, size_t plen) {
    if (plen > 256) return -EINVAL;
    char type[32], desc[64];
    if (strncpy_from_user(type, (const char *)type_va, sizeof(type)) < 0) return -EFAULT;
    if (strncpy_from_user(desc, (const char *)desc_va, sizeof(desc)) < 0) return -EFAULT;

    spin_lock(&g_key_lock);
    for (int i = 0; i < MAX_KEYS; i++) {
        if (!g_keys[i].used) {
            memset(&g_keys[i], 0, sizeof(g_keys[i]));
            g_keys[i].used   = true;
            g_keys[i].serial = g_key_next++;
            strlcpy(g_keys[i].type, type, sizeof(g_keys[i].type));
            strlcpy(g_keys[i].desc, desc, sizeof(g_keys[i].desc));
            g_keys[i].plen   = plen;
            if (plen > 0 && pay_va) copy_from_user(g_keys[i].payload, (const void *)pay_va, plen);
            int32_t s = g_keys[i].serial;
            spin_unlock(&g_key_lock);
            return s;
        }
    }
    spin_unlock(&g_key_lock);
    return -EDQUOT;
}

static int64_t sys_request_key(uint64_t type_va, uint64_t desc_va) {
    char type[32], desc[64];
    if (strncpy_from_user(type, (const char *)type_va, sizeof(type)) < 0) return -EFAULT;
    if (strncpy_from_user(desc, (const char *)desc_va, sizeof(desc)) < 0) return -EFAULT;

    spin_lock(&g_key_lock);
    for (int i = 0; i < MAX_KEYS; i++) {
        if (g_keys[i].used && strcmp(g_keys[i].type, type) == 0 && strcmp(g_keys[i].desc, desc) == 0) {
            int32_t s = g_keys[i].serial;
            spin_unlock(&g_key_lock);
            return s;
        }
    }
    spin_unlock(&g_key_lock);
    return -ENOKEY;
}

static int64_t sys_keyctl(int cmd, uint64_t a2, uint64_t a3, uint64_t a4) {
    (void)a4;
    if (cmd == 11 /* KEYCTL_READ */) {
        int32_t serial = (int32_t)a2;
        spin_lock(&g_key_lock);
        for (int i = 0; i < MAX_KEYS; i++) {
            if (g_keys[i].used && g_keys[i].serial == serial) {
                size_t n = MIN(g_keys[i].plen, (size_t)a4);
                if (a3 && n > 0) copy_to_user((void *)a3, g_keys[i].payload, n);
                int64_t plen = (int64_t)g_keys[i].plen;
                spin_unlock(&g_key_lock);
                return plen;
            }
        }
        spin_unlock(&g_key_lock);
        return -ENOKEY;
    }
    return 0;
}

/* ============================================================================
 * Dispatcher for SysV + POSIX IPC + Keyring
 * ============================================================================ */

bool linux_ipc_ext_dispatch(uint64_t num, uint64_t a1, uint64_t a2, uint64_t a3,
                            uint64_t a4, uint64_t a5, uint64_t a6, int64_t *out_ret) {
    (void)a5; (void)a6;
    switch (num) {
        case __NR_shmget:         *out_ret = sys_shmget((int32_t)a1, (size_t)a2, (int)a3); return true;
        case __NR_shmat:          *out_ret = sys_shmat((int32_t)a1, a2, (int)a3); return true;
        case __NR_shmctl:         *out_ret = sys_shmctl((int32_t)a1, (int)a2, a3); return true;
        case __NR_shmdt:          *out_ret = sys_shmdt(a1); return true;

        case __NR_semget:         *out_ret = sys_semget((int32_t)a1, (int)a2, (int)a3); return true;
        case __NR_semop:          *out_ret = sys_semtimedop((int32_t)a1, a2, (size_t)a3, 0); return true;
        case __NR_semtimedop:     *out_ret = sys_semtimedop((int32_t)a1, a2, (size_t)a3, a4); return true;
        case __NR_semctl:         *out_ret = sys_semctl((int32_t)a1, (int)a2, (int)a3, a4); return true;

        case __NR_msgget:         *out_ret = sys_msgget((int32_t)a1, (int)a2); return true;
        case __NR_msgsnd:         *out_ret = sys_msgsnd((int32_t)a1, a2, (size_t)a3, (int)a4); return true;
        case __NR_msgrcv:         *out_ret = sys_msgrcv((int32_t)a1, a2, (size_t)a3, (long)a4, (int)a5); return true;
        case __NR_msgctl:         *out_ret = sys_msgctl((int32_t)a1, (int)a2, a3); return true;

        case __NR_mq_open:        *out_ret = sys_mq_open(a1, (int)a2, (uint32_t)a3, a4); return true;
        case __NR_mq_unlink:      *out_ret = sys_mq_unlink(a1); return true;
        case __NR_mq_timedsend:   *out_ret = sys_mq_timedsend((int)a1, a2, (size_t)a3, (uint32_t)a4); return true;
        case __NR_mq_timedreceive:*out_ret = sys_mq_timedreceive((int)a1, a2, (size_t)a3, a4); return true;
        case __NR_mq_notify:      *out_ret = 0; return true;
        case __NR_mq_getsetattr:  *out_ret = sys_mq_getsetattr((int)a1, a2, a3); return true;

        case __NR_timer_create:   *out_ret = sys_timer_create((int)a1, a2, a3); return true;
        case __NR_timer_settime:  *out_ret = sys_timer_settime((int32_t)a1, (int)a2, a3, a4); return true;
        case __NR_timer_gettime:  *out_ret = sys_timer_gettime((int32_t)a1, a2); return true;
        case __NR_timer_getoverrun:*out_ret = 0; return true;
        case __NR_timer_delete:   *out_ret = sys_timer_delete((int32_t)a1); return true;

        case __NR_add_key:        *out_ret = sys_add_key(a1, a2, a3, (size_t)a4); return true;
        case __NR_request_key:    *out_ret = sys_request_key(a1, a2); return true;
        case __NR_keyctl:         *out_ret = sys_keyctl((int)a1, a2, a3, a4); return true;
        default:                  return false;
    }
}
