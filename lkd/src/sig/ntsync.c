/* ntsync.c: /dev/ntsync. Models drivers/misc/ntsync.c (Linux 6.14) and include/uapi/linux/ntsync.h. Owner: sig.
 *
 * Wine 11 (dlls/ntdll/unix/sync.c, server/inproc_sync.c) keeps NT events, mutexes and semaphores in this
 * device when it can open it: wineserver creates the objects and hands each process a descriptor of the
 * objects it uses, and waits and signals then stay in the process instead of being wineserver round trips
 * (about 12 us each under LKD; Rocket League makes tens of thousands a second).
 *
 * State. Every guest process is its own host process, so the device and its objects live in "ntsync2.shm" of
 * the family directory, mapped MAP_SHARED by every process that uses them. The locks are the kernel's, as spin
 * locks (holder's host pid, taken over from a dead holder, futex.c): one per object (its state, its queues, its
 * references), and wait_all_lock for whatever touches several objects at once, WAIT_ALL waits and the signals of
 * an object such a wait names (nall). A third, table_lock, guards the allocation of slots and the inode hash.
 * Order: wait_all_lock, table_lock, object lock; only a holder of wait_all_lock holds several object locks. With one
 * lock for everything, 8 threads that poll events of their own take 4.7 us a poll instead of 0.24, and a game's threads
 * make 250,000 calls a second (ELDEN RING NIGHTREIGN). The 2 in the file's name is its layout's version. Zero-filled
 * memory is an empty table.
 *
 * Identity. A guest descriptor of a device or an object is an fd object whose private part names a slot and
 * its generation. Its host side is an anchor: the read end of a host pipe whose write end is closed; its
 * inode is unique while it is open. The slot records the inode and a hash finds the slot again from it, so
 * SCM_RIGHTS carries the anchor and the receiver gets the same object (lkd_ntsync_import). macOS gives the inode
 * to another pipe once the anchor is closed everywhere: a new anchor takes it from a slot that outlived its own
 * (slot_retire).
 *
 * Lifetime. A slot counts the fd objects that refer to it in every process (created, received), plus one per
 * object of a device and one per queued wait. The last release frees it. A host process does not close its
 * guest descriptors when it exits (the host kernel closes its fds), so the exit of its last guest process
 * releases what it still holds (sig_ntsync_host_exit); only a process killed outright leaks its references, until
 * a new anchor gets the inode of the slot's.
 * A fork child's copies are not counted and do not release: the child execs or exits, as Wine's do; a child
 * that keeps using an object after its parent closed it finds it gone (-EINVAL). An anchor received through
 * SCM_RIGHTS must also look like one (no writer, empty), so that an ordinary pipe that happens to get the
 * inode of a leaked anchor is never taken for an object.
 *
 * Waits follow the kernel. A wait first tries to acquire what it names; otherwise it queues an entry on each object
 * and sleeps on the sleeper of its waiter slot (futex.c), which signals to its task ring. A task keeps its slot from
 * one wait to the next. Whoever changes an object then acquires it for the waiters it satisfies, oldest first,
 * WAIT_ALL waiters before WAIT_ANY ones (try_wake_all_obj, try_wake_any_obj): pulsed and auto-reset events and mutexes
 * are handed over exactly. The waiter's word tells who was first (the kernel's q->signaled): the object a waker
 * acquired for it, or the waiter's own timeout. The wake itself, a system call, comes after the locks. A waiter whose
 * process died is dropped instead of being handed objects.
 */
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <stddef.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ntsync.h"
#include "sig_priv.h"

#define NT_OBJS 65536u
#define NT_HASH 131072u /* power of two, twice the slots: linear probing never fills it */
#define NT_WAITERS 4096u
#define NT_MAX_WAIT 64u
#define NT_ENTS (NT_MAX_WAIT + 1) /* and the alert */
#define NT_CLOSED 0x7fffffffu      /* a waiter's word: it gave up, nothing may be acquired for it */
#define NT_WAIT_REALTIME 0x1u

/* include/uapi/linux/ntsync.h: _IOW / _IOR / _IOWR('N', nr, type), asm-generic/ioctl.h encoding */
#define NT_IOC(dir, nr, size) (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | ((uint32_t)'N' << 8) | (uint32_t)(nr))
#define NT_W 1u
#define NT_R 2u
#define NTSYNC_IOC_CREATE_SEM   NT_IOC(NT_W, 0x80, 8)
#define NTSYNC_IOC_SEM_RELEASE  NT_IOC(NT_W | NT_R, 0x81, 4)
#define NTSYNC_IOC_WAIT_ANY     NT_IOC(NT_W | NT_R, 0x82, 40)
#define NTSYNC_IOC_WAIT_ALL     NT_IOC(NT_W | NT_R, 0x83, 40)
#define NTSYNC_IOC_CREATE_MUTEX NT_IOC(NT_W, 0x84, 8)
#define NTSYNC_IOC_MUTEX_UNLOCK NT_IOC(NT_W | NT_R, 0x85, 8)
#define NTSYNC_IOC_MUTEX_KILL   NT_IOC(NT_W, 0x86, 4)
#define NTSYNC_IOC_CREATE_EVENT NT_IOC(NT_W, 0x87, 8)
#define NTSYNC_IOC_EVENT_SET    NT_IOC(NT_R, 0x88, 4)
#define NTSYNC_IOC_EVENT_RESET  NT_IOC(NT_R, 0x89, 4)
#define NTSYNC_IOC_EVENT_PULSE  NT_IOC(NT_R, 0x8a, 4)
#define NTSYNC_IOC_SEM_READ     NT_IOC(NT_R, 0x8b, 8)
#define NTSYNC_IOC_MUTEX_READ   NT_IOC(NT_R, 0x8c, 8)
#define NTSYNC_IOC_EVENT_READ   NT_IOC(NT_R, 0x8d, 8)

struct nt_wait_args { uint64_t timeout, objs; uint32_t count, index, flags, owner, alert, pad; };
_Static_assert(sizeof(struct nt_wait_args) == 40, "struct ntsync_wait_args");

