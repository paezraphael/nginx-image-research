#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <unistd.h>

/*
 * Minimal allocation-order tracer for controlled harness runs.
 * It intentionally uses raw syscalls/static storage rather than stdio or
 * malloc-backed logging so that tracing perturbs the heap as little as
 * practical. This is a diagnostic tool, not a production interposer.
 */

typedef void *(*malloc_fn)(size_t);
typedef void *(*calloc_fn)(size_t, size_t);
typedef void *(*realloc_fn)(void *, size_t);
typedef void (*free_fn)(void *);
typedef int (*posix_memalign_fn)(void **, size_t, size_t);
typedef void *(*aligned_alloc_fn)(size_t, size_t);
typedef void *(*memalign_fn)(size_t, size_t);

static malloc_fn real_malloc;
static calloc_fn real_calloc;
static realloc_fn real_realloc;
static free_fn real_free;
static posix_memalign_fn real_posix_memalign;
static aligned_alloc_fn real_aligned_alloc;
static memalign_fn real_memalign;

static volatile int init_state; /* 0=uninit, 1=initializing, 2=ready */
static int trace_fd = -1;
static volatile int lock_word;
static unsigned char trace_buf[8192];
static size_t trace_len;
static uint64_t event_seq;
static __thread int in_hook;

static unsigned char bootstrap_heap[1024 * 1024] __attribute__((aligned(16)));
static volatile size_t bootstrap_used;

struct trace_event {
    uint8_t op; /* M=malloc C=calloc F=free R=realloc P=posix_memalign A=aligned_alloc E=memalign */
    uint8_t pad[7];
    uint64_t seq;
    uint64_t ptr;
    uint64_t size;
    uint64_t aux;
    uint64_t caller;
    uint32_t tid;
    uint32_t pad2;
} __attribute__((packed));

static void raw_write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    while (len) {
        ssize_t n = (ssize_t)syscall(SYS_write, fd, p, len);
        if (n <= 0)
            return;
        p += n;
        len -= (size_t)n;
    }
}

static void lock_trace(void)
{
    while (!__sync_bool_compare_and_swap(&lock_word, 0, 1))
        sched_yield();
}

static void unlock_trace(void)
{
    __sync_lock_release(&lock_word);
}

static void flush_trace_locked(void)
{
    if (trace_len && trace_fd >= 0)
        raw_write_all(trace_fd, trace_buf, trace_len);
    trace_len = 0;
}

static void log_event(uint8_t op, void *ptr, size_t size, uint64_t aux, void *caller_addr)
{
    struct trace_event ev;
    if (trace_fd < 0 || in_hook)
        return;
    in_hook = 1;
    memset(&ev, 0, sizeof ev);
    ev.op = op;
    ev.ptr = (uint64_t)(uintptr_t)ptr;
    ev.size = (uint64_t)size;
    ev.aux = aux;
    ev.caller = (uint64_t)(uintptr_t)caller_addr;
    ev.tid = (uint32_t)syscall(SYS_gettid);

    lock_trace();
    ev.seq = ++event_seq;
    if (trace_len + sizeof ev > sizeof trace_buf)
        flush_trace_locked();
    memcpy(trace_buf + trace_len, &ev, sizeof ev);
    trace_len += sizeof ev;
    if (trace_len >= sizeof trace_buf - sizeof ev)
        flush_trace_locked();
    unlock_trace();
    in_hook = 0;
}

static void resolve_real(void)
{
    real_malloc = (malloc_fn)dlsym(RTLD_NEXT, "malloc");
    real_calloc = (calloc_fn)dlsym(RTLD_NEXT, "calloc");
    real_realloc = (realloc_fn)dlsym(RTLD_NEXT, "realloc");
    real_free = (free_fn)dlsym(RTLD_NEXT, "free");
    real_posix_memalign = (posix_memalign_fn)dlsym(RTLD_NEXT, "posix_memalign");
    real_aligned_alloc = (aligned_alloc_fn)dlsym(RTLD_NEXT, "aligned_alloc");
    real_memalign = (memalign_fn)dlsym(RTLD_NEXT, "memalign");
}

