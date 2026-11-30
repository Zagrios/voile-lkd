/* fdtable.c: open file description objects and the per-process descriptor table (fd.h).
 *
 * The table grows on demand (doubling) up to RLIMIT_NOFILE of the process (rlim_cur), with a hard
 * ceiling of FS_FD_HARD_MAX like Linux fs.nr_open. Descriptor flags (FD_CLOEXEC) live in the entry and
 * are mirrored on the host fd. Objects are shared by dup and CLONE_FILES; a fork child inherits the host
 * fds and gets its own copy of the objects (fd.h model).
 */
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>

#include "fs_priv.h"
#include "net.h"

struct fdent { lkd_fdobj *_Atomic obj; _Atomic uint8_t cloexec; };
struct fdarr { int cap; struct fdent e[]; };

/* Lookups take no lock (lkd_fd_get): every syscall that names a descriptor does one, and a game's threads make
 * hundreds of thousands of ntsync ioctls a second. A reader announces itself in one of the counters below, its own
 * cache line as a rule, reads the entry, takes its reference, and leaves. Whoever removes an entry's object or replaces
 * the array (with the table's lock held, which orders the writers) waits for the readers that may still see the old
 * one, before it drops the table's reference or frees the array. */
#define FD_READERS 32u
struct fd_reader { _Alignas(128) _Atomic uint32_t in; };

struct lkd_fdtable {
    _Atomic int refs;
    pthread_mutex_t lock;       /* LKD_RANK_FDTAB */
    struct fdarr *_Atomic a;
    uint64_t *used;             /* [lock] one bit per entry of a, as Linux's open_fds */
    int next_fd;                /* [lock] no free descriptor below, as Linux's next_fd */
    struct fd_reader *readers;
    struct lkd_fdtable *next, *prev; /* registry of live tables (fork hooks) */
};

static struct fd_reader *rd_enter(lkd_fdtable *tab)
{
    static _Atomic uint32_t next;
    static _Thread_local uint32_t me;
    if (!me) me = atomic_fetch_add_explicit(&next, 1, memory_order_relaxed) % FD_READERS + 1;
    struct fd_reader *r = &tab->readers[me - 1];
    atomic_fetch_add(&r->in, 1); /* a full barrier: the entry is read after a writer can see the reader */
    return r;
}

static void rd_leave(struct fd_reader *r) { atomic_fetch_sub_explicit(&r->in, 1, memory_order_release); }

/* Every reader that came before what the caller just unpublished (seq_cst) has left. */
static void rd_wait(lkd_fdtable *tab)
{
    atomic_thread_fence(memory_order_seq_cst);
    for (unsigned i = 0; i < FD_READERS; i++)
        for (unsigned n = 0; atomic_load(&tab->readers[i].in); n++) {
            if (n < 1000) __asm__ volatile("isb");
            else sched_yield();
        }
}

static struct fdarr *arr_new(int cap)
{
    struct fdarr *a = calloc(1, sizeof *a + (size_t)cap * sizeof a->e[0]);
    if (a) a->cap = cap;
    return a;
}

/* the table's array, for a writer (lock held) or before the table is published */
static struct fdarr *arr(lkd_fdtable *tab) { return atomic_load_explicit(&tab->a, memory_order_relaxed); }
static void mark_used(lkd_fdtable *tab, int fd) { tab->used[fd / 64] |= 1ull << (fd % 64); }
static void mark_free(lkd_fdtable *tab, int fd)
{
    tab->used[fd / 64] &= ~(1ull << (fd % 64));
    if (fd < tab->next_fd) tab->next_fd = fd;
}

static lkd_fdtable *tab_new(int cap)
{
    lkd_fdtable *tab = calloc(1, sizeof *tab);
    if (!tab) return NULL;
    atomic_init(&tab->refs, 1);
    pthread_mutex_init(&tab->lock, NULL);
    tab->used = calloc((size_t)(cap + 63) / 64, sizeof *tab->used);
    if (posix_memalign((void **)&tab->readers, 128, FD_READERS * sizeof *tab->readers)) tab->readers = NULL;
    atomic_init(&tab->a, arr_new(cap));
    if (!tab->used || !tab->readers || !arr(tab)) {
        pthread_mutex_destroy(&tab->lock);
        free(arr(tab));
        free(tab->readers);
        free(tab->used);
        free(tab);
        return NULL;
    }
    memset(tab->readers, 0, FD_READERS * sizeof *tab->readers);
    return tab;
}

