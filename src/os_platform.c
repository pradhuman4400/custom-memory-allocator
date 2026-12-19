#ifndef _WIN32
  #define _GNU_SOURCE
  #include <sys/mman.h>
  #include <unistd.h>
  #include <sched.h>
  #include <stdlib.h>
#else
  #include <stdlib.h>
#endif

#include "os_platform.h"

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
  #if defined(_MSC_VER)
    #include <intrin.h>
    #define CPU_PAUSE() _mm_pause()
  #else
    #define CPU_PAUSE() __asm__ volatile("pause" ::: "memory")
  #endif
#elif defined(__aarch64__) || defined(_M_ARM64)
  #define CPU_PAUSE() __asm__ volatile("yield" ::: "memory")
#else
  #define CPU_PAUSE() ((void)0)
#endif

void os_lock_init(OsLock *lock) {
    atomic_flag_clear_explicit(&lock->flag, memory_order_relaxed);
}

void os_lock_acquire(OsLock *lock) {
    unsigned spins = 0;
    while (atomic_flag_test_and_set_explicit(&lock->flag, memory_order_acquire)) {
        if (++spins < 64) {
            CPU_PAUSE();
        } else {
            spins = 0;
#ifdef _WIN32
            SwitchToThread();
#else
            sched_yield();
#endif
        }
    }
}

bool os_lock_try_acquire(OsLock *lock) {
    return !atomic_flag_test_and_set_explicit(&lock->flag, memory_order_acquire);
}

void os_lock_release(OsLock *lock) {
    atomic_flag_clear_explicit(&lock->flag, memory_order_release);
}

size_t os_page_size(void) {
    static _Atomic size_t cached_page_size = 0;
    size_t sz = atomic_load_explicit(&cached_page_size, memory_order_relaxed);
    if (sz != 0) {
        return sz;
    }
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    sz = (size_t)si.dwPageSize;
#else
    long ps = sysconf(_SC_PAGESIZE);
    sz = (ps > 0) ? (size_t)ps : 4096U;
#endif
    atomic_store_explicit(&cached_page_size, sz, memory_order_relaxed);
    return sz;
}

#ifndef _WIN32
static void *os_mmap_anon(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}

#ifdef MYALLOC_USE_SBRK
static OsLock g_sbrk_lock = OS_LOCK_INIT;
#endif
#endif /* !_WIN32 */

void *os_vm_alloc_chunk(size_t size, bool *out_is_sbrk) {
    if (out_is_sbrk) {
        *out_is_sbrk = false;
    }
#ifdef _WIN32
    return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
  #ifdef MYALLOC_USE_SBRK
    os_lock_acquire(&g_sbrk_lock);
    void *cur = sbrk(0);
    if (cur != (void *)-1) {
        uintptr_t addr = (uintptr_t)cur;
        uintptr_t aligned = (addr + 15ULL) & ~15ULL;
        size_t pad = (size_t)(aligned - addr);
        void *res = sbrk((intptr_t)(pad + size));
        if (res != (void *)-1) {
            os_lock_release(&g_sbrk_lock);
            if (out_is_sbrk) {
                *out_is_sbrk = true;
            }
            return (void *)aligned;
        }
    }
    os_lock_release(&g_sbrk_lock);
  #endif
    return os_mmap_anon(size);
#endif
}

void os_vm_free_chunk(void *ptr, size_t size, bool is_sbrk) {
    if (!ptr) return;
#ifdef _WIN32
    (void)size;
    (void)is_sbrk;
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    if (is_sbrk) {
        /* sbrk memory grows linearly and cannot be selectively unmapped mid-heap */
        (void)size;
        return;
    }
    munmap(ptr, size);
#endif
}

void *os_vm_alloc_direct(size_t size) {
#ifdef _WIN32
    return VirtualAlloc(NULL, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    return os_mmap_anon(size);
#endif
}

void os_vm_free_direct(void *ptr, size_t size) {
    if (!ptr) return;
#ifdef _WIN32
    (void)size;
    VirtualFree(ptr, 0, MEM_RELEASE);
#else
    munmap(ptr, size);
#endif
}

/* ---------------- TLS / FLS Thread-Exit Destructor ---------------- */

#ifdef _WIN32
static DWORD g_fls_index = FLS_OUT_OF_INDEXES;
static OsTlsDestructor g_fls_dtor = NULL;

static VOID WINAPI win_fls_trampoline(PVOID lpFlsData) {
    if (lpFlsData && g_fls_dtor) {
        g_fls_dtor(lpFlsData);
    }
}

void os_tls_init_key(OsTlsDestructor dtor) {
    g_fls_dtor = dtor;
    g_fls_index = FlsAlloc(win_fls_trampoline);
}

void os_tls_set_value(void *val) {
    if (g_fls_index != FLS_OUT_OF_INDEXES) {
        FlsSetValue(g_fls_index, val);
    }
}

void os_register_atfork(OsForkHook prepare, OsForkHook parent, OsForkHook child) {
    (void)prepare;
    (void)parent;
    (void)child;
}

#else
static pthread_key_t g_tls_key;
static bool g_tls_key_ready = false;

void os_tls_init_key(OsTlsDestructor dtor) {
    if (pthread_key_create(&g_tls_key, dtor) == 0) {
        g_tls_key_ready = true;
    }
}

void os_tls_set_value(void *val) {
    if (g_tls_key_ready) {
        pthread_setspecific(g_tls_key, val);
    }
}

void os_register_atfork(OsForkHook prepare, OsForkHook parent, OsForkHook child) {
    pthread_atfork(prepare, parent, child);
}
#endif

/* ---------------- Allocation-Free Output ---------------- */

void os_write_stderr(const char *buf, size_t len) {
    if (!buf || len == 0) return;
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h != INVALID_HANDLE_VALUE && h != NULL) {
        DWORD written = 0;
        WriteFile(h, buf, (DWORD)len, &written, NULL);
    }
#else
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(STDERR_FILENO, buf + off, len - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
#endif
}

void os_print_u64(const char *prefix, uint64_t val, const char *suffix) {
    char buf[128];
    size_t pos = 0;

    if (prefix) {
        while (*prefix && pos < sizeof(buf) - 32) {
            buf[pos++] = *prefix++;
        }
    }

    char digits[24];
    int dlen = 0;
    if (val == 0) {
        digits[dlen++] = '0';
    } else {
        while (val > 0) {
            digits[dlen++] = (char)('0' + (val % 10));
            val /= 10;
        }
    }
    while (dlen > 0 && pos < sizeof(buf) - 8) {
        buf[pos++] = digits[--dlen];
    }

    if (suffix) {
        while (*suffix && pos < sizeof(buf)) {
            buf[pos++] = *suffix++;
        }
    }

    os_write_stderr(buf, pos);
}

const char *os_getenv(const char *name) {
    return getenv(name);
}