static void ensure_init(void)
{
    int expected = 0;
    if (__sync_bool_compare_and_swap(&init_state, expected, 1)) {
        resolve_real();
        __atomic_store_n(&init_state, 2, __ATOMIC_RELEASE);
        return;
    }
    while (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2)
        sched_yield();
}

static void *bootstrap_alloc(size_t size)
{
    size_t aligned = (size + 15) & ~(size_t)15;
    size_t old = __sync_fetch_and_add(&bootstrap_used, aligned);
    if (old + aligned > sizeof bootstrap_heap)
        _exit(127);
    return bootstrap_heap + old;
}

static int in_bootstrap(void *ptr)
{
    return (unsigned char *)ptr >= bootstrap_heap
        && (unsigned char *)ptr < bootstrap_heap + sizeof bootstrap_heap;
}

__attribute__((constructor))
static void trace_constructor(void)
{
    const char *path;
    ensure_init();
    path = getenv("MALLOC_TRACE_OUT");
    if (path)
        trace_fd = (int)syscall(SYS_openat, AT_FDCWD, path,
                                O_WRONLY | O_CREAT | O_TRUNC, 0600);
}

__attribute__((destructor))
static void trace_destructor(void)
{
    const char *maps_path;
    int in_fd = -1, out_fd = -1;
    char buf[4096];
    ssize_t n;

    lock_trace();
    flush_trace_locked();
    unlock_trace();

    maps_path = getenv("MALLOC_TRACE_MAPS");
    if (maps_path) {
        in_fd = (int)syscall(SYS_openat, AT_FDCWD, "/proc/self/maps", O_RDONLY);
        out_fd = (int)syscall(SYS_openat, AT_FDCWD, maps_path,
                              O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (in_fd >= 0 && out_fd >= 0) {
            while ((n = (ssize_t)syscall(SYS_read, in_fd, buf, sizeof buf)) > 0)
                raw_write_all(out_fd, buf, (size_t)n);
        }
        if (in_fd >= 0)
            syscall(SYS_close, in_fd);
        if (out_fd >= 0)
            syscall(SYS_close, out_fd);
    }
    if (trace_fd >= 0)
        syscall(SYS_close, trace_fd);
    trace_fd = -1;
}

void *malloc(size_t size)
{
    void *p;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_malloc)
        return bootstrap_alloc(size);
    p = real_malloc(size);
    log_event('M', p, size, 0, __builtin_return_address(0));
    return p;
}

void *calloc(size_t nmemb, size_t size)
{
    void *p;
    size_t total = nmemb * size;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_calloc) {
        p = bootstrap_alloc(total);
        memset(p, 0, total);
        return p;
    }
    p = real_calloc(nmemb, size);
    log_event('C', p, total, (uint64_t)nmemb, __builtin_return_address(0));
    return p;
}

void free(void *ptr)
{
    if (!ptr)
        return;
    log_event('F', ptr, 0, 0, __builtin_return_address(0));
    if (in_bootstrap(ptr))
        return;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) == 2 && real_free)
        real_free(ptr);
}

void *realloc(void *ptr, size_t size)
{
    void *p;
    if (!ptr)
        return malloc(size);
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_realloc)
        return NULL;
    p = real_realloc(ptr, size);
    if (p)
        log_event('R', p, size, (uint64_t)(uintptr_t)ptr, __builtin_return_address(0));
    return p;
}

int posix_memalign(void **memptr, size_t alignment, size_t size)
{
    int rc;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_posix_memalign)
        return 12; /* ENOMEM */
    rc = real_posix_memalign(memptr, alignment, size);
    if (rc == 0)
        log_event('P', *memptr, size, alignment, __builtin_return_address(0));
    return rc;
}

void *aligned_alloc(size_t alignment, size_t size)
{
    void *p;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_aligned_alloc)
        return bootstrap_alloc(size);
    p = real_aligned_alloc(alignment, size);
    log_event('A', p, size, alignment, __builtin_return_address(0));
    return p;
}

void *memalign(size_t alignment, size_t size)
{
    void *p;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_memalign)
        return bootstrap_alloc(size);
    p = real_memalign(alignment, size);
    log_event('E', p, size, alignment, __builtin_return_address(0));
    return p;
}
