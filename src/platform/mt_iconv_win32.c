#include "mt_platform.h"
#include "mt_iconv.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

enum enc_kind {
    ENC_UTF8 = 1,
    ENC_LATIN1,
    ENC_CP1252,
    ENC_UTF16LE,
    ENC_UTF16BE,
    ENC_UTF16,
    ENC_UTF32LE,
    ENC_UTF32BE,
    ENC_UTF32,
    ENC_CODEPAGE
};

struct mt_iconv_cd {
    enum enc_kind kind;
    UINT cp;
    bool first;
};

static void norm_name(const char *in, char *out, size_t cap) {
    size_t n = 0;
    if (!in) {
        out[0] = '\0';
        return;
    }
    for (; *in && n + 1 < cap; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '-' || c == '_' || c == ' ' || c == '.')
            continue;
        out[n++] = (char)tolower(c);
    }
    out[n] = '\0';
}

static bool parse_codepage(const char *norm, UINT *out) {
    const char *p = NULL;
    if (strncmp(norm, "cp", 2) == 0)
        p = norm + 2;
    else if (strncmp(norm, "windows", 7) == 0)
        p = norm + 7;
    else if (strncmp(norm, "ibm", 3) == 0)
        p = norm + 3;
    if (!p || !*p)
        return false;
    for (const char *q = p; *q; q++) {
        if (!isdigit((unsigned char)*q))
            return false;
    }
    unsigned long v = strtoul(p, NULL, 10);
    if (v == 0 || v > 65535)
        return false;
    *out = (UINT)v;
    return true;
}

static bool decode_name(const char *name, struct mt_iconv_cd *cd) {
    char norm[64];
    norm_name(name, norm, sizeof(norm));
    if (strcmp(norm, "utf8") == 0) {
        cd->kind = ENC_UTF8;
        return true;
    }
    if (strcmp(norm, "latin1") == 0 || strcmp(norm, "iso88591") == 0 ||
        strcmp(norm, "iso885915") == 0 || strcmp(norm, "l1") == 0) {
        cd->kind = ENC_LATIN1;
        return true;
    }
    if (strcmp(norm, "windows1252") == 0 || strcmp(norm, "cp1252") == 0 ||
        strcmp(norm, "win1252") == 0) {
        cd->kind = ENC_CP1252;
        return true;
    }
    if (strcmp(norm, "utf16le") == 0) {
        cd->kind = ENC_UTF16LE;
        return true;
    }
    if (strcmp(norm, "utf16be") == 0) {
        cd->kind = ENC_UTF16BE;
        return true;
    }
    if (strcmp(norm, "utf16") == 0) {
        cd->kind = ENC_UTF16;
        return true;
    }
    if (strcmp(norm, "utf32le") == 0) {
        cd->kind = ENC_UTF32LE;
        return true;
    }
    if (strcmp(norm, "utf32be") == 0) {
        cd->kind = ENC_UTF32BE;
        return true;
    }
    if (strcmp(norm, "utf32") == 0) {
        cd->kind = ENC_UTF32;
        return true;
    }
    if (strcmp(norm, "gbk") == 0 || strcmp(norm, "gb2312") == 0) {
        cd->kind = ENC_CODEPAGE;
        cd->cp = 936;
        return true;
    }
    if (strcmp(norm, "gb18030") == 0) {
        cd->kind = ENC_CODEPAGE;
        cd->cp = 54936;
        return true;
    }
    if (strcmp(norm, "big5") == 0) {
        cd->kind = ENC_CODEPAGE;
        cd->cp = 950;
        return true;
    }
    if (strcmp(norm, "shiftjis") == 0 || strcmp(norm, "sjis") == 0) {
        cd->kind = ENC_CODEPAGE;
        cd->cp = 932;
        return true;
    }
    if (strcmp(norm, "eucjp") == 0) {
        cd->kind = ENC_CODEPAGE;
        cd->cp = 20932;
        return true;
    }
    if (parse_codepage(norm, &cd->cp)) {
        cd->kind = ENC_CODEPAGE;
        return true;
    }
    return false;
}

