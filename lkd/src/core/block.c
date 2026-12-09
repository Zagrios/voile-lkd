/* block.c: interruptible blocking helpers and the host clock. Owner: core.
 *
 * Every task owns a nonblocking wake pipe. A blocking wait polls the fd it waits for together with the
 * read end of that pipe, so a signal queued before or during the wait ends it without relying on a host
 * signal arriving at the right instant. See lkd_internal.h.
 */
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/event.h>
#include <sys/select.h>
#include <time.h>
#include <unistd.h>

#include "lkd_internal.h"
#include "sig.h"
#include "task.h"

int64_t lkd_host_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* ---- readiness now, without waiting ------------------------------------------------------------- */

/* macOS 27.2.1 on an M5 Pro, MEASURED with return values checked: poll() with a zero timeout takes 6 to 10 us when
 * nothing is ready, kevent() 12 us, select() 0.18 us; all three 0.2 to 0.35 us when something is. So select() answers
 * first, and poll() only says what. -1 when select cannot tell (a bad descriptor, a huge one, out-of-band data that
 * makes a descriptor neither readable nor writable): ask poll(). */
#define SEL_MAX 65536
static int select_any(const struct pollfd *fds, unsigned n)
{
    int max = -1;
    for (unsigned i = 0; i < n; i++) if (fds[i].fd > max) max = fds[i].fd;
    if (max < 0) return 0;
    if (max >= SEL_MAX) return -1;
    uint32_t r[SEL_MAX / 32], w[SEL_MAX / 32];
    size_t bytes = ((size_t)max / 32 + 1) * 4;
    memset(r, 0, bytes);
    memset(w, 0, bytes);
    int any_w = 0;
    for (unsigned i = 0; i < n; i++) {
        int fd = fds[i].fd;
        if (fd < 0) continue;
        if (fds[i].events & (POLLPRI | POLLRDBAND)) return -1;
        /* whatever is asked: a hang-up or an error, which poll always reports, makes the descriptor readable or
         * writable, and a descriptor polled for nothing else then goes through poll() more often than it needs */
        if (fds[i].events & (POLLOUT | POLLWRNORM | POLLWRBAND)) { w[fd / 32] |= 1u << (fd % 32); any_w = 1; }
        r[fd / 32] |= 1u << (fd % 32);
    }
    struct timeval zero = { 0, 0 };
    return select(max + 1, (fd_set *)(void *)r, any_w ? (fd_set *)(void *)w : NULL, NULL, &zero);
}

int lkd_poll0(struct pollfd *fds, unsigned n)
{
    if (!select_any(fds, n)) {
        for (unsigned i = 0; i < n; i++) fds[i].revents = 0;
        return 0;
    }
    return poll(fds, n, 0);
}

int lkd_kevent0(int kq, struct kevent *out, int n)
{
    struct pollfd p = { .fd = kq, .events = POLLIN, .revents = 0 };
    if (!select_any(&p, 1)) return 0;
    struct timespec zero = { 0, 0 };
    return kevent(kq, NULL, 0, out, n, &zero);
}

void lkd_task_wake(lkd_task *t)
{
    if (!t || t->wake_wr < 0) return;
    char b = 1;
    ssize_t r;
    do { r = write(t->wake_wr, &b, 1); } while (r < 0 && errno == EINTR);
    /* EAGAIN: the pipe is full of wake bytes already, the waiter will see one. */
    lkd_sig_wake_hook(t);
}

static void drain_wake(lkd_task *t)
{
    char buf[64];
    while (read(t->wake_rd, buf, sizeof buf) > 0) { }
}

static int timeout_ms(int64_t deadline_ns)
{
    if (deadline_ns < 0) return -1;
    int64_t left = deadline_ns - lkd_host_mono_ns();
    if (left <= 0) return 0;
    int64_t ms = (left + 999999) / 1000000;
    return ms > 0x7fffffff ? 0x7fffffff : (int)ms;
}

static int block_poll(lkd_task *t, struct pollfd *fds, unsigned nfds, int64_t deadline_ns);