enum { NT_FREE = 0, NT_DEV, NT_SEM, NT_MUTEX, NT_EVENT };

struct nt_list { uint32_t head, tail; }; /* entry numbers, 0 none */

struct nt_obj { /* a cache line each: objects of different threads do not share one */
    _Alignas(128) _Atomic uint32_t lock;
    uint32_t type, gen, refs, dev; /* dev: slot of the object's device (1-based), 0 for a device */
    uint32_t a, b, c;              /* sem: count, max; mutex: owner, count, abandoned; event: manual, signaled */
    uint64_t ino;                  /* anchor identity */
    uint32_t nwait;                /* queued entries that name it (objects and alerts) */
    _Atomic uint32_t nall;         /* WAIT_ALL entries among them: changes with wait_all_lock held as well */
    struct nt_list any, all;
    uint32_t next_free;
};

struct nt_ent { uint32_t next, prev, slot; }; /* number: waiter index * NT_ENTS + position + 1; slot 0: not queued */

struct nt_waiter {
    _Alignas(128) struct fx_sleeper s; /* word: 0 waiting, else 1 + index acquired, or NT_CLOSED */
    _Atomic uint32_t used;             /* host pid of the task that owns it */
    uint32_t count, owner;             /* entry count: the alert */
    int32_t err;                       /* 0 or -LX_EOWNERDEAD */
    struct nt_ent e[NT_ENTS];
};

struct nt_hent { uint64_t ino; uint32_t slot, _pad; };

struct nt_shm {
    _Alignas(128) _Atomic uint32_t wait_all_lock;
    _Alignas(128) _Atomic uint32_t table_lock;
    uint32_t high, free_head;
    _Alignas(128) _Atomic uint32_t whint;
    struct nt_hent hash[NT_HASH];
    struct nt_obj o[NT_OBJS];
    struct nt_waiter w[NT_WAITERS];
};

struct nt_file { uint32_t slot, gen; pid_t pid; int anchor; struct nt_file *prev, *next; };

static struct nt_shm *g_nt;
/* The descriptors of this host process, released at its exit (sig_ntsync_host_exit). */
static pthread_mutex_t g_files_lock = PTHREAD_MUTEX_INITIALIZER;
static struct nt_file *g_files;
static pthread_mutex_t g_map_lock = PTHREAD_MUTEX_INITIALIZER;
static const lkd_fd_ops g_dev_ops, g_obj_ops;

/* ---- the shared file ---------------------------------------------------------------------------- */

