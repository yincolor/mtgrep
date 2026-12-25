#ifndef MT_GNULIB_CONFIG_H
#define MT_GNULIB_CONFIG_H
#define _GL_CONFIG_H_INCLUDED 1
#if defined(_MSC_VER) && !defined(__clang__)
#define HAVE_ISBLANK 0
#define HAVE_DECL_ISBLANK 0
#else
#define HAVE_ISBLANK 1
#define HAVE_DECL_ISBLANK 1
#endif
#define HAVE_LIBINTL_H 0
#define ENABLE_NLS 0
#define HAVE___INLINE 1
#define GNULIB_REGEX_SINGLE_THREAD 1
#endif
