#ifndef MTGREP_UNICODE_TABLES_H
#define MTGREP_UNICODE_TABLES_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

struct urange { uint32_t lo, hi; };
struct ufold { uint32_t cp, fold; };
struct uscript_range { uint32_t lo, hi; uint16_t script; };

enum ucat_id {
    UCAT_L,
    UCAT_LU,
    UCAT_LL,
    UCAT_LT,
    UCAT_LM,
    UCAT_LO,
    UCAT_M,
    UCAT_MN,
    UCAT_MC,
    UCAT_ME,
    UCAT_N,
    UCAT_ND,
    UCAT_NL,
    UCAT_NO,
    UCAT_P,
    UCAT_PC,
    UCAT_PD,
    UCAT_PS,
    UCAT_PE,
    UCAT_PI,
    UCAT_PF,
    UCAT_PO,
    UCAT_S,
    UCAT_SM,
    UCAT_SC,
    UCAT_SK,
    UCAT_SO,
    UCAT_Z,
    UCAT_ZS,
    UCAT_ZL,
    UCAT_ZP,
    UCAT_C,
    UCAT_CC,
    UCAT_CF,
    UCAT_CS,
    UCAT_CO,
    UCAT_COUNT
};

bool uni_in_ranges(const struct urange *r, size_t n, uint32_t cp);
bool uni_cat_contains(int cat, uint32_t cp);
bool uni_word_contains(uint32_t cp);
bool uni_space_contains(uint32_t cp);
bool uni_alpha_contains(uint32_t cp);
uint32_t uni_fold(uint32_t cp);
int uni_script_lookup(const char *name);
bool uni_script_contains(int script, uint32_t cp);
#endif