static struct nt_shm *nt_map(void)
{
    struct nt_shm *m = __atomic_load_n(&g_nt, __ATOMIC_ACQUIRE);
    if (m) return m;
    pthread_mutex_lock(&g_map_lock);
    if (!g_nt) {
        const char *d = lkd_famsvc_dir();
        char path[1024];
        if (d && snprintf(path, sizeof path, "%s/ntsync2.shm", d) < (int)sizeof path) {
            int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            if (fd >= 0) {
                struct stat st;
                if (fstat(fd, &st) == 0 && (st.st_size >= (off_t)sizeof(struct nt_shm) ||
                                            ftruncate(fd, (off_t)sizeof(struct nt_shm)) == 0)) {
                    void *p = mmap(NULL, sizeof(struct nt_shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                    if (p != MAP_FAILED) __atomic_store_n(&g_nt, (struct nt_shm *)p, __ATOMIC_RELEASE);
                }
                close(fd);
            }
        }
    }
    pthread_mutex_unlock(&g_map_lock);
    return g_nt;
}

int lkd_ntsync_available(void)
{
    const char *e = getenv("LKD_NTSYNC");
    if (e && !strcmp(e, "0")) return 0;
    return lkd_famsvc_dir() != NULL;
}

static struct nt_obj *obj(uint32_t slot) { return &g_nt->o[slot - 1]; }
static void obj_lock(struct nt_obj *o) { sig_spin_lock(&o->lock); }
static void obj_unlock(struct nt_obj *o) { sig_spin_unlock(&o->lock); }
static void table_lock(void) { sig_spin_lock(&g_nt->table_lock); }
static void table_unlock(void) { sig_spin_unlock(&g_nt->table_lock); }
static void all_lock(void) { sig_spin_lock(&g_nt->wait_all_lock); }
static void all_unlock(void) { sig_spin_unlock(&g_nt->wait_all_lock); }
static uint32_t ld(const uint32_t *p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }

/* ---- anchors and the inode hash (table_lock) ------------------------------------------------------- */

static uint32_t hash_home(uint64_t ino) { return (uint32_t)((ino * 0x9e3779b97f4a7c15ull) >> 40) & (NT_HASH - 1); }

static void hash_put(uint64_t ino, uint32_t slot)
{
    for (uint32_t i = hash_home(ino);; i = (i + 1) & (NT_HASH - 1))
        if (!g_nt->hash[i].ino) { g_nt->hash[i].ino = ino; g_nt->hash[i].slot = slot; return; }
}

static uint32_t hash_get(uint64_t ino)
{
    for (uint32_t i = hash_home(ino);; i = (i + 1) & (NT_HASH - 1)) {
        if (!g_nt->hash[i].ino) return 0;
        if (g_nt->hash[i].ino == ino) return g_nt->hash[i].slot;
    }
}

/* Removes the entry of slot under ino, unless a newer slot took the inode (slot_retire). Linear probing deletion
 * without tombstones: shift back the entries whose home lies before the hole. */
static void hash_del(uint64_t ino, uint32_t slot)
{
    uint32_t i = hash_home(ino);
    while (g_nt->hash[i].ino && (g_nt->hash[i].ino != ino || g_nt->hash[i].slot != slot)) i = (i + 1) & (NT_HASH - 1);
    if (!g_nt->hash[i].ino) return;
    for (uint32_t j = i;;) {
        j = (j + 1) & (NT_HASH - 1);
        if (!g_nt->hash[j].ino) break;
        uint32_t k = hash_home(g_nt->hash[j].ino);
        if (((j - k) & (NT_HASH - 1)) >= ((j - i) & (NT_HASH - 1))) { g_nt->hash[i] = g_nt->hash[j]; i = j; }
    }
    g_nt->hash[i].ino = 0;
    g_nt->hash[i].slot = 0;
}

/* A new anchor: the read end of a pipe whose write end is closed. */
static int anchor_new(uint64_t *ino)
{
    int p[2];
    if (pipe(p) < 0) return (int)LKD_HOST_ERR();
    close(p[1]);
    fcntl(p[0], F_SETFD, FD_CLOEXEC);
    fcntl(p[0], F_SETFL, O_NONBLOCK); /* lkd_ntsync_import reads it */
    struct stat st;
    if (fstat(p[0], &st) < 0 || !st.st_ino) { close(p[0]); return -LX_ENFILE; }
    *ino = st.st_ino;
    return p[0];
}

/* ---- slots -------------------------------------------------------------------------------------- */

/* Frees slot s when its last reference is gone, with table_lock held. */
static void slot_free_locked(uint32_t s, uint32_t gen)
{
    struct nt_obj *o = obj(s);
    obj_lock(o);
    uint32_t dev = 0;
    int gone = o->type != NT_FREE && o->gen == gen && !o->refs;
    if (gone) {
        hash_del(o->ino, s);
        dev = o->dev;
        o->type = NT_FREE;
        o->next_free = g_nt->free_head;
        g_nt->free_head = s;
    }
    obj_unlock(o);
    if (!gone || !dev) return;
    o = obj(dev);
    obj_lock(o);
    gen = o->gen;
    gone = o->type == NT_DEV && o->refs && !--o->refs;
    obj_unlock(o);
    if (gone) slot_free_locked(dev, gen);
}

static void slot_reap(uint32_t s, uint32_t gen)
{
    table_lock();
    slot_free_locked(s, gen);
    table_unlock();
}

/* Drops a reference of the slot that still has this generation. */
static void slot_put_gen(uint32_t s, uint32_t gen)
{
    if (!s || s > NT_OBJS) return;
    struct nt_obj *o = obj(s);
    obj_lock(o);
    int gone = o->type != NT_FREE && o->gen == gen && o->refs && !--o->refs;
    obj_unlock(o);
    if (gone) slot_reap(s, gen);
}

/* The anchor of a new slot is open, and macOS gives a pipe's inode again once the pipe is closed: a slot that
 * still names this inode lost every descriptor with references left (a process that died without releasing its
 * own, a wait still queued on it). A receiver of the new anchor would find that slot, and wait on an object
 * nobody signals. So the inode goes to the new slot alone, and the old one keeps only what its queued waits hold.
 * table_lock held. */
static void slot_retire(uint64_t ino)
{
    uint32_t s = hash_get(ino);
    if (!s) return;
    struct nt_obj *o = obj(s);
    hash_del(ino, s);
    obj_lock(o);
    uint32_t gen = o->gen;
    int gone = 0;
    if (o->type != NT_DEV && o->type != NT_FREE) { /* a device goes with its objects */
        if (o->refs > o->nwait) o->refs = o->nwait;
        gone = !o->refs;
    }
    obj_unlock(o);
    if (gone) slot_free_locked(s, gen);
}

/* table_lock held. The object is live, with one reference, once this returns. */
static uint32_t slot_alloc(uint32_t type, uint64_t ino, uint32_t dev, uint32_t a, uint32_t b, uint32_t c, uint32_t *gen)
{
    slot_retire(ino);
    uint32_t s = g_nt->free_head;
    if (s) g_nt->free_head = obj(s)->next_free;
    else if (g_nt->high < NT_OBJS) s = ++g_nt->high;
    else return 0;
    struct nt_obj *o = obj(s);
    obj_lock(o);
    if (!++o->gen) o->gen = 1;
    o->refs = 1;
    o->dev = dev;
    o->a = a;
    o->b = b;
    o->c = c;
    o->ino = ino;
    o->nwait = 0;
    atomic_store(&o->nall, 0);
    o->any = o->all = (struct nt_list){ 0, 0 };
    *gen = o->gen;
    __atomic_store_n(&o->type, type, __ATOMIC_RELEASE);
    obj_unlock(o);
    hash_put(ino, s);
    return s;
}

/* The live object of slot/gen with the expected type (NT_DEV, an object type, or 0 for any object). */
static struct nt_obj *live(uint32_t s, uint32_t gen, uint32_t type)
{
    if (!s || s > NT_OBJS) return NULL;
    struct nt_obj *o = obj(s);
    uint32_t t = ld(&o->type);
    if (t == NT_FREE || ld(&o->gen) != gen) return NULL;
    if (type ? t != type : t == NT_DEV) return NULL;
    return o;
}

/* ---- signaled state and acquisition (object lock) --------------------------------------------------- */

static int is_signaled(const struct nt_obj *o, uint32_t owner)
{
    uint32_t a;
    switch (ld(&o->type)) {
    case NT_SEM: return ld(&o->a) > 0;
    case NT_MUTEX: a = ld(&o->a); return (!a || a == owner) && ld(&o->b) < UINT32_MAX;
    case NT_EVENT: return ld(&o->b) != 0;
    }
    return 0;
}

static void acquire(struct nt_obj *o, uint32_t owner, int32_t *err)
{
    switch (o->type) {
    case NT_SEM: o->a--; break;
    case NT_MUTEX:
        if (o->c) { *err = -LX_EOWNERDEAD; o->c = 0; }
        o->a = owner;
        o->b++;
        break;
    case NT_EVENT:
        if (!o->a) o->b = 0;
        break;
    }
}

/* ---- waiters ------------------------------------------------------------------------------------ */

/* Waiters to kick once the locks are released; one more than fit is kicked at once. */
#define NT_KICKS 64
struct nt_kicks { int n; struct fx_sleeper *s[NT_KICKS]; };

/* 0 when something came first (the waiter's timeout, another object), else the waiter is handed index. */
static int give(struct nt_waiter *w, uint32_t index, struct nt_kicks *k)
{
    int r = sig_sleeper_give(&w->s, index + 1);
    if (r < 0) return 0;
    if (r > 0) {
        if (k->n < NT_KICKS) k->s[k->n++] = &w->s;
        else sig_sleeper_kick(&w->s);
    }
    return 1;
}

static void kicks_run(struct nt_kicks *k)
{
    for (int i = 0; i < k->n; i++) sig_sleeper_kick(k->s[i]);
}

/* Slots of the waiters. A task takes one at its first wait and keeps it. */
static struct nt_waiter *waiter_of(lkd_task *t)
{
    struct sig_task *st = __atomic_load_n((struct sig_task **)&t->pending.queue, __ATOMIC_ACQUIRE);
    if (!st) st = sig_task_ready(t);
    if (st->nt_waiter) return &g_nt->w[st->nt_waiter - 1];
    uint32_t me = (uint32_t)getpid();
    for (int pass = 0; pass < 2; pass++) {
        uint32_t h = atomic_fetch_add(&g_nt->whint, 1);
        for (uint32_t k = 0; k < NT_WAITERS; k++) {
            uint32_t i = (h + k) % NT_WAITERS, z = atomic_load_explicit(&g_nt->w[i].used, memory_order_relaxed);
            struct nt_waiter *w = &g_nt->w[i];
            /* none free: the slot of a process that died, once no object names it any more */
            if (z && (!pass || z == me || kill((pid_t)z, 0) == 0 || errno != ESRCH)) continue;
            int queued = 0;
            for (uint32_t j = 0; j < NT_ENTS; j++) queued |= ld(&w->e[j].slot) != 0;
            if (queued) continue;
            if (!atomic_compare_exchange_strong(&w->used, &z, me)) continue;
            memset(w->e, 0, sizeof w->e);
            atomic_store(&w->s.word, 0);
            w->s.shared = 1;
            w->s.host_pid = (int32_t)me;
            w->s.tid = t->tid;
            w->s.task = (uint64_t)(uintptr_t)t;
            st->nt_waiter = i + 1;
            return w;
        }
    }
    return NULL;
}

void sig_ntsync_task_exit(struct sig_task *st)
{
    if (!st->nt_waiter || !g_nt) return;
    atomic_store(&g_nt->w[st->nt_waiter - 1].used, 0);
    st->nt_waiter = 0;
}

/* ---- queues (object lock) ----------------------------------------------------------------------- */

static struct nt_waiter *ent_waiter(uint32_t n, uint32_t *pos)
{
    *pos = (n - 1) % NT_ENTS;
    return &g_nt->w[(n - 1) / NT_ENTS];
}

static struct nt_ent *ent(uint32_t n) { return &g_nt->w[(n - 1) / NT_ENTS].e[(n - 1) % NT_ENTS]; }
static uint32_t ent_number(const struct nt_waiter *w, uint32_t pos)
{
    return (uint32_t)(w - g_nt->w) * NT_ENTS + pos + 1;
}

static void ent_queue(struct nt_obj *o, struct nt_list *l, struct nt_waiter *w, uint32_t pos, uint32_t slot)
{
    uint32_t n = ent_number(w, pos);
    struct nt_ent *e = &w->e[pos];
    e->next = 0;
    e->prev = l->tail;
    if (l->tail) ent(l->tail)->next = n;
    else l->head = n;
    l->tail = n;
    __atomic_store_n(&e->slot, slot, __ATOMIC_RELEASE);
    o->nwait++;
    o->refs++;
    if (l == &o->all) atomic_fetch_add(&o->nall, 1);
}

/* Returns whether the object lost its last reference: the caller reaps it once unlocked. */
static int ent_unqueue(struct nt_obj *o, struct nt_list *l, struct nt_ent *e)
{
    if (e->prev) ent(e->prev)->next = e->next;
    else l->head = e->next;
    if (e->next) ent(e->next)->prev = e->prev;
    else l->tail = e->prev;
    __atomic_store_n(&e->slot, 0, __ATOMIC_RELEASE);
    o->nwait--;
    if (l == &o->all) atomic_fetch_sub(&o->nall, 1);
    return o->refs && !--o->refs;
}

/* A waiter about to be handed objects: is its process alive? */
static int waiter_dead(struct nt_waiter *w)
{
    uint32_t pid = atomic_load_explicit(&w->used, memory_order_relaxed);
    return pid != (uint32_t)getpid() && (!pid || (kill((pid_t)pid, 0) < 0 && errno == ESRCH));
}

/* ---- wakes -------------------------------------------------------------------------------------- */

/* try_wake_any_obj: hand o to the WAIT_ANY waiters (and alerts) it satisfies, oldest first. o locked. */
static void wake_any(struct nt_obj *o, struct nt_kicks *k)
{
    for (uint32_t n = o->any.head, next; n; n = next) {
        uint32_t pos;
        struct nt_waiter *w = ent_waiter(n, &pos);
        next = w->e[pos].next;
        if (!is_signaled(o, w->owner)) {
            if (o->type != NT_MUTEX) break; /* a mutex may still be free to its owner */
            continue;
        }
        if (waiter_dead(w)) { o->refs++; (void)ent_unqueue(o, &o->any, &w->e[pos]); o->refs--; continue; }
        if (!give(w, pos == NT_MAX_WAIT ? w->count : pos, k)) continue;
        acquire(o, w->owner, &w->err);
    }
}

/* try_wake_all_obj: o changed; the WAIT_ALL waiters that name it take all their objects at once, if they can.
 * wait_all_lock and o locked. */
static void wake_all(struct nt_obj *o, struct nt_kicks *k)
{
    for (uint32_t n = o->all.head, next; n; n = next) {
        uint32_t pos;
        struct nt_waiter *w = ent_waiter(n, &pos);
        next = w->e[pos].next;
        if (waiter_dead(w)) { o->refs++; (void)ent_unqueue(o, &o->all, &w->e[pos]); o->refs--; continue; }
        struct nt_obj *p[NT_MAX_WAIT];
        uint32_t m = 0;
        int ok = 1;
        for (uint32_t i = 0; ok && i < w->count; i++) {
            uint32_t s = w->e[i].slot;
            if (!s) { ok = 0; break; } /* being queued or unqueued: not while wait_all_lock is held, but for the dead */
            struct nt_obj *q = obj(s);
            if (q != o) { obj_lock(q); p[m++] = q; }
            ok = is_signaled(q, w->owner);
        }
        if (ok && give(w, 0, k))
            for (uint32_t i = 0; i < w->count; i++) acquire(obj(w->e[i].slot), w->owner, &w->err);
        while (m) obj_unlock(p[--m]);
    }
}

/* Locks the object for a change that may satisfy waits: returns whether wait_all_lock was taken too. */
static int change_begin(struct nt_obj *o)
{
    int all = atomic_load(&o->nall) != 0;
    for (;;) {
        if (all) all_lock();
        obj_lock(o);
        if (all || !atomic_load(&o->nall)) return all;
        obj_unlock(o);
        all = 1;
    }
}

static void change_wake(struct nt_obj *o, int all, struct nt_kicks *k)
{
    if (!o->nwait) return;
    if (all) wake_all(o, k);
    wake_any(o, k);
}

static void change_end(struct nt_obj *o, int all, struct nt_kicks *k)
{
    obj_unlock(o);
    if (all) all_unlock();
    kicks_run(k);
}

/* ---- guest descriptors -------------------------------------------------------------------------- */

static lkd_fdobj *file_new(uint32_t slot, uint32_t gen, uint64_t ino, int anchor, int dev)
{
    struct nt_file *f = malloc(sizeof *f);
    if (!f) return NULL;
    f->slot = slot;
    f->gen = gen;
    f->pid = getpid();
    f->anchor = anchor;
    lkd_fdobj *o = lkd_fdobj_new(LKD_FD_DEV, dev ? &g_dev_ops : &g_obj_ops, -1, LX_O_RDWR, f);
    if (!o) { free(f); return NULL; }
    pthread_mutex_lock(&g_files_lock);
    f->prev = NULL;
    f->next = g_files;
    if (g_files) g_files->prev = f;
    g_files = f;
    pthread_mutex_unlock(&g_files_lock);
    o->ino = ino;
    return o;
}

/* Slots and generations behind guest descriptors that are ntsync objects (not devices). */
struct fd_objects { uint32_t *slot, *gen; };
static int peek_object(lkd_fdobj *o, unsigned i, void *arg)
{
    struct fd_objects *f = arg;
    if (o->ops != &g_obj_ops) return -LX_EINVAL;
    const struct nt_file *nf = o->priv;
    f->slot[i] = nf->slot;
    f->gen[i] = nf->gen;
    return 0;
}

static int fd_objects(lkd_task *t, const int *fds, unsigned n, uint32_t *slot, uint32_t *gen)
{
    struct fd_objects f = { slot, gen };
    return lkd_fd_peek(t, fds, n, peek_object, &f) ? -LX_EINVAL : 0;
}

static void nt_release(lkd_fdobj *o)
{
    struct nt_file *f = o->priv;
    if (!f) return;
    /* Out of the list and out of the slot under the list's lock: the process's exit, which another thread may run
     * meanwhile (sig_ntsync_host_exit), then releases the slot there or leaves it to here, never neither. */
    pthread_mutex_lock(&g_files_lock);
    if (f->prev) f->prev->next = f->next;
    else if (g_files == f) g_files = f->next;
    if (f->next) f->next->prev = f->prev;
    if (f->pid == getpid() && nt_map()) slot_put_gen(f->slot, f->gen);
    pthread_mutex_unlock(&g_files_lock);
    close(f->anchor);
    free(f);
    o->priv = NULL;
}

static int nt_describe(lkd_fdobj *o, char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "%s", o->ops == &g_dev_ops ? "/dev/ntsync" : "anon_inode:ntsync");
    return n < 0 ? -LX_EINVAL : ((size_t)n >= cap ? (int)cap : n);
}

static int nt_fstat(lkd_task *t, lkd_fdobj *o, struct lx_stat *out)
{
    (void)t;
    memset(out, 0, sizeof *out);
    out->st_ino = o->ino;
    out->st_nlink = 1;
    out->st_blksize = 4096;
    if (o->ops == &g_dev_ops) {
        out->st_mode = LX_S_IFCHR | 0666;
        out->st_rdev = (10u << 8) | 126u; /* misc major 10 */
    } else {
        out->st_mode = 0600; /* anon inode: no file type bits */
    }
    return 0;
}

/* ---- device ioctls ------------------------------------------------------------------------------ */

static int64_t create(lkd_task *t, uint32_t dev, uint32_t dgen, uint32_t type, uint32_t a, uint32_t b, uint32_t c)
{
    uint64_t ino;
    int anchor = anchor_new(&ino);
    if (anchor < 0) return anchor;
    uint32_t s = 0, gen = 0;
    int64_t ret = 0;
    table_lock();
    struct nt_obj *d = live(dev, dgen, NT_DEV);
    if (!d) ret = -LX_EINVAL;
    else if (!(s = slot_alloc(type, ino, dev, a, b, c, &gen))) ret = -LX_ENOMEM;
    else {
        obj_lock(d);
        d->refs++;
        obj_unlock(d);
    }
    table_unlock();
    if (ret) { close(anchor); return ret; }
    lkd_fdobj *f = file_new(s, gen, ino, anchor, 0);
    if (!f) {
        slot_put_gen(s, gen);
        close(anchor);
        return -LX_ENOMEM;
    }
    int fd = lkd_fd_alloc(t, f, 0, 1); /* O_CLOEXEC, as anon_inode_getfd in ntsync_*_create */
    lkd_fdobj_put(f);
    return fd;
}

/* Object i of a wait if it is signaled: 1 acquired, 0 not, -LX_EINVAL gone. */
static int try_one(uint32_t s, uint32_t gen, uint32_t owner, int32_t *err)
{
    struct nt_obj *o = obj(s);
    if (!is_signaled(o, owner)) return 0; /* seen without the lock: a moment when it was not */
    obj_lock(o);
    int r = 0;
    if (!live(s, gen, 0)) r = -LX_EINVAL;
    else if (is_signaled(o, owner)) {
        acquire(o, owner, err);
        r = 1;
    }
    obj_unlock(o);
    return r;
}

/* The entries a wait queued, off their objects. */
static void unqueue_wait(struct nt_waiter *w, int all)
{
    if (all) all_lock();
    for (uint32_t i = 0; i < NT_ENTS; i++) {
        if (i == w->count && i < NT_MAX_WAIT) i = NT_MAX_WAIT; /* the entries in use: 0 to count - 1, and the alert */
        struct nt_ent *e = &w->e[i];
        uint32_t s = ld(&e->slot);
        if (!s) continue;
        struct nt_obj *o = obj(s);
        obj_lock(o);
        uint32_t gen = o->gen;
        int gone = e->slot ? ent_unqueue(o, all && i < NT_MAX_WAIT ? &o->all : &o->any, e) : 0;
        obj_unlock(o);
        if (!gone) continue;
        if (all) { all_unlock(); slot_reap(s, gen); all_lock(); }
        else slot_reap(s, gen);
    }
    if (all) all_unlock();
}

static int64_t wait_objs(lkd_task *t, uint32_t dev, uint32_t dgen, uint64_t arg, int all)
{
    struct nt_wait_args a;
    if (lkd_user_read(arg, &a, sizeof a) < 0) return -LX_EFAULT;
    if (a.count > NT_MAX_WAIT || a.pad || (a.flags & ~NT_WAIT_REALTIME)) return -LX_EINVAL;
    int fds[NT_ENTS];
    uint32_t s[NT_ENTS], gen[NT_ENTS], n = a.count;
    if (n && lkd_user_read(a.objs, fds, n * sizeof fds[0]) < 0) return -LX_EFAULT;
    if (a.alert) fds[n++] = (int)a.alert;
    if (fd_objects(t, fds, n, s, gen) < 0) return -LX_EINVAL;
    for (uint32_t i = 0; i < n; i++) {
        struct nt_obj *o = live(s[i], gen[i], i == a.count ? NT_EVENT : 0);
        if (!o || ld(&o->dev) != dev) return -LX_EINVAL;
        for (uint32_t j = 0; all && i < a.count && j < i; j++)
            if (s[j] == s[i]) return -LX_EINVAL; /* WAIT_ALL names each object once */
    }
    if (!live(dev, dgen, NT_DEV)) return -LX_EINVAL;

    uint32_t index = 0;
    int32_t err = 0;
    int r = 0;
    if (!all) /* in order, then the alert */
        for (uint32_t i = 0; i < n && !r; i++)
            if ((r = try_one(s[i], gen[i], a.owner, &err)) > 0) index = i;
    if (r < 0) return r;
    int64_t deadline = -1;
    if (!r && a.timeout != UINT64_MAX) {
        int64_t now = lkd_guest_clock_ns((a.flags & NT_WAIT_REALTIME) ? LX_CLOCK_REALTIME : LX_CLOCK_MONOTONIC);
        int64_t left = a.timeout > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)a.timeout - now;
        if (left < 0) left = 0;
        if (!left && !all) return -LX_ETIMEDOUT; /* a poll: nothing to queue */
        deadline = left > INT64_MAX / 2 ? -1 : lkd_host_mono_ns() + left;
    }
    if (!r) {
        struct nt_waiter *w = waiter_of(t);
        if (!w) return -LX_ENOMEM;
        atomic_fetch_and(&w->s.word, 0xffffffff00000000ull);
        w->count = a.count;
        w->owner = a.owner;
        w->err = 0;
        int queued = 0, gone = 0;
        if (all) {
            all_lock();
            for (uint32_t i = 0; i < n; i++) if (i < a.count || s[i] != 0) {
                int dup = 0;
                for (uint32_t j = 0; j < i; j++) dup |= s[j] == s[i]; /* the alert may be one of the objects */
                if (!dup) obj_lock(obj(s[i]));
            }
            int ok = a.count > 0;
            for (uint32_t i = 0; i < n; i++) {
                if (!live(s[i], gen[i], 0)) gone = 1;
                else if (i < a.count && !is_signaled(obj(s[i]), a.owner)) ok = 0;
            }
            if (!gone && ok) {
                for (uint32_t i = 0; i < a.count; i++) acquire(obj(s[i]), a.owner, &err);
                r = 1;
            } else if (!gone && a.alert && is_signaled(obj(s[a.count]), a.owner)) {
                acquire(obj(s[a.count]), a.owner, &err);
                index = a.count;
                r = 1;
            } else if (!gone && !(deadline >= 0 && lkd_host_mono_ns() >= deadline)) {
                for (uint32_t i = 0; i < a.count; i++) ent_queue(obj(s[i]), &obj(s[i])->all, w, i, s[i]);
                if (a.alert) ent_queue(obj(s[a.count]), &obj(s[a.count])->any, w, NT_MAX_WAIT, s[a.count]);
                queued = 1;
            }
            for (uint32_t i = 0; i < n; i++) {
                int dup = 0;
                for (uint32_t j = 0; j < i; j++) dup |= s[j] == s[i];
                if (!dup) obj_unlock(obj(s[i]));
            }
            all_unlock();
            if (gone) return -LX_EINVAL;
            if (!queued && !r) return -LX_ETIMEDOUT;
        } else {
            queued = 1;
            for (uint32_t i = 0; i < n && !gone; i++) {
                uint32_t pos = i < a.count ? i : NT_MAX_WAIT;
                struct nt_obj *o = obj(s[i]);
                obj_lock(o);
                if (!live(s[i], gen[i], 0)) gone = 1;
                else {
                    ent_queue(o, &o->any, w, pos, s[i]);
                    /* this thread's word is not asleep: nothing to kick, but others may be */
                    struct nt_kicks k = { 0 };
                    if (is_signaled(o, w->owner)) wake_any(o, &k);
                    obj_unlock(o);
                    kicks_run(&k);
                    if ((uint32_t)atomic_load(&w->s.word)) break;
                    continue;
                }
                obj_unlock(o);
            }
        }
        if (!r) {
            int sr = gone ? 0 : sig_fx_sleep(t, &w->s, deadline);
            /* From here nothing is acquired for this wait any more, unless it was already. */
            int won = sr != 1 && sig_sleeper_give(&w->s, NT_CLOSED) >= 0;
            if (queued) unqueue_wait(w, all);
            if (won) return gone ? -LX_EINVAL : sr < 0 ? -LX_ERESTARTSYS : -LX_ETIMEDOUT;
            index = (uint32_t)atomic_load(&w->s.word) - 1;
            err = w->err; /* written under a lock unqueue_wait took after the giver released it */
        }
    }
    if (lkd_user_write(arg + offsetof(struct nt_wait_args, index), &index, sizeof index) < 0) return -LX_EFAULT;
    return err;
}