/* LKD_TF_IN_BLOCK while the task sleeps (request task-1 point 4): the registry and /proc show 'S' for a
 * task blocked in read, poll, accept... Nested waits keep the outer flag. */
int lkd_block_poll(lkd_task *t, struct pollfd *fds, unsigned nfds, int64_t deadline_ns)
{
    uint32_t prev = atomic_fetch_or(&t->flags, LKD_TF_IN_BLOCK);
    int r = block_poll(t, fds, nfds, deadline_ns);
    if (!(prev & LKD_TF_IN_BLOCK)) atomic_fetch_and(&t->flags, ~LKD_TF_IN_BLOCK);
    return r;
}

static int block_poll(lkd_task *t, struct pollfd *fds, unsigned nfds, int64_t deadline_ns)
{
    if (nfds > 1024) return -LX_EINVAL;
    struct pollfd local[1025];
    for (;;) {
        if (lkd_sig_interrupted(t)) return -LX_ERESTARTSYS;
        if (nfds) memcpy(local, fds, nfds * sizeof *fds);
        local[nfds].fd = t->wake_rd;
        local[nfds].events = POLLIN;
        local[nfds].revents = 0;
        int ms = timeout_ms(deadline_ns);
        int r = ms == 0 ? lkd_poll0(local, nfds + 1) : poll(local, nfds + 1, ms);
        if (r < 0) {
            if (errno == EINTR) continue; /* host signal (kick): re-check the interruption predicate */
            return LKD_HOST_ERR();
        }
        if (local[nfds].revents & POLLIN) {
            drain_wake(t);
            if (lkd_sig_interrupted(t)) return -LX_ERESTARTSYS;
            r -= 1;
        }
        if (r > 0) {
            int ready = 0;
            for (unsigned i = 0; i < nfds; i++) {
                fds[i].revents = local[i].revents;
                if (local[i].revents) ready++;
            }
            if (ready) return ready;
        }
        if (r == 0 && deadline_ns >= 0 && lkd_host_mono_ns() >= deadline_ns) return 0;
    }
}

int lkd_block_wait_fd(lkd_task *t, int host_fd, short events, int64_t deadline_ns)
{
    struct pollfd p = { .fd = host_fd, .events = events, .revents = 0 };
    int r = lkd_block_poll(t, &p, 1, deadline_ns);
    return r > 0 ? p.revents : r;
}

int lkd_block_sleep(lkd_task *t, int64_t deadline_ns)
{
    int r = lkd_block_poll(t, NULL, 0, deadline_ns);
    return r < 0 ? r : 0;
}

static int wait_wake(lkd_task *t, int64_t deadline_ns);

int lkd_block_wait_wake(lkd_task *t, int64_t deadline_ns)
{
    uint32_t prev = atomic_fetch_or(&t->flags, LKD_TF_IN_BLOCK);
    int r = wait_wake(t, deadline_ns);
    if (!(prev & LKD_TF_IN_BLOCK)) atomic_fetch_and(&t->flags, ~LKD_TF_IN_BLOCK);
    return r;
}

static int wait_wake(lkd_task *t, int64_t deadline_ns)
{
    for (;;) {
        if (lkd_sig_interrupted(t)) return -LX_ERESTARTSYS;
        /* poll the wake pipe alone: lkd_block_wait_fd(t, t->wake_rd) would list it twice, and macOS
         * reports only one of the two entries (MESURE, ptrace-2) */
        struct pollfd p = { .fd = t->wake_rd, .events = POLLIN, .revents = 0 };
        int r = poll(&p, 1, timeout_ms(deadline_ns));
        if (r < 0) {
            if (errno == EINTR) continue;
            return LKD_HOST_ERR();
        }
        if (r > 0 && (p.revents & POLLIN)) {
            drain_wake(t);
            return lkd_sig_interrupted(t) ? -LX_ERESTARTSYS : 1;
        }
        if (deadline_ns >= 0 && lkd_host_mono_ns() >= deadline_ns) return 0;
    }
}
