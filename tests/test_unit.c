#include "mtgrep.h"
#include "glob.h"
#include "simd.h"
#include "mt_regex.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static void check(int cond, const char *msg) {
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        failures++;
    }
}

static bool compile_and_match(const char *pattern, enum regex_syntax syn,
                              bool fixed, bool ci, bool word, bool line,
                              const char *subject, size_t len) {
    struct options opt;
    options_init_defaults(&opt);
    opt.mode = MT_MODE_RIPGREP;
    opt.syntax = syn;
    opt.fixed_strings = fixed;
    opt.ignore_case = ci;
    opt.word_regexp = word;
    opt.line_regexp = line;
    if (!fixed && (syn == MT_SYN_BRE || syn == MT_SYN_ERE)) {
        /* keep explicit syntax */
    }
    strvec_push(&opt.patterns, pattern);
    struct pattern_set ps;
    char *err = NULL;
    int rc = pattern_set_compile(&ps, &opt, &err);
    bool found = false;
    if (rc == 0) {
        struct regex_thread th;
        regex_thread_init(&th);
        found = line_has_match(&ps, &th, subject, len);
        regex_thread_free(&th);
        pattern_set_free(&ps);
    } else {
        check(err != NULL, "regex compile error has message");
    }
    free(err);
    options_free(&opt);
    return found;
}