static void tab_free(lkd_fdtable *tab)
{
    pthread_mutex_destroy(&tab->lock);
    free(arr(tab));
    free(tab->readers);
    free(tab->used);
    free(tab);
}

static pthread_mutex_t g_tables_lock = PTHREAD_MUTEX_INITIALIZER;
static struct lkd_fdtable *g_tables;
static _Atomic uint64_t g_obj_ino = 1;

/* ---- Objects ----------------------------------------------------------------------------------- */

lkd_fdobj *lkd_fdobj_new(lkd_fd_kind kind, const lkd_fd_ops *ops, int host_fd, uint32_t status_flags, void *priv)
{
    lkd_fdobj *o = calloc(1, sizeof *o);
    if (!o) return NULL;
    atomic_init(&o->refs, 1);
    o->kind = kind;
    o->ops = ops;
    o->host_fd = host_fd;
    o->notify_fd = -1;
    atomic_init(&o->status_flags, status_flags);
    pthread_mutex_init(&o->lock, NULL);
    o->priv = priv;
    o->ino = atomic_fetch_add(&g_obj_ino, 1);
    return o;
}

lkd_fdobj *lkd_fdobj_ref(lkd_fdobj *o)
{
    atomic_fetch_add(&o->refs, 1);
    return o;
}

void lkd_fdobj_put(lkd_fdobj *o)
{
    if (!o || atomic_fetch_sub(&o->refs, 1) != 1) return;
    lkd_net_object_released(o);
    fs_side_forget(o);
    if (o->ops && o->ops->release) o->ops->release(o);
    if (o->host_fd >= 0) close(o->host_fd);
    if (o->notify_fd >= 0) close(o->notify_fd);
    pthread_mutex_destroy(&o->lock);
    free(o->gpath);
    free(o);
}

/* ---- Table ------------------------------------------------------------------------------------- */

static void reg_add(lkd_fdtable *tab)
{
    pthread_mutex_lock(&g_tables_lock);
    tab->next = g_tables;
    tab->prev = NULL;
    if (g_tables) g_tables->prev = tab;
    g_tables = tab;
    pthread_mutex_unlock(&g_tables_lock);
}

static void reg_del(lkd_fdtable *tab)
{
    pthread_mutex_lock(&g_tables_lock);
    if (tab->prev) tab->prev->next = tab->next; else g_tables = tab->next;
    if (tab->next) tab->next->prev = tab->prev;
    pthread_mutex_unlock(&g_tables_lock);
}

lkd_fdtable *lkd_fdtable_new(void)
{
    lkd_fdtable *tab = tab_new(64);
    if (tab) reg_add(tab);
    return tab;
}

lkd_fdtable *lkd_fdtable_clone(lkd_fdtable *parent, uint64_t clone_flags)
{
    if (!parent) return lkd_fdtable_new();
    if (clone_flags & LX_CLONE_FILES) { atomic_fetch_add(&parent->refs, 1); return parent; }
    pthread_mutex_lock(&parent->lock);
    struct fdarr *pa = arr(parent);
    lkd_fdtable *c = tab_new(pa->cap);
    if (c) {
        for (int i = 0; i < pa->cap; i++) {
            lkd_fdobj *o = atomic_load_explicit(&pa->e[i].obj, memory_order_relaxed);
            if (!o) continue;
            atomic_init(&arr(c)->e[i].obj, lkd_fdobj_ref(o));
            atomic_init(&arr(c)->e[i].cloexec, atomic_load(&pa->e[i].cloexec));
            mark_used(c, i);
        }
        c->next_fd = parent->next_fd;
    }
    pthread_mutex_unlock(&parent->lock);
    if (c) reg_add(c);
    return c;
}

