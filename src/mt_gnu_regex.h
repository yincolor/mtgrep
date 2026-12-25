#ifndef MT_GNU_REGEX_H
#define MT_GNU_REGEX_H

/* GNU regex API used by engine.c for locale-aware bracket expressions.
 * On platforms whose libc provides the API (e.g. glibc), use it directly.
 * Otherwise use the bundled pure-C gnulib implementation. */
#ifdef MTGREP_USE_VENDORED_REGEX
#define re_compile_pattern mt_re_compile_pattern
#define re_compile_fastmap mt_re_compile_fastmap
#define re_match mt_re_match
#define re_match_2 mt_re_match_2
#define re_search mt_re_search
#define re_search_2 mt_re_search_2
#define re_set_registers mt_re_set_registers
#define re_set_syntax mt_re_set_syntax
#define re_syntax_options mt_re_syntax_options
#define regcomp mt_regcomp
#define regexec mt_regexec
#define regerror mt_regerror
#define regfree mt_regfree
#if defined(_WIN32) && !defined(__USE_GNU)
#define __USE_GNU 1
#endif
#if defined(_WIN32) && !defined(__STDC_NO_VLA__)
#define __STDC_NO_VLA__ 1
#endif
#include <gnulib_regex.h>
#else
#include <regex.h>
#endif

#endif
