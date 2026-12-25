#ifndef MT_ICONV_H
#define MT_ICONV_H

#include <stddef.h>

#ifdef _WIN32
typedef void *iconv_t;
iconv_t iconv_open(const char *tocode, const char *fromcode);
size_t iconv(iconv_t cd, char **inbuf, size_t *inbytesleft,
             char **outbuf, size_t *outbytesleft);
int iconv_close(iconv_t cd);
#else
#include <iconv.h>
#endif

#endif
