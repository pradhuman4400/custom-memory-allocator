/*
 * LD_PRELOAD Interposition Layer for POSIX/Linux
 * Exports standard C/glibc allocation symbols backed by myalloc.
 */
#ifndef _WIN32

#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include "myalloc.h"
#include "os_platform.h"

#define EXPORT __attribute__((visibility("default")))

EXPORT void *malloc(size_t size) {
    return my_malloc(size);
}

EXPORT void free(void *ptr) {
    my_free(ptr);
}

EXPORT void cfree(void *ptr) {
    my_free(ptr);
}

EXPORT void *calloc(size_t nmemb, size_t size) {
    return my_calloc(nmemb, size);
}

EXPORT void *realloc(void *ptr, size_t size) {
    return my_realloc(ptr, size);
}

EXPORT void *reallocarray(void *ptr, size_t nmemb, size_t size) {
    return my_reallocarray(ptr, nmemb, size);
}

EXPORT int posix_memalign(void **memptr, size_t alignment, size_t size) {
    return my_posix_memalign(memptr, alignment, size);
}

EXPORT void *aligned_alloc(size_t alignment, size_t size) {
    return my_aligned_alloc(alignment, size);
}

EXPORT void *memalign(size_t alignment, size_t size) {
    return my_aligned_alloc(alignment, size);
}

EXPORT void *valloc(size_t size) {
    return my_aligned_alloc(os_page_size(), size);
}

EXPORT void *pvalloc(size_t size) {
    size_t ps = os_page_size();
    if (size > SIZE_MAX - ps) {
        errno = ENOMEM;
        return NULL;
    }
    size_t rounded = (size == 0) ? ps : ((size + ps - 1ULL) & ~(ps - 1ULL));
    return my_aligned_alloc(ps, rounded);
}

EXPORT size_t malloc_usable_size(void *ptr) {
    return my_malloc_usable_size(ptr);
}

EXPORT int malloc_trim(size_t pad) {
    (void)pad;
    my_alloc_flush_tcache();
    return 1;
}

__attribute__((destructor))
static void myalloc_on_exit(void) {
    const char *env = os_getenv("MYALLOC_STATS");
    if (env && env[0] == '1') {
        my_alloc_print_stats();
    }
}

#endif /* !_WIN32 */
