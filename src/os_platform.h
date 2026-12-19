#ifndef OS_PLATFORM_H
#define OS_PLATFORM_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdbool.h>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#else
  #include <pthread.h>
#endif

/*
 * Zero-allocation spin-yield lock using C11 atomics.
 * Safe to use during LD_PRELOAD early dynamic linker bootstrap before libc/stdio init.
 */
typedef struct OsLock {
    atomic_flag flag;
} OsLock;

#define OS_LOCK_INIT { ATOMIC_FLAG_INIT }

void os_lock_init(OsLock *lock);
void os_lock_acquire(OsLock *lock);
bool os_lock_try_acquire(OsLock *lock);
void os_lock_release(OsLock *lock);

/* Virtual memory primitives (direct OS syscalls: mmap/sbrk or VirtualAlloc) */
size_t os_page_size(void);
void  *os_vm_alloc_chunk(size_t size, bool *out_is_sbrk);
void   os_vm_free_chunk(void *ptr, size_t size, bool is_sbrk);
void  *os_vm_alloc_direct(size_t size);
void   os_vm_free_direct(void *ptr, size_t size);

/* Thread-exit destructor registration (TLS/FLS cleanup without libc malloc recursion) */
typedef void (*OsTlsDestructor)(void *ptr);
void os_tls_init_key(OsTlsDestructor dtor);
void os_tls_set_value(void *val);

/* Fork hooks (no-op on Windows; pthread_atfork on POSIX) */
typedef void (*OsForkHook)(void);
void os_register_atfork(OsForkHook prepare, OsForkHook parent, OsForkHook child);

/* Allocation-free stderr output and small decimal formatting */
void os_write_stderr(const char *buf, size_t len);
void os_print_u64(const char *prefix, uint64_t val, const char *suffix);
const char *os_getenv(const char *name);

#endif /* OS_PLATFORM_H */