static int64_t dev_op(lkd_task *t, uint32_t dev, uint32_t dgen, uint32_t cmd, uint64_t arg)
{
    uint32_t v[2];
    switch (cmd) {
    case NTSYNC_IOC_CREATE_SEM:
        if (lkd_user_read(arg, v, 8) < 0) return -LX_EFAULT;
        if (v[0] > v[1]) return -LX_EINVAL;
        return create(t, dev, dgen, NT_SEM, v[0], v[1], 0);
    case NTSYNC_IOC_CREATE_MUTEX:
        if (lkd_user_read(arg, v, 8) < 0) return -LX_EFAULT;
        if (!v[0] != !v[1]) return -LX_EINVAL;
        return create(t, dev, dgen, NT_MUTEX, v[0], v[1], 0);
    case NTSYNC_IOC_CREATE_EVENT:
        if (lkd_user_read(arg, v, 8) < 0) return -LX_EFAULT;
        return create(t, dev, dgen, NT_EVENT, !!v[0], !!v[1], 0);
    case NTSYNC_IOC_WAIT_ANY: return wait_objs(t, dev, dgen, arg, 0);
    case NTSYNC_IOC_WAIT_ALL: return wait_objs(t, dev, dgen, arg, 1);
    }
    return -LX_ENOTTY;
}