int main(void) {
    uint64_t v = 0;
    check(parse_u64_str("123", &v) && v == 123, "parse u64");
    check(!parse_u64_str("12x", &v), "parse u64 invalid");
    check(!parse_u64_str("", &v), "parse u64 empty");
    check(!parse_u64_str("18446744073709551616", &v), "parse u64 overflow");
    check(parse_u64_range("42", 0, 100, &v) && v == 42, "parse range");
    check(!parse_u64_range("101", 0, 100, &v), "parse range overflow");
    check(parse_u64_str("+42", &v) && v == 42, "parse u64 plus");
    check(!parse_u64_str("+", &v), "parse u64 plus only");
    check(parse_u64_str("18446744073709551615", &v) &&
              v == UINT64_MAX, "parse u64 max");
    check(parse_u64_saturate("18446744073709551616", &v) &&
              v == UINT64_MAX, "parse u64 saturate overflow");
    check(parse_u64_saturate("999999999999999999999999", &v) &&
              v == UINT64_MAX, "parse u64 saturate huge");
    check(parse_u64_saturate("+7", &v) && v == 7, "parse u64 saturate plus");
    check(!parse_u64_saturate("-1", &v), "parse u64 saturate negative");
    check(!parse_u64_saturate("12x", &v), "parse u64 saturate invalid");
    {
        struct out_buf ob;
        out_buf_init(&ob);
        out_append_u64(&ob, NULL, UINT64_MAX);
        check(ob.len == 20 && memcmp(ob.data, "18446744073709551615", 20) == 0,
              "format u64 max");
        ob.len = 0;
        out_append_u64(&ob, NULL, 0);
        check(ob.len == 1 && ob.data[0] == '0', "format u64 zero");
        out_buf_free(&ob);
    }

    check(glob_match_raw("*.c", "foo.c", false, false), "glob suffix");
    check(!glob_match_raw("*.c", "foo.h", false, false), "glob suffix no");
    check(glob_match_raw("**/*.c", "a/b/foo.c", false, true), "glob **");
    check(glob_match_raw("**/*.c", "foo.c", false, true), "glob ** zero dirs");
    check(glob_match_raw("a?c", "abc", false, false), "glob ?");
    check(glob_match_raw("[a-c]x", "bx", false, false), "glob class");
    check(glob_match_raw("Foo", "foo", true, false), "glob ci");
    check(!glob_match_raw("a*c", "a/c", false, true), "glob * path mode");
    check(glob_match_raw("a/**/c", "a/b/d/c", false, true), "glob path **");
    /* Long/non-NUL subject slices */
    const char buf[] = {'a', 'b', 'c', 'd'};
    struct glob_pat gp;
    glob_init(&gp, "bc", false, false);
    check(glob_match_n(&gp, buf + 1, 2), "glob slice no NUL");
    glob_free(&gp);

    check(simd_contains("hello world", 11, "world", 5), "simd contains");
    check(!simd_contains("hello world", 11, "xyz", 3), "simd contains no");
    check(simd_contains_ci("Hello World", 11, "world", 5), "simd ci");
    check(!simd_contains_ci("Hello World", 11, "worlx", 5), "simd ci no");
    check(simd_count_byte("a\nb\nc\n", 6, '\n') == 3, "count byte");
    check(simd_count_byte("abcdef", 6, 'z') == 0, "count byte zero");
    check(simd_simd_name() != NULL, "simd name");

    /* Pattern engines and matching semantics */
    check(compile_and_match("hello", MT_SYN_RUST, true, false, false, false,
                            "say hello now", 13), "fixed match");
    check(!compile_and_match("hello", MT_SYN_RUST, true, false, true, false,
                             "helloworld", 10), "fixed word no");
    check(compile_and_match("hello", MT_SYN_RUST, true, false, true, false,
                            "say hello now", 13), "fixed word yes");
    check(!compile_and_match("hello", MT_SYN_RUST, true, false, false, true,
                             "say hello", 9), "fixed line no");
    check(compile_and_match("say hello", MT_SYN_RUST, true, false, false, true,
                            "say hello", 9), "fixed line yes");
    check(compile_and_match("", MT_SYN_RUST, true, false, true, false,
                            " ", 1), "fixed empty word");
    check(!compile_and_match("", MT_SYN_RUST, true, false, true, false,
                             "abc", 3), "fixed empty word no");
    check(compile_and_match("a\\+b", MT_SYN_BRE, false, false, false, false,
                            "aaab", 4), "BRE plus");
    check(compile_and_match("(a|b)+c", MT_SYN_ERE, false, false, false, false,
                            "abac", 4), "ERE group/alternation");
    check(compile_and_match("he.lo", MT_SYN_RUST, false, false, false, false,
                            "hello", 5), "regex dot");
    check(compile_and_match("hello", MT_SYN_RUST, false, true, false, false,
                            "HELLO", 5), "regex ci");
    check(!compile_and_match("hello", MT_SYN_RUST, false, false, false, true,
                             "hello world", 11), "regex line anchor");
    check(compile_and_match("hello$", MT_SYN_RUST, false, false, false, false,
                            "say hello", 9), "regex $");

    /* Invalid patterns must return an error rather than crash. */
    {
        struct options opt;
        options_init_defaults(&opt);
        opt.mode = MT_MODE_RIPGREP;
        opt.syntax = MT_SYN_RUST;
        strvec_push(&opt.patterns, "(unclosed");
        struct pattern_set ps;
        char *err = NULL;
        int rc = pattern_set_compile(&ps, &opt, &err);
        check(rc != 0 && err != NULL, "invalid regex rejected");
        free(err);
        options_free(&opt);
    }
    {
        struct options opt;
        options_init_defaults(&opt);
        opt.mode = MT_MODE_RIPGREP;
        opt.syntax = MT_SYN_RUST;
        strvec_push(&opt.patterns, "(?=lookahead)");
        struct pattern_set ps;
        char *err = NULL;
        int rc = pattern_set_compile(&ps, &opt, &err);
        check(rc != 0 && err != NULL, "rust lookahead rejected without -P");
        free(err);
        options_free(&opt);
    }

    /* Type table smoke */
    {
        struct type_table t;
        type_table_init_builtin(&t);
        const struct type_def *td = type_find(&t, "c");
        check(td != NULL, "builtin type c");
        check(td && type_rule_matches(td, "src/main.c", 11, "main.c", 6),
              "type c matches .c");
        check(td && !type_rule_matches(td, "src/main.py", 12, "main.py", 7),
              "type c rejects .py");
        type_table_free(&t);
    }

    if (failures)
        return 1;
    printf("unit tests passed\n");
    return 0;
}
