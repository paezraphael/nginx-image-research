#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Diagnostic interposer for controlled harness runs. It can selectively
 * overallocate exact allocation-size signatures so they stop being eligible
 * for the small tcache range. This is used to distinguish same-sized libgd
 * palette rows from same-sized transient libimagequant allocations.
 */

typedef void *(*malloc_fn)(size_t);
typedef void *(*calloc_fn)(size_t, size_t);
typedef void (*free_fn)(void *);

static malloc_fn real_malloc;
static calloc_fn real_calloc;
static free_fn real_free;
static volatile int init_state;
static unsigned char bootstrap_heap[256 * 1024] __attribute__((aligned(16)));
static volatile size_t bootstrap_used;

#define MAX_SHIFT_SIZES 16

static size_t shift_malloc_exact[MAX_SHIFT_SIZES];
static size_t shift_malloc_count;
static size_t shift_calloc1_exact[MAX_SHIFT_SIZES];
static size_t shift_calloc1_count;
static size_t shift_calloc_total_exact[MAX_SHIFT_SIZES];
static size_t shift_calloc_total_count;
static size_t shift_add = 2048;

static void resolve_real(void)
{
    real_malloc = (malloc_fn)dlsym(RTLD_NEXT, "malloc");
    real_calloc = (calloc_fn)dlsym(RTLD_NEXT, "calloc");
    real_free = (free_fn)dlsym(RTLD_NEXT, "free");
}

static void parse_size_list(const char *env, size_t *values, size_t *count)
{
    while (env && *env && *count < MAX_SHIFT_SIZES) {
        char *end;
        unsigned long value = strtoul(env, &end, 10);
        if (end == env)
            break;
        values[(*count)++] = (size_t)value;
        if (*end != ',')
            break;
        env = end + 1;
    }
}

static int size_list_contains(const size_t *values, size_t count, size_t size)
{
    for (size_t i = 0; i < count; i++) {
        if (values[i] == size)
            return 1;
    }
    return 0;
}

static void ensure_init(void)
{
    if (__sync_bool_compare_and_swap(&init_state, 0, 1)) {
        const char *env;
        resolve_real();
        parse_size_list(getenv("MALLOC_SHIFT_MALLOC_EXACT"),
                        shift_malloc_exact, &shift_malloc_count);
        parse_size_list(getenv("MALLOC_SHIFT_CALLOC1_EXACT"),
                        shift_calloc1_exact, &shift_calloc1_count);
        parse_size_list(getenv("MALLOC_SHIFT_CALLOC_TOTAL_EXACT"),
                        shift_calloc_total_exact, &shift_calloc_total_count);
        env = getenv("MALLOC_SHIFT_ADD");
        if (env)
            shift_add = (size_t)strtoul(env, NULL, 10);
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
    memset(bootstrap_heap + old, 0, aligned);
    return bootstrap_heap + old;
}

static int in_bootstrap(void *ptr)
{
    return (unsigned char *)ptr >= bootstrap_heap
        && (unsigned char *)ptr < bootstrap_heap + sizeof bootstrap_heap;
}

__attribute__((constructor))
static void shift_constructor(void)
{
    ensure_init();
}

void *malloc(size_t size)
{
    size_t adjusted = size;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_malloc)
        return bootstrap_alloc(size);
    if (size_list_contains(shift_malloc_exact, shift_malloc_count, size))
        adjusted = size + shift_add;
    return real_malloc(adjusted);
}

void *calloc(size_t nmemb, size_t size)
{
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) != 2 || !real_calloc)
        return bootstrap_alloc(nmemb * size);
    if (nmemb == 1 && size_list_contains(shift_calloc1_exact, shift_calloc1_count, size))
        return real_calloc(nmemb, size + shift_add);
    if (size && nmemb <= SIZE_MAX / size
        && size_list_contains(shift_calloc_total_exact, shift_calloc_total_count, nmemb * size))
        return real_calloc(1, nmemb * size + shift_add);
    return real_calloc(nmemb, size);
}

void free(void *ptr)
{
    if (!ptr)
        return;
    if (in_bootstrap(ptr))
        return;
    if (__atomic_load_n(&init_state, __ATOMIC_ACQUIRE) == 2 && real_free) {
        real_free(ptr);
        return;
    }
}