iconv_t iconv_open(const char *tocode, const char *fromcode) {
    char to[64];
    norm_name(tocode, to, sizeof(to));
    if (strcmp(to, "utf8") != 0) {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    struct mt_iconv_cd *cd =
        (struct mt_iconv_cd *)calloc(1, sizeof(*cd));
    if (!cd) {
        errno = ENOMEM;
        return (iconv_t)-1;
    }
    cd->first = true;
    if (!decode_name(fromcode, cd)) {
        free(cd);
        errno = EINVAL;
        return (iconv_t)-1;
    }
    return (iconv_t)cd;
}

static bool emit_utf8(uint32_t cp, char **outp, size_t *outleft) {
    unsigned char buf[4];
    size_t n;
    if (cp < 0x80) {
        buf[0] = (unsigned char)cp;
        n = 1;
    } else if (cp < 0x800) {
        buf[0] = (unsigned char)(0xc0 | (cp >> 6));
        buf[1] = (unsigned char)(0x80 | (cp & 0x3f));
        n = 2;
    } else if (cp < 0x10000) {
        buf[0] = (unsigned char)(0xe0 | (cp >> 12));
        buf[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        buf[2] = (unsigned char)(0x80 | (cp & 0x3f));
        n = 3;
    } else {
        buf[0] = (unsigned char)(0xf0 | (cp >> 18));
        buf[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
        buf[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        buf[3] = (unsigned char)(0x80 | (cp & 0x3f));
        n = 4;
    }
    if (*outleft < n)
        return false;
    memcpy(*outp, buf, n);
    *outp += n;
    *outleft -= n;
    return true;
}

static int decode_utf8_one(const unsigned char *p, size_t avail,
                           size_t *consumed, uint32_t *cp) {
    unsigned c = p[0];
    if (c < 0x80) {
        *consumed = 1;
        *cp = c;
        return 0;
    }
    size_t need;
    uint32_t v;
    if (c >= 0xc2 && c <= 0xdf) {
        need = 2;
        v = c & 0x1f;
    } else if (c >= 0xe0 && c <= 0xef) {
        need = 3;
        v = c & 0x0f;
    } else if (c >= 0xf0 && c <= 0xf4) {
        need = 4;
        v = c & 0x07;
    } else {
        return -1;
    }
    if (avail < need)
        return -2;
    for (size_t i = 1; i < need; i++) {
        if ((p[i] & 0xc0) != 0x80)
            return -1;
        v = (v << 6) | (p[i] & 0x3f);
    }
    if ((need == 3 && v < 0x800) || (need == 4 && v < 0x10000) ||
        v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff))
        return -1;
    *consumed = need;
    *cp = v;
    return 0;
}

static const uint16_t cp1252_table[32] = {
    0x20ac, 0x0081, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021,
    0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008d, 0x017d, 0x008f,
    0x0090, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014,
    0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0x009d, 0x017e, 0x0178,
};

static bool emit_wide_utf8(const wchar_t *w, int wlen, char **outp,
                           size_t *outleft) {
    if (wlen <= 0) {
        errno = EILSEQ;
        return false;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, w, wlen, NULL, 0, NULL, NULL);
    if (need <= 0) {
        errno = EILSEQ;
        return false;
    }
    if (*outleft < (size_t)need) {
        errno = E2BIG;
        return false;
    }
    if (WideCharToMultiByte(CP_UTF8, 0, w, wlen, *outp, need, NULL, NULL) <=
        0) {
        errno = EILSEQ;
        return false;
    }
    *outp += need;
    *outleft -= (size_t)need;
    return true;
}

size_t iconv(iconv_t cdv, char **inbuf, size_t *inbytesleft,
             char **outbuf, size_t *outbytesleft) {
    struct mt_iconv_cd *cd = (struct mt_iconv_cd *)cdv;
    if (!cd) {
        errno = EBADF;
        return (size_t)-1;
    }
    if (!inbuf || !*inbuf || !inbytesleft || !outbuf || !*outbuf ||
        !outbytesleft)
        return 0;
    char *inp = *inbuf;
    size_t inleft = *inbytesleft;
    char *outp = *outbuf;
    size_t outleft = *outbytesleft;

    switch (cd->kind) {
    case ENC_UTF8:
        while (inleft > 0) {
            size_t consumed = 0;
            uint32_t cp = 0;
            int rc = decode_utf8_one((const unsigned char *)inp, inleft,
                                     &consumed, &cp);
            if (rc == -2) {
                errno = EINVAL;
                goto done_err;
            }
            if (rc < 0) {
                errno = EILSEQ;
                goto done_err;
            }
            if (outleft < consumed) {
                errno = E2BIG;
                goto done_err;
            }
            memcpy(outp, inp, consumed);
            inp += consumed;
            inleft -= consumed;
            outp += consumed;
            outleft -= consumed;
        }
        break;
    case ENC_LATIN1:
    case ENC_CP1252:
        while (inleft > 0) {
            unsigned char b = (unsigned char)*inp;
            uint32_t cp = b;
            if (cd->kind == ENC_CP1252 && b >= 0x80 && b <= 0x9f)
                cp = cp1252_table[b - 0x80];
            if (!emit_utf8(cp, &outp, &outleft)) {
                errno = E2BIG;
                goto done_err;
            }
            inp++;
            inleft--;
        }
        break;
    case ENC_UTF16LE:
    case ENC_UTF16BE:
    case ENC_UTF16:
        if (cd->kind == ENC_UTF16 && cd->first) {
            if (inleft < 2) {
                errno = EINVAL;
                goto done_err;
            }
            unsigned char b0 = (unsigned char)inp[0];
            unsigned char b1 = (unsigned char)inp[1];
            if (b0 == 0xff && b1 == 0xfe) {
                inp += 2;
                inleft -= 2;
                cd->kind = ENC_UTF16LE;
            } else if (b0 == 0xfe && b1 == 0xff) {
                inp += 2;
                inleft -= 2;
                cd->kind = ENC_UTF16BE;
            } else {
                cd->kind = ENC_UTF16LE;
            }
            cd->first = false;
        }
        while (inleft > 0) {
            if (inleft < 2) {
                errno = EINVAL;
                goto done_err;
            }
            const unsigned char *p = (const unsigned char *)inp;
            uint32_t u = cd->kind == ENC_UTF16LE
                             ? (uint32_t)p[0] | ((uint32_t)p[1] << 8)
                             : ((uint32_t)p[0] << 8) | (uint32_t)p[1];
            size_t used = 2;
            uint32_t cp = u;
            if (u >= 0xd800 && u <= 0xdbff) {
                if (inleft < 4) {
                    errno = EINVAL;
                    goto done_err;
                }
                uint32_t v = cd->kind == ENC_UTF16LE
                                 ? (uint32_t)p[2] | ((uint32_t)p[3] << 8)
                                 : ((uint32_t)p[2] << 8) | (uint32_t)p[3];
                if (v < 0xdc00 || v > 0xdfff) {
                    errno = EILSEQ;
                    goto done_err;
                }
                cp = 0x10000 + (((u - 0xd800) << 10) | (v - 0xdc00));
                used = 4;
            } else if (u >= 0xdc00 && u <= 0xdfff) {
                errno = EILSEQ;
                goto done_err;
            }
            if (!emit_utf8(cp, &outp, &outleft)) {
                errno = E2BIG;
                goto done_err;
            }
            inp += used;
            inleft -= used;
        }
        break;
    case ENC_UTF32LE:
    case ENC_UTF32BE:
    case ENC_UTF32:
        if (cd->kind == ENC_UTF32 && cd->first) {
            if (inleft < 4) {
                errno = EINVAL;
                goto done_err;
            }
            const unsigned char *p = (const unsigned char *)inp;
            if (p[0] == 0xff && p[1] == 0xfe && p[2] == 0 && p[3] == 0) {
                inp += 4;
                inleft -= 4;
                cd->kind = ENC_UTF32LE;
            } else if (p[0] == 0 && p[1] == 0 && p[2] == 0xfe &&
                       p[3] == 0xff) {
                inp += 4;
                inleft -= 4;
                cd->kind = ENC_UTF32BE;
            } else {
                cd->kind = ENC_UTF32LE;
            }
            cd->first = false;
        }
        while (inleft > 0) {
            if (inleft < 4) {
                errno = EINVAL;
                goto done_err;
            }
            const unsigned char *p = (const unsigned char *)inp;
            uint32_t cp;
            if (cd->kind == ENC_UTF32LE)
                cp = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                     ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            else
                cp = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                     ((uint32_t)p[2] << 8) | (uint32_t)p[3];
            if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
                errno = EILSEQ;
                goto done_err;
            }
            if (!emit_utf8(cp, &outp, &outleft)) {
                errno = E2BIG;
                goto done_err;
            }
            inp += 4;
            inleft -= 4;
        }
        break;
    case ENC_CODEPAGE: {
        if (inleft == 0)
            break;
        wchar_t *wbuf = (wchar_t *)malloc((inleft + 1) * sizeof(wchar_t));
        if (!wbuf) {
            errno = ENOMEM;
            goto done_err;
        }
        int wlen = 0;
        size_t used = 0;
        for (size_t trylen = inleft; trylen > 0; trylen--) {
            int n = MultiByteToWideChar(cd->cp, MB_ERR_INVALID_CHARS, inp,
                                        (int)trylen, wbuf, (int)trylen);
            if (n > 0) {
                wlen = n;
                used = trylen;
                break;
            }
            if (trylen + 4 <= inleft)
                break;
        }
        if (used == 0) {
            free(wbuf);
            errno = EILSEQ;
            goto done_err;
        }
        if (!emit_wide_utf8(wbuf, wlen, &outp, &outleft)) {
            int e = errno;
            free(wbuf);
            errno = e;
            goto done_err;
        }
        free(wbuf);
        inp += used;
        inleft -= used;
        break;
    }
    }

    *inbuf = inp;
    *inbytesleft = inleft;
    *outbuf = outp;
    *outbytesleft = outleft;
    return 0;

done_err:
    *inbuf = inp;
    *inbytesleft = inleft;
    *outbuf = outp;
    *outbytesleft = outleft;
    return (size_t)-1;
}

int iconv_close(iconv_t cdv) {
    free(cdv);
    return 0;
}