void lkd_fdtable_put(lkd_fdtable *tab)
{
    if (!tab || atomic_fetch_sub(&tab->refs, 1) != 1) return;
    reg_del(tab);
    for (int i = 0; i < arr(tab)->cap; i++) lkd_fdobj_put(atomic_load(&arr(tab)->e[i].obj));
    tab_free(tab);
}

/* RLIMIT_NOFILE soft limit of the process, capped at FS_FD_HARD_MAX. */
int fs_fd_limit(lkd_task *t)
{
    uint64_t cur = FS_FD_HARD_MAX;
    if (t && t->proc) {
        pthread_mutex_lock(&t->proc->lock);
        cur = t->proc->rlimits[LX_RLIMIT_NOFILE].rlim_cur;
        pthread_mutex_unlock(&t->proc->lock);
    }
    return cur > FS_FD_HARD_MAX ? FS_FD_HARD_MAX : (int)cur;
}

static int grow(lkd_fdtable *tab, int need)
{
    struct fdarr *a = arr(tab);
    if (need < a->cap) return 0;
    if (need >= FS_FD_HARD_MAX) return -LX_EMFILE;
    int ncap = a->cap;
    while (ncap <= need) ncap *= 2;
    if (ncap > FS_FD_HARD_MAX) ncap = FS_FD_HARD_MAX;
    size_t words = (size_t)(a->cap + 63) / 64, nwords = (size_t)(ncap + 63) / 64;
    uint64_t *u = realloc(tab->used, nwords * sizeof *u);
    if (!u) return -LX_ENOMEM;
    memset(u + words, 0, (nwords - words) * sizeof *u);
    tab->used = u;
    struct fdarr *n = arr_new(ncap);
    if (!n) return -LX_ENOMEM;
    for (int i = 0; i < a->cap; i++) {
        atomic_init(&n->e[i].obj, atomic_load_explicit(&a->e[i].obj, memory_order_relaxed));
        atomic_init(&n->e[i].cloexec, atomic_load_explicit(&a->e[i].cloexec, memory_order_relaxed));
    }
    atomic_store(&tab->a, n);
    rd_wait(tab);
    free(a);
    return 0;
}

/* The lowest free descriptor >= min (which may be past the array), as find_next_fd. */
static int find_free(lkd_fdtable *tab, int min)
{
    int cap = arr(tab)->cap, fd = min > tab->next_fd ? min : tab->next_fd;
    while (fd < cap) {
        uint64_t w = ~tab->used[fd / 64] >> (fd % 64);
        if (w) {
            fd += __builtin_ctzll(w);
            break;
        }
        fd = (fd / 64 + 1) * 64;
    }
    return fd < cap ? fd : (min > cap ? min : cap);
}

static void mirror_cloexec(lkd_fdobj *o, int cloexec)
{
    if (o->host_fd >= 0) fcntl(o->host_fd, F_SETFD, cloexec ? FD_CLOEXEC : 0);
}

/* Linux alloc_fd (fs/file.c): lowest free >= min_fd below the limit, else EMFILE. */
int lkd_fd_alloc(lkd_task *t, lkd_fdobj *o, int min_fd, int cloexec)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    if (!tab || !o) return -LX_EBADF;
    if (min_fd < 0) return -LX_EINVAL;
    int limit = fs_fd_limit(t);
    if (min_fd >= limit) return -LX_EMFILE;
    pthread_mutex_lock(&tab->lock);
    int fd = find_free(tab, min_fd);
    if (fd >= limit) { pthread_mutex_unlock(&tab->lock); return -LX_EMFILE; }
    int rc = grow(tab, fd);
    if (rc < 0) { pthread_mutex_unlock(&tab->lock); return rc; }
    struct fdent *e = &arr(tab)->e[fd];
    atomic_store(&e->cloexec, cloexec ? 1 : 0);
    atomic_store(&e->obj, lkd_fdobj_ref(o));
    mark_used(tab, fd);
    if (min_fd <= tab->next_fd) tab->next_fd = fd + 1;
    pthread_mutex_unlock(&tab->lock);
    mirror_cloexec(o, cloexec);
    return fd;
}

