#ifndef BASE_ATOMIC_H
#define BASE_ATOMIC_H

#include <stdint.h>

/* The few atomic operations the session store needs to publish data from one
 * writer thread to readers on other threads (plan 4.7). C99 has no
 * <stdatomic.h>, so these wrap the compiler's builtins. GCC and Clang use the
 * __atomic builtins, which ThreadSanitizer understands. MSVC on arm64 uses
 * the load-acquire and store-release instructions (__ldar, __stlr); MSVC on
 * x86-64 uses volatile accesses plus compiler barriers, which is enough there
 * because the hardware keeps loads and stores in order. Neither MSVC path has
 * been compiled or run yet.
 *
 * A release store makes every write the thread did before it visible to a
 * thread whose acquire load reads the stored value. */

#if defined(_MSC_VER) && !defined(__clang__) && defined(_M_ARM64)
#include <intrin.h>

static __inline uint32_t atomic_load_acquire_u32(const uint32_t *p)
{ return __ldar32((unsigned __int32 volatile *)p); }
static __inline void atomic_store_release_u32(uint32_t *p, uint32_t v)
{ __stlr32((unsigned __int32 volatile *)p, v); }
static __inline uint64_t atomic_load_acquire_u64(const uint64_t *p)
{ return __ldar64((unsigned __int64 volatile *)p); }
static __inline void atomic_store_release_u64(uint64_t *p, uint64_t v)
{ __stlr64((unsigned __int64 volatile *)p, v); }
static __inline void *atomic_load_acquire_ptr(void *const *p)
{ return (void *)__ldar64((unsigned __int64 volatile *)p); }
static __inline void atomic_store_release_ptr(void **p, void *v)
{ __stlr64((unsigned __int64 volatile *)p, (unsigned __int64)v); }
/* Swap in v, return the old value; a full barrier on arm64. */
static __inline void *atomic_exchange_ptr(void **p, void *v)
{ return _InterlockedExchangePointer(p, v); }

#elif defined(_MSC_VER) && !defined(__clang__)
/* x86-64 only (see above). */
#include <intrin.h>

static __inline uint32_t atomic_load_acquire_u32(const uint32_t *p)
{ uint32_t v = *(const volatile uint32_t *)p; _ReadWriteBarrier(); return v; }
static __inline void atomic_store_release_u32(uint32_t *p, uint32_t v)
{ _ReadWriteBarrier(); *(volatile uint32_t *)p = v; }
static __inline uint64_t atomic_load_acquire_u64(const uint64_t *p)
{ uint64_t v = *(const volatile uint64_t *)p; _ReadWriteBarrier(); return v; }
static __inline void atomic_store_release_u64(uint64_t *p, uint64_t v)
{ _ReadWriteBarrier(); *(volatile uint64_t *)p = v; }
static __inline void *atomic_load_acquire_ptr(void *const *p)
{ void *v = *(void *const volatile *)p; _ReadWriteBarrier(); return v; }
static __inline void atomic_store_release_ptr(void **p, void *v)
{ _ReadWriteBarrier(); *(void *volatile *)p = v; }
/* Swap in v, return the old value; acquire and release. */
static __inline void *atomic_exchange_ptr(void **p, void *v)
{ return _InterlockedExchangePointer(p, v); }

#else

static inline uint32_t atomic_load_acquire_u32(const uint32_t *p)
{ return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void atomic_store_release_u32(uint32_t *p, uint32_t v)
{ __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline uint64_t atomic_load_acquire_u64(const uint64_t *p)
{ return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void atomic_store_release_u64(uint64_t *p, uint64_t v)
{ __atomic_store_n(p, v, __ATOMIC_RELEASE); }
static inline void *atomic_load_acquire_ptr(void *const *p)
{ return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
static inline void atomic_store_release_ptr(void **p, void *v)
{ __atomic_store_n(p, v, __ATOMIC_RELEASE); }
/* Swap in v, return the old value; acquire and release. */
static inline void *atomic_exchange_ptr(void **p, void *v)
{ return __atomic_exchange_n(p, v, __ATOMIC_ACQ_REL); }

#endif

#endif
