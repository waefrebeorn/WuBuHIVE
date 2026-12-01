/*
 * check_vendored.c -- fail when a consumer's vendored copy of this module drifts.
 *
 * Why this exists: the hive is vendored into the WWW repo (src/core/wb_hive.[ch]) and
 * that copy had silently fallen 194 lines behind, missing clear_with, block growth and
 * validated handles. Nothing failed; it just rotted. This gate makes the canonical repo
 * the one that complains, because that is where the edit happens.
 *
 * This was a POSIX shell script. It is C now for the same reason the rest of the repo is:
 * the gate has to run under cmd.exe on Windows, and on this machine `sh` on PATH is a
 * bundled git sh that the OS refuses to execute ("Access is denied"). A drift gate that
 * only works when you happen to be in the right shell is a drift gate that stops running.
 * SHA-256 is implemented here so the check needs no sha256sum, cut, cmp or coreutils.
 *
 * Consumers: directories that should hold byte-identical copies.
 *   check_vendored /path/to/www/src/core [/path/to/other/src]
 *   WUBU_HIVE_CONSUMERS="/path/a /path/b"  (space separated, used when no arguments)
 * Default is this machine's WWW checkout. A missing consumer is a SKIP (exit 77), never
 * a pass: a gate that reports success because it found nothing to check is a lie.
 *
 * Run from the repository root (make does).
 * Exit: 0 = every found consumer matches, 1 = drift, 77 = nothing to check, 2 = usage/IO.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ---- SHA-256 (FIPS 180-4), self-contained on purpose ---------------------- */

typedef struct {
    unsigned int h[8];
    unsigned long long len;
    unsigned char buf[64];
    size_t have;
} sha256_t;