/* dup2 target: fd must be below RLIMIT_NOFILE (-EBADF otherwise, fs/file.c do_dup2 / ksys_dup3). */
int lkd_fd_install_at(lkd_task *t, int fd, lkd_fdobj *o, int cloexec)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    if (!tab || fd < 0 || fd >= fs_fd_limit(t)) return -LX_EBADF;
    pthread_mutex_lock(&tab->lock);
    int rc = grow(tab, fd);
    if (rc < 0) { pthread_mutex_unlock(&tab->lock); return rc; }
    struct fdent *e = &arr(tab)->e[fd];
    lkd_fdobj *old = atomic_load(&e->obj);
    atomic_store(&e->cloexec, cloexec ? 1 : 0);
    atomic_store(&e->obj, lkd_fdobj_ref(o));
    mark_used(tab, fd);
    if (old) rd_wait(tab);
    pthread_mutex_unlock(&tab->lock);
    mirror_cloexec(o, cloexec);
    lkd_fdobj_put(old);
    return fd;
}

lkd_fdobj *lkd_fd_get(lkd_task *t, int fd, int *cloexec_out)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    lkd_fdobj *o = NULL;
    if (!tab || fd < 0) return NULL;
    struct fd_reader *r = rd_enter(tab);
    struct fdarr *a = atomic_load(&tab->a);
    if (fd < a->cap && (o = atomic_load(&a->e[fd].obj))) {
        lkd_fdobj_ref(o);
        if (cloexec_out) *cloexec_out = atomic_load(&a->e[fd].cloexec);
    }
    rd_leave(r);
    return o;
}

/* Calls fn on the object behind each of n descriptors, without a reference: fn only reads the object, and neither
 * blocks nor takes a lock. Stops at the first fn that returns nonzero, and returns it; -LX_EBADF for a closed one. */
int lkd_fd_peek(lkd_task *t, const int *fds, unsigned n, int (*fn)(lkd_fdobj *o, unsigned i, void *arg), void *arg)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    if (!tab) return -LX_EBADF;
    struct fd_reader *r = rd_enter(tab);
    struct fdarr *a = atomic_load(&tab->a);
    int rc = 0;
    for (unsigned i = 0; i < n && !rc; i++) {
        lkd_fdobj *o = fds[i] >= 0 && fds[i] < a->cap ? atomic_load(&a->e[fds[i]].obj) : NULL;
        rc = o ? fn(o, i, arg) : -LX_EBADF;
    }
    rd_leave(r);
    return rc;
}

int fs_fd_get_cloexec(lkd_task *t, int fd)
{
    int c = 0;
    lkd_fdobj *o = lkd_fd_get(t, fd, &c);
    if (!o) return -LX_EBADF;
    lkd_fdobj_put(o);
    return c;
}

int lkd_fd_close(lkd_task *t, int fd)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    if (!tab || fd < 0) return -LX_EBADF;
    pthread_mutex_lock(&tab->lock);
    struct fdent *e = fd < arr(tab)->cap ? &arr(tab)->e[fd] : NULL;
    lkd_fdobj *o = e ? atomic_load(&e->obj) : NULL;
    if (o) {
        atomic_store(&e->obj, NULL);
        atomic_store(&e->cloexec, 0);
        mark_free(tab, fd);
        rd_wait(tab);
    }
    pthread_mutex_unlock(&tab->lock);
    if (!o) return -LX_EBADF;
    lkd_fdobj_put(o);
    return 0;
}

int lkd_fd_dup(lkd_task *t, int oldfd, int newfd, int min_fd, int cloexec)
{
    lkd_fdobj *o = lkd_fd_get(t, oldfd, NULL);
    if (!o) return -LX_EBADF;
    int r = newfd >= 0 ? lkd_fd_install_at(t, newfd, o, cloexec) : lkd_fd_alloc(t, o, min_fd, cloexec);
    lkd_fdobj_put(o);
    return r;
}

int lkd_fd_set_cloexec(lkd_task *t, int fd, int cloexec)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    int r = -LX_EBADF;
    lkd_fdobj *o = NULL;
    if (!tab || fd < 0) return r;
    pthread_mutex_lock(&tab->lock);
    if (fd < arr(tab)->cap && (o = atomic_load(&arr(tab)->e[fd].obj))) {
        atomic_store(&arr(tab)->e[fd].cloexec, cloexec ? 1 : 0);
        lkd_fdobj_ref(o);
        r = 0;
    }
    pthread_mutex_unlock(&tab->lock);
    if (o) { mirror_cloexec(o, cloexec); lkd_fdobj_put(o); }
    return r;
}

