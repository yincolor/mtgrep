#ifndef MT_ATOMIC_H
#define MT_ATOMIC_H

/* C11 atomics wrapper.  MSVC's C compiler does not provide <stdatomic.h>, so
 * use Interlocked intrinsics there while keeping the C11 API used by mtgrep. */
#if defined(_MSC_VER) && !defined(__clang__)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <stddef.h>

typedef enum {
    memory_order_relaxed,
    memory_order_consume,
    memory_order_acquire,
    memory_order_release,
    memory_order_acq_rel,
    memory_order_seq_cst
} memory_order;

typedef volatile LONG atomic_bool;
typedef volatile LONG atomic_int;
typedef volatile __int64 atomic_uint64_t;

#define ATOMIC_VAR_INIT(v) (v)

static inline uint64_t mt_atomic_load_impl(const volatile void *obj,
                                           size_t sz) {
    if (sz == 8) {
        return (uint64_t)_InterlockedCompareExchange64(
            (volatile __int64 *)obj, 0, 0);
    }
    return (uint64_t)(ULONG)_InterlockedCompareExchange(
        (volatile LONG *)obj, 0, 0);
}

static inline void mt_atomic_store_impl(volatile void *obj, size_t sz,
                                        uint64_t val) {
    if (sz == 8)
        _InterlockedExchange64((volatile __int64 *)obj, (__int64)val);
    else
        _InterlockedExchange((volatile LONG *)obj, (LONG)val);
}

static inline uint64_t mt_atomic_add_impl(volatile void *obj, size_t sz,
                                          uint64_t val) {
    if (sz == 8)
        return (uint64_t)_InterlockedExchangeAdd64((volatile __int64 *)obj,
                                                   (__int64)val);
    return (uint64_t)(ULONG)_InterlockedExchangeAdd((volatile LONG *)obj,
                                                    (LONG)val);
}

static inline uint64_t mt_atomic_sub_impl(volatile void *obj, size_t sz,
                                          uint64_t val) {
    if (sz == 8)
        return (uint64_t)_InterlockedExchangeAdd64(
            (volatile __int64 *)obj, -(__int64)val);
    return (uint64_t)(ULONG)_InterlockedExchangeAdd(
        (volatile LONG *)obj, -(LONG)val);
}

#define atomic_init(obj, val) \
    mt_atomic_store_impl((volatile void *)(obj), sizeof(*(obj)), \
                         (uint64_t)(val))
#define atomic_load_explicit(obj, mo) \
    ((void)(mo), mt_atomic_load_impl((const volatile void *)(obj), \
                                     sizeof(*(obj))))
#define atomic_store_explicit(obj, val, mo) \
    ((void)(mo), mt_atomic_store_impl((volatile void *)(obj), \
                                      sizeof(*(obj)), (uint64_t)(val)))
#define atomic_fetch_add_explicit(obj, val, mo) \
    ((void)(mo), mt_atomic_add_impl((volatile void *)(obj), sizeof(*(obj)), \
                                    (uint64_t)(val)))
#define atomic_fetch_sub_explicit(obj, val, mo) \
    ((void)(mo), mt_atomic_sub_impl((volatile void *)(obj), sizeof(*(obj)), \
                                    (uint64_t)(val)))

#else

#include <stdatomic.h>
typedef _Atomic uint64_t atomic_uint64_t;

#endif

#endif