/* ---- object ioctls ------------------------------------------------------------------------------ */

static int64_t obj_op(uint32_t slot, uint32_t gen, uint32_t cmd, uint64_t arg)
{
    uint32_t type = 0, v[2] = { 0, 0 }, out[2];
    int nout = 0;
    switch (cmd) {
    case NTSYNC_IOC_SEM_RELEASE: case NTSYNC_IOC_SEM_READ: type = NT_SEM; break;
    case NTSYNC_IOC_MUTEX_UNLOCK: case NTSYNC_IOC_MUTEX_KILL: case NTSYNC_IOC_MUTEX_READ: type = NT_MUTEX; break;
    case NTSYNC_IOC_EVENT_SET: case NTSYNC_IOC_EVENT_RESET: case NTSYNC_IOC_EVENT_PULSE:
    case NTSYNC_IOC_EVENT_READ: type = NT_EVENT; break;
    default: return -LX_ENOTTY;
    }
    if (cmd == NTSYNC_IOC_SEM_RELEASE || cmd == NTSYNC_IOC_MUTEX_KILL) {
        if (lkd_user_read(arg, v, 4) < 0) return -LX_EFAULT;
    } else if (cmd == NTSYNC_IOC_MUTEX_UNLOCK) {
        if (lkd_user_read(arg, v, 8) < 0) return -LX_EFAULT;
    }
    if ((cmd == NTSYNC_IOC_MUTEX_UNLOCK || cmd == NTSYNC_IOC_MUTEX_KILL) && !v[0]) return -LX_EINVAL; /* owner 0 */
    if (!live(slot, gen, type)) return -LX_EINVAL;
    struct nt_obj *o = obj(slot);
    struct nt_kicks k = { 0 };
    int64_t ret = 0;
    int all = change_begin(o);
    if (!live(slot, gen, type)) { change_end(o, all, &k); return -LX_EINVAL; }
    switch (cmd) {
    case NTSYNC_IOC_SEM_RELEASE:
        if (v[0] > o->b - o->a) { ret = -LX_EOVERFLOW; break; }
        out[0] = o->a;
        nout = 1;
        o->a += v[0];
        change_wake(o, all, &k);
        break;
    case NTSYNC_IOC_MUTEX_UNLOCK:
        if (o->a != v[0]) { ret = -LX_EPERM; break; }
        out[0] = v[0];
        out[1] = o->b;
        nout = 2;
        if (!--o->b) o->a = 0;
        change_wake(o, all, &k);
        break;
    case NTSYNC_IOC_MUTEX_KILL:
        if (o->a != v[0]) { ret = -LX_EPERM; break; }
        o->c = 1;
        o->a = 0;
        o->b = 0;
        change_wake(o, all, &k);
        break;
    case NTSYNC_IOC_EVENT_SET:
    case NTSYNC_IOC_EVENT_RESET:
    case NTSYNC_IOC_EVENT_PULSE:
        out[0] = o->b;
        nout = 1;
        o->b = cmd != NTSYNC_IOC_EVENT_RESET;
        if (o->b) change_wake(o, all, &k);
        if (cmd == NTSYNC_IOC_EVENT_PULSE) o->b = 0;
        break;
    case NTSYNC_IOC_SEM_READ: out[0] = o->a; out[1] = o->b; nout = 2; break;
    case NTSYNC_IOC_MUTEX_READ:
        out[0] = o->a;
        out[1] = o->b;
        nout = 2;
        if (o->c) ret = -LX_EOWNERDEAD; /* the values are copied out all the same */
        break;
    case NTSYNC_IOC_EVENT_READ: out[0] = o->a; out[1] = o->b; nout = 2; break;
    }
    change_end(o, all, &k);
    if (nout && (ret == 0 || ret == -LX_EOWNERDEAD) && lkd_user_write(arg, out, (size_t)nout * 4) < 0) return -LX_EFAULT;
    return ret;
}