void lkd_fd_close_on_exec(lkd_task *t)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    if (!tab) return;
    (void)fs_fdtable_close_range(t, 0, ~0u, 0 /* close */ | 2 /* only cloexec */);
}

/* close_range(2) core: close (or mark CLOEXEC when cloexec_only == 1) every fd in [first, last].
 * Mode 2: close only descriptors that have FD_CLOEXEC (exec). */
int fs_fdtable_close_range(lkd_task *t, unsigned first, unsigned last, int mode)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    if (!tab) return -LX_EBADF;
    for (;;) {
        lkd_fdobj *batch[64];
        int nb = 0;
        pthread_mutex_lock(&tab->lock);
        struct fdarr *a = arr(tab);
        unsigned end = last < (unsigned)a->cap ? last : (unsigned)a->cap - 1;
        unsigned i = first;
        for (; i <= end && (int)i < a->cap && nb < 64; i++) {
            lkd_fdobj *o = atomic_load(&a->e[i].obj);
            if (!o) continue;
            if (mode == 1) { atomic_store(&a->e[i].cloexec, 1); mirror_cloexec(o, 1); continue; }
            if (mode == 2 && !atomic_load(&a->e[i].cloexec)) continue;
            batch[nb++] = o;
            atomic_store(&a->e[i].obj, NULL);
            atomic_store(&a->e[i].cloexec, 0);
            mark_free(tab, (int)i);
        }
        if (nb) rd_wait(tab);
        pthread_mutex_unlock(&tab->lock);
        for (int k = 0; k < nb; k++) lkd_fdobj_put(batch[k]);
        if (nb < 64 || i > end) break;
        first = i;
    }
    return 0;
}

int lkd_fd_count(lkd_task *t)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    int n = 0;
    if (!tab) return 0;
    pthread_mutex_lock(&tab->lock);
    for (int i = 0; i < arr(tab)->cap; i++) n += atomic_load(&arr(tab)->e[i].obj) != NULL;
    pthread_mutex_unlock(&tab->lock);
    return n;
}

int lkd_fd_list(lkd_task *t, int *fds, int max)
{
    lkd_fdtable *tab = t ? t->fdt : NULL;
    int n = 0;
    if (!tab) return 0;
    pthread_mutex_lock(&tab->lock);
    for (int i = 0; i < arr(tab)->cap && n < max; i++) if (atomic_load(&arr(tab)->e[i].obj)) fds[n++] = i;
    pthread_mutex_unlock(&tab->lock);
    return n;
}

/* ---- Fork -------------------------------------------------------------------------------------- */

void fs_fdtables_fork_prepare(void)
{
    pthread_mutex_lock(&g_tables_lock);
    for (lkd_fdtable *tab = g_tables; tab; tab = tab->next) pthread_mutex_lock(&tab->lock);
}

void fs_fdtables_fork_parent(void)
{
    for (lkd_fdtable *tab = g_tables; tab; tab = tab->next) pthread_mutex_unlock(&tab->lock);
    pthread_mutex_unlock(&g_tables_lock);
}

/* Child: only the forking thread exists. Re-initialize every table lock and the lock of every object
 * reachable from a table (a lock held by a thread that no longer exists would stay held forever). */
void fs_fdtables_fork_child(void)
{
    lkd_fork_reinit_mutex(&g_tables_lock, 0);
    for (lkd_fdtable *tab = g_tables; tab; tab = tab->next) {
        lkd_fork_reinit_mutex(&tab->lock, 0);
        memset(tab->readers, 0, FD_READERS * sizeof *tab->readers); /* the readers of other threads are not here */
        for (int i = 0; i < arr(tab)->cap; i++) {
            lkd_fdobj *o = atomic_load(&arr(tab)->e[i].obj);
            if (o) lkd_fork_reinit_mutex(&o->lock, 0);
        }
    }
}