static const unsigned int K256[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static unsigned int ror(unsigned int x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(sha256_t *s, const unsigned char *p) {
    unsigned int w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (unsigned int)p[i * 4] << 24 | (unsigned int)p[i * 4 + 1] << 16 | (unsigned int)p[i * 4 + 2] << 8 |
               (unsigned int)p[i * 4 + 3];
    for (int i = 16; i < 64; i++) {
        const unsigned int s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const unsigned int s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    unsigned int a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    unsigned int e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        const unsigned int S1 = ror(e, 6) ^ ror(e, 11) ^ ror(e, 25);
        const unsigned int ch = (e & f) ^ (~e & g);
        const unsigned int t1 = h + S1 + ch + K256[i] + w[i];
        const unsigned int S0 = ror(a, 2) ^ ror(a, 13) ^ ror(a, 22);
        const unsigned int mj = (a & b) ^ (a & c) ^ (b & c);
        const unsigned int t2 = S0 + mj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    s->h[0] += a;
    s->h[1] += b;
    s->h[2] += c;
    s->h[3] += d;
    s->h[4] += e;
    s->h[5] += f;
    s->h[6] += g;
    s->h[7] += h;
}

static void sha256_init(sha256_t *s) {
    static const unsigned int iv[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                                       0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->have = 0;
}

static void sha256_update(sha256_t *s, const unsigned char *p, size_t n) {
    s->len += n;
    while (n > 0) {
        const size_t take = (64 - s->have) < n ? (64 - s->have) : n;
        memcpy(s->buf + s->have, p, take);
        s->have += take;
        p += take;
        n -= take;
        if (s->have == 64) {
            sha256_block(s, s->buf);
            s->have = 0;
        }
    }
}

static void sha256_final(sha256_t *s, unsigned char out[32]) {
    const unsigned long long bits = s->len * 8;
    const unsigned char pad = 0x80;
    sha256_update(s, &pad, 1);
    const unsigned char zero = 0;
    while (s->have != 56) sha256_update(s, &zero, 1);
    unsigned char lenbuf[8];
    for (int i = 0; i < 8; i++) lenbuf[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(s, lenbuf, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(s->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(s->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(s->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(s->h[i]);
    }
}

/* Returns 0 on success and fills hex (65 bytes). */
static int sha256_file(const char *path, char *hex) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    sha256_t s;
    sha256_init(&s);
    unsigned char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha256_update(&s, buf, n);
    const int bad = ferror(f);
    fclose(f);
    if (bad) return -1;
    unsigned char d[32];
    sha256_final(&s, d);
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        hex[i * 2] = digits[d[i] >> 4];
        hex[i * 2 + 1] = digits[d[i] & 15];
    }
    hex[64] = '\0';
    return 0;
}

/* ---- the drift check ------------------------------------------------------ */

typedef struct {
    const char *canonical; /* repo-relative */
    const char *vendored;  /* file name inside the consumer directory */
} pair_t;

static const pair_t FILES[] = {{"src/wb_hive.c", "wb_hive.c"}, {"include/wb_hive.h", "wb_hive.h"}};

static int dir_exists(const char *d) {
    /* fopen("<dir>/.") is not a directory test: it fails on Windows outright and
     * proves nothing on POSIX. Ask the filesystem instead. */
#if defined(_WIN32)
    struct _stat st;
    return _stat(d, &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
#else
    struct stat st;
    return stat(d, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static void join(char *out, size_t cap, const char *dir, const char *name) {
    snprintf(out, cap, "%s/%s", dir, name);
}

int main(int argc, char **argv) {
    const char *consumers[64];
    size_t nconsumers = 0;
    int skip_ok = 0;

    if (argc > 1) {
        for (int i = 1; i < argc && nconsumers < 64; i++) {
            if (strcmp(argv[i], "--skip-ok") == 0) {
                /* 77 means "nothing to check". Makefiles cannot branch on exit codes
                 * portably, so the tool decides whether that is acceptable here. */
                skip_ok = 1;
                continue;
            }
            consumers[nconsumers++] = argv[i];
        }
        /* --skip-ok alone still means "use the defaults" */
        if (nconsumers == 0 && !getenv("WUBU_HIVE_CONSUMERS")) {
            const char *home = getenv("HOME");
            if (!home || !*home) home = getenv("USERPROFILE");
            static char defbuf[2048];
            if (home && *home) {
                snprintf(defbuf, sizeof defbuf, "%s/wubuos/src/lua/www/~WuBu~/src/core", home);
                consumers[nconsumers++] = defbuf;
            }
        }
    } else {
        const char *env = getenv("WUBU_HIVE_CONSUMERS");
        static char envbuf[4096];
        if (env && *env) {
            snprintf(envbuf, sizeof envbuf, "%s", env);
            for (char *p = strtok(envbuf, " "); p && nconsumers < 64; p = strtok(NULL, " ")) consumers[nconsumers++] = p;
        } else {
            const char *home = getenv("HOME");
            if (!home || !*home) home = getenv("USERPROFILE");
            static char defbuf[2048];
            if (home && *home) {
                /* the checkout that already rotted once */
                snprintf(defbuf, sizeof defbuf, "%s/wubuos/src/lua/www/~WuBu~/src/core", home);
                consumers[nconsumers++] = defbuf;
            }
        }
    }

    int found = 0, drift = 0;
    for (size_t c = 0; c < nconsumers; c++) {
        const char *dir = consumers[c];
        if (!dir_exists(dir)) continue;
        found = 1;
        for (size_t k = 0; k < sizeof FILES / sizeof FILES[0]; k++) {
            char dst[2048], a[65], b[65];
            join(dst, sizeof dst, dir, FILES[k].vendored);
            if (sha256_file(FILES[k].canonical, a) != 0) {
                fprintf(stderr, "check_vendored: cannot read canonical %s (run from the repo root)\n",
                        FILES[k].canonical);
                return 2;
            }
            if (sha256_file(dst, b) != 0) {
                printf("DRIFT  %s is missing (canonical has it)\n", dst);
                drift = 1;
                continue;
            }
            if (strcmp(a, b) != 0) {
                printf("DRIFT  %s\n", dst);
                printf("       canonical %s\n", a);
                printf("       vendored  %s\n", b);
                printf("       fix: cp %s %s   (then run the consumer's own tests)\n", FILES[k].canonical, dst);
                drift = 1;
            } else {
                printf("ok     %s\n", dst);
            }
        }
    }

    if (!found) {
        printf("SKIP: no consumer directory found");
        if (nconsumers == 0) printf(" (no HOME, or none in WUBU_HIVE_CONSUMERS)");
        printf("\n      set WUBU_HIVE_CONSUMERS to the directories that vendor this module\n");
        return skip_ok ? 0 : 77;
    }
    if (!drift) printf("vendored copies match canonical\n");
    return drift;
}