static int64_t dev_ioctl(lkd_task *t, lkd_fdobj *fo, uint32_t cmd, uint64_t arg)
{
    const struct nt_file *f = fo->priv;
    return dev_op(t, f->slot, f->gen, cmd, arg);
}

static int64_t obj_ioctl(lkd_task *t, lkd_fdobj *fo, uint32_t cmd, uint64_t arg)
{
    (void)t;
    const struct nt_file *f = fo->priv;
    return obj_op(f->slot, f->gen, cmd, arg);
}

/* The same without a reference on the descriptor's object, whose counter every thread that waits would change (they
 * share the device's descriptor): *done tells whether fd was an ntsync descriptor. */
struct fd_op { uint32_t slot, gen; int dev; };
static int peek_op(lkd_fdobj *o, unsigned i, void *arg)
{
    struct fd_op *f = arg;
    if (o->ops != &g_obj_ops && o->ops != &g_dev_ops) return -LX_ENOTTY;
    const struct nt_file *nf = o->priv;
    f->slot = nf->slot;
    f->gen = nf->gen;
    f->dev = o->ops == &g_dev_ops;
    return 0;
}

int64_t lkd_ntsync_ioctl(lkd_task *t, int fd, uint32_t cmd, uint64_t arg, int *done)
{
    struct fd_op f;
    *done = 0;
    if (!g_nt || lkd_fd_peek(t, &fd, 1, peek_op, &f) < 0) return 0;
    *done = 1;
    return f.dev ? dev_op(t, f.slot, f.gen, cmd, arg) : obj_op(f.slot, f.gen, cmd, arg);
}

