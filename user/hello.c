#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    printf("hello from mlibc, argc %d argv0 %s\n", argc, argv[0]);

    char *p = malloc(100000);
    if (p == NULL)
        return 1;
    memset(p, 'x', 100000);
    p = realloc(p, 200000);
    printf("malloc ok %c\n", p[99999]);
    free(p);

    FILE *f = fopen("/welcome.txt", "r");
    char line[64];
    if (f != NULL && fgets(line, sizeof(line), f) != NULL)
        printf("first line %s", line);
    if (f != NULL)
        fclose(f);

    printf("isatty %d time %lld\n", isatty(1), (long long)time(NULL));
    return 0;
}
