/* Build gnulib's GNU regex implementation with an mt_ prefix so it can
 * coexist with the system libc implementation (if any). */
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
#include "regex.c"