static const lkd_fd_ops g_dev_ops = {
    .name = "ntsync", .ioctl = dev_ioctl, .fstat = nt_fstat, .describe = nt_describe, .release = nt_release,
};
static const lkd_fd_ops g_obj_ops = {
    .name = "ntsync-object", .ioctl = obj_ioctl, .fstat = nt_fstat, .describe = nt_describe, .release = nt_release,
};

/* ---- open, SCM_RIGHTS --------------------------------------------------------------------------- */

int lkd_ntsync_open_device(lkd_task *t, uint32_t lx_flags, lkd_fdobj **out)
{
    (void)t;
    if (!lkd_ntsync_available() || !nt_map()) return -LX_ENODEV;
    uint64_t ino;
    int anchor = anchor_new(&ino);
    if (anchor < 0) return anchor;
    uint32_t gen = 0;
    table_lock();
    uint32_t s = slot_alloc(NT_DEV, ino, 0, 0, 0, 0, &gen);
    table_unlock();
    if (!s) { close(anchor); return -LX_ENOMEM; }
    lkd_fdobj *o = file_new(s, gen, ino, anchor, 1);
    if (!o) {
        slot_put_gen(s, gen);
        close(anchor);
        return -LX_ENOMEM;
    }
    atomic_store(&o->status_flags, (lx_flags & (LX_O_ACCMODE | LX_O_NONBLOCK)) | LX_O_LARGEFILE);
    o->gpath = strdup("/dev/ntsync");
    *out = o;
    return 0;
}

