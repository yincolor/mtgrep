#ifndef MT_GNULIB_LIBC_CONFIG_H
#define MT_GNULIB_LIBC_CONFIG_H
#include "config.h"
#include <stdbool.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <sys/types.h>

#if defined(_MSC_VER) && !defined(__clang__)
# ifndef __attribute__
#  define __attribute__(x)
# endif
# ifndef _SSIZE_T_DEFINED
typedef intptr_t ssize_t;
#  define _SSIZE_T_DEFINED 1
# endif
# ifndef __STDC_NO_VLA__
#  define __STDC_NO_VLA__ 1
# endif
#endif
#ifdef _WIN32
# define CODESET 0
# define nl_langinfo(item) "UTF-8"
#endif
#ifndef __always_inline
# if defined(__GNUC__) || defined(__clang__)
#  define __always_inline __attribute__((__always_inline__)) inline
# elif defined(_MSC_VER)
#  define __always_inline __forceinline
# else
#  define __always_inline inline
# endif
#endif
#ifndef _GNU_SOURCE
# define _GNU_SOURCE 1
#endif

#ifndef __GNUC_PREREQ
# if defined __GNUC__ && defined __GNUC_MINOR__
#  define __GNUC_PREREQ(maj, min) ((maj) < __GNUC__ + ((min) <= __GNUC_MINOR__))
# else
#  define __GNUC_PREREQ(maj, min) 0
# endif
#endif
#ifndef __glibc_clang_prereq
# define __glibc_clang_prereq(maj, min) 0
#endif
#ifndef __glibc_has_attribute
# if defined(__has_attribute)
#  define __glibc_has_attribute(attr) __has_attribute(attr)
# else
#  define __glibc_has_attribute(attr) 0
# endif
#endif
#ifndef __glibc_has_builtin
# if defined(__has_builtin)
#  define __glibc_has_builtin(b) __has_builtin(b)
# else
#  define __glibc_has_builtin(b) 0
# endif
#endif
#ifndef __glibc_likely
# if defined(__GNUC__) || defined(__clang__)
#  define __glibc_likely(cond) __builtin_expect(!!(cond), 1)
#  define __glibc_unlikely(cond) __builtin_expect(!!(cond), 0)
# else
#  define __glibc_likely(cond) (cond)
#  define __glibc_unlikely(cond) (cond)
# endif
#endif
#ifndef __attribute_warn_unused_result__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_warn_unused_result__ __attribute__((__warn_unused_result__))
# else
#  define __attribute_warn_unused_result__
# endif
#endif
#ifndef __attribute_noinline__
# if defined(_MSC_VER)
#  define __attribute_noinline__ __declspec(noinline)
# elif defined(__GNUC__) || defined(__clang__)
#  define __attribute_noinline__ __attribute__((__noinline__))
# else
#  define __attribute_noinline__
# endif
#endif
#ifndef __attribute_pure__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_pure__ __attribute__((__pure__))
# else
#  define __attribute_pure__
# endif
#endif
#ifndef __attribute_const__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_const__ __attribute__((__const__))
# else
#  define __attribute_const__
# endif
#endif
#ifndef __attribute_maybe_unused__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_maybe_unused__ __attribute__((__unused__))
# else
#  define __attribute_maybe_unused__
# endif
#endif
#ifndef __attribute_used__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_used__ __attribute__((__used__))
# else
#  define __attribute_used__
# endif
#endif
#ifndef __attribute_nonnull__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_nonnull__(params) __attribute__((__nonnull__ params))
# else
#  define __attribute_nonnull__(params)
# endif
#endif
#ifndef __attribute_returns_twice__
# define __attribute_returns_twice__
#endif
#ifndef __attribute_malloc__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_malloc__ __attribute__((__malloc__))
# else
#  define __attribute_malloc__
# endif
#endif
#ifndef __attribute_deprecated__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_deprecated__ __attribute__((__deprecated__))
# elif defined(_MSC_VER)
#  define __attribute_deprecated__ __declspec(deprecated)
# else
#  define __attribute_deprecated__
# endif
#endif
#ifndef __attribute_format_arg__
# define __attribute_format_arg__(x)
#endif
#ifndef __attribute_alloc_size__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_alloc_size__(params) __attribute__((__alloc_size__ params))
# else
#  define __attribute_alloc_size__(params)
# endif
#endif
#ifndef __attribute_alloc_align__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_alloc_align__(param) __attribute__((__alloc_align__ param))
# else
#  define __attribute_alloc_align__(param)
# endif
#endif
#ifndef __attribute_fallthrough__
# define __attribute_fallthrough__
#endif
#ifndef __THROW
# define __THROW
#endif
#ifndef __THROWNL
# define __THROWNL
#endif
#ifndef __BEGIN_DECLS
# ifdef __cplusplus
#  define __BEGIN_DECLS extern "C" {
# else
#  define __BEGIN_DECLS
# endif
# endif
#ifndef __END_DECLS
# ifdef __cplusplus
#  define __END_DECLS }
# else
#  define __END_DECLS
# endif
# endif
#ifndef __nonnull
# define __nonnull(params)
#endif
#ifndef __restrict
# if defined(_MSC_VER)
#  define __restrict __restrict
# else
#  define __restrict restrict
# endif
#endif
#ifndef __restrict_arr
# define __restrict_arr
#endif
#ifndef __inline
# define __inline inline
#endif
#ifndef __extension__
# define __extension__
#endif
#ifndef __ptr_t
# define __ptr_t void *
#endif
#ifndef __wur
# define __wur
#endif
#ifndef __glibc_c99_flexarr_available
# define __glibc_c99_flexarr_available 0
#endif
#ifndef __flexarr
# define __flexarr []
#endif
#ifndef __attribute_nonstring__
# define __attribute_nonstring__
#endif
#ifndef __attribute_artificial__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_artificial__ __attribute__((__artificial__))
# else
#  define __attribute_artificial__
# endif
#endif
#ifndef __attribute_cold__
# if defined(__GNUC__) || defined(__clang__)
#  define __attribute_cold__ __attribute__((__cold__))
# else
#  define __attribute_cold__
# endif
#endif
#ifndef __attribute_pure__
# define __attribute_pure__
#endif
#ifndef __attribute_used__
# define __attribute_used__
#endif
#ifndef __attribute__warn_unused_result__
# define __attribute__warn_unused_result__ __attribute_warn_unused_result__
#endif
#ifndef __attribute_noinline__
# define __attribute_noinline__
#endif
#ifndef __attribute_access__
# define __attribute_access__(x)
#endif
#ifndef __attr_access
# define __attr_access(x)
#endif
#ifndef __attr_access_none
# define __attr_access_none(x)
#endif
#ifndef __attr_dealloc
# define __attr_dealloc(x, y)
#endif
#ifndef attribute_hidden
# define attribute_hidden
#endif
#ifndef libc_hidden_proto
# define libc_hidden_proto(name)
#endif
#ifndef libc_hidden_def
# define libc_hidden_def(name)
#endif
#ifndef libc_hidden_weak
# define libc_hidden_weak(name)
#endif
#ifndef libc_hidden_ver
# define libc_hidden_ver(local, name)
#endif
#ifndef strong_alias
# define strong_alias(name, aliasname)
#endif
#ifndef weak_alias
# define weak_alias(name, aliasname)
#endif
#ifndef SHLIB_COMPAT
# define SHLIB_COMPAT(lib, introduced, obsoleted) 0
#endif
#ifndef attribute_compat_text_section
# define attribute_compat_text_section
#endif
#endif
