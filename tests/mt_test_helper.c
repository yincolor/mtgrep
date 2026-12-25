#include "mtgrep.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    mt_platform_init();
    if (argc < 2) {
        printf("platform-host\n");
        return 0;
    }
    if (strcmp(argv[1], "echo") == 0) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0)
            fwrite(buf, 1, n, stdout);
        return 0;
    }
    if (strcmp(argv[1], "echo-args") == 0) {
        for (int i = 2; i < argc; i++)
            printf("%s\n", argv[i]);
        return 0;
    }
    if (strcmp(argv[1], "exit") == 0)
        return argc >= 3 ? atoi(argv[2]) : 2;
    if (strcmp(argv[1], "sleep") == 0) {
#ifdef _WIN32
        Sleep(10000);
#else
        sleep(10);
#endif
        return 0;
    }
    if (strcmp(argv[1], "host") == 0) {
        printf("platform-host\n");
        return 0;
    }
    /* Default mode: act as a stdin->stdout filter for --pre (which passes the
     * input path as argv[1]). */
    {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0)
            fwrite(buf, 1, n, stdout);
    }
    return 0;
}