int lkd_ntsync_export(lkd_fdobj *o, int *hfds, int cap)
{
    if (o->ops != &g_dev_ops && o->ops != &g_obj_ops) return 0;
    if (cap < 1) return -LX_ETOOMANYREFS;
    struct nt_file *f = o->priv;
    hfds[0] = fcntl(f->anchor, F_DUPFD_CLOEXEC, 0);
    return hfds[0] < 0 ? (int)LKD_HOST_ERR() : 1;
}

int lkd_ntsync_import(int host_fd, lkd_fdobj **out)
{
    struct stat st;
    if (fstat(host_fd, &st) < 0 || !S_ISFIFO(st.st_mode) || !st.st_ino || !nt_map()) return 0;
    table_lock();
    uint32_t s = hash_get(st.st_ino), gen = 0;
    struct nt_obj *o = s ? obj(s) : NULL;
    int ok = 0, dev = 0;
    if (o) {
        obj_lock(o);
        if ((ok = o->type != NT_FREE && o->ino == st.st_ino)) {
            o->refs++;
            gen = o->gen;
            dev = o->type == NT_DEV;
        }
        obj_unlock(o);
    }
    table_unlock();
    if (!ok) return 0;
    /* Its inode names an object: still check that it is an anchor, with no writer and empty. Its own O_NONBLOCK
     * (anchor_new) lets a read() tell, 0 for the end of file, without the poll() that took 8 us in a game. Any other
     * pipe may block, or lose a byte: only a pipe whose inode an object holds is read. */
    int fl = fcntl(host_fd, F_GETFL);
    char c;
    if (st.st_size || fl < 0 || !(fl & O_NONBLOCK) || read(host_fd, &c, 1) != 0) {
        slot_put_gen(s, gen);
        return 0;
    }
    fcntl(host_fd, F_SETFD, FD_CLOEXEC);
    lkd_fdobj *f = file_new(s, gen, st.st_ino, host_fd, dev);
    if (!f) {
        slot_put_gen(s, gen);
        return 0;
    }
    if (dev) f->gpath = strdup("/dev/ntsync");
    *out = f;
    return 1;
}

/* ---- process life ------------------------------------------------------------------------------- */

/* The last guest process of this host process exits: release the slots its descriptors still hold (the host
 * kernel will close the anchors). Its threads' waiter slots stay: some may still be in a wait, and waiter_of takes
 * back those of a dead process. */
void sig_ntsync_host_exit(void)
{
    if (!g_nt) return;
    pid_t me = getpid();
    pthread_mutex_lock(&g_files_lock);
    for (struct nt_file *f = g_files; f; f = f->next) {
        if (f->pid != me) continue;
        slot_put_gen(f->slot, f->gen);
        f->pid = 0;
    }
    pthread_mutex_unlock(&g_files_lock);
}

/* In a fork child: the list lock may have been held by a thread that does not exist here. */
void sig_ntsync_fork_child(void) { pthread_mutex_init(&g_files_lock, NULL); }
