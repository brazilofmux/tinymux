/* Call each function of the JIT library with long and odd arguments, and an
 * output buffer of exactly LBUF_SIZE bytes.  AddressSanitizer ends the process
 * at the first byte written outside of it, so each call has its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define LBUF_SIZE 32768
#define CALLS 120

typedef char *(*wrapper)(char *, const char **, int);
#define F(x) extern char *x(char *, const char **, int);
#include "functions.inc"
#undef F

static const struct { const char *name; wrapper f; } table[] = {
#define F(x) { #x, x },
#include "functions.inc"
};
#define FUNCTIONS ((int)(sizeof(table) / sizeof(table[0])))

static const char *args[40];
static int nFirstOnly, nLong, nArgs;

/* As many whole copies of the pattern as fit. */
static const char *fill(const char *pattern) {
    size_t n = strlen(pattern), used = 0;
    char *s = malloc(LBUF_SIZE);
    while (used + n < LBUF_SIZE) {
        memcpy(s + used, pattern, n);
        used += n;
    }
    s[used] = '\0';
    return s;
}

/* A fixed sequence, so that a failure can be repeated on any machine. */
static unsigned int seed;
static int pick(int n) {
    seed = seed * 1103515245u + 12345u;
    return (int)((seed >> 16) % (unsigned int)n);
}

static int call(int i, const int *id, int n, int quiet) {
    fflush(stdout);
    pid_t pid = fork();
    if (0 == pid) {
        const char *fargs[6];
        if (quiet) {
            close(2);
        }
        alarm(10);
        for (int j = 0; j < n; j++) {
            fargs[j] = strdup(args[id[j]]);
        }
        char *out = malloc(LBUF_SIZE);
        out[0] = '\0';
        table[i].f(out, fargs, n);
        _exit(0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return status;
}

static int check(int i) {
    seed = (unsigned int)i + 1;
    for (int k = 0; k < CALLS; k++) {
        int id[6];
        const int n = 1 + pick(6);
        for (int j = 0; j < n; j++) {
            const int big = (0 == j) ? (pick(4) != 0) : (pick(3) == 0);
            const int from = (0 == j) ? 0 : nFirstOnly;
            id[j] = big ? from + pick(nLong - from) : nLong + pick(nArgs - nLong);
        }
        const int status = call(i, id, n, 1);
        if (0 != status) {
            printf("not ok - %s", table[i].name);
            for (int j = 0; j < n; j++) {
                printf(" {%.12s%s}", args[id[j]], id[j] < nLong ? "..." : "");
            }
            if (WIFSIGNALED(status) && 14 == WTERMSIG(status)) {
                puts(": too slow");
            } else {
                puts("");
                call(i, id, n, 0);
            }
            return 1;
        }
    }
    printf("ok - %s\n", table[i].name);
    return 0;
}

int main(void) {
    static const char *const patterns[] = {
        "\xC3\xA9 ", "\xEF\x98\x81" "a\xEF\x94\x80",
        "a", "a b ", "7 ", "1234567890 ", "9", "<>&\"%["
    };
    /* The first ones are for the first argument only.  Compiled code passes a
     * separator to the library only if it has one byte.
     */
    nFirstOnly = 2;
    static const char *const shorts[] = {
        "", "a", "b", " ", "|", "0", "1", "-5", "2", "20", "7000", "32767",
        "99999999", "-2147483648", "1.5", "abcdef"
    };
    enum { JOBS = 4 };
    for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        args[nArgs++] = fill(patterns[i]);
    }
    nLong = nArgs;
    for (size_t i = 0; i < sizeof(shorts) / sizeof(shorts[0]); i++) {
        args[nArgs++] = shorts[i];
    }
    if (FUNCTIONS < 50) {
        printf("not ok - only %d functions found\n", FUNCTIONS);
        return 1;
    }

    for (int job = 0; job < JOBS; job++) {
        fflush(stdout);
        if (0 == fork()) {
            int failed = 0;
            for (int i = job; i < FUNCTIONS; i += JOBS) {
                failed |= check(i);
            }
            fflush(stdout);
            _exit(failed);
        }
    }
    int failed = 0, status;
    while (0 < wait(&status)) {
        failed |= (0 != status);
    }
    printf("=== softlib bounds: %d functions, %s ===\n", FUNCTIONS,
        failed ? "FAILED" : "none writes outside of its buffer");
    return failed;
}
