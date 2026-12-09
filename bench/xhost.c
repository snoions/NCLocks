/*
 * ncl_xhost: checks to run on several hosts sharing one devdax device, before any
 * lock result from them is trusted (design.md §1; docs/cxl_host.md "Several hosts").
 * One process per host, all started with the same --hosts, --run and test; they meet
 * through the device itself (no network, no shared clock). scripts/ncl_hosts.sh xhost
 * starts them over ssh.
 *
 *   ncl_xhost --dev /dev/daxX.Y --hosts H --me h --run ID [--len BYTES] [--off BYTES]
 *             [--wb clwb|clflushopt]
 *             [--timeout S] TEST [TEST options]
 *
 * Tests:
 *   share [--spots K]     Each host writes a 4 KB pattern (run ID, host, offset) at K
 *                         offsets spread over the whole device (default 16), writes it
 *                         back; after a barrier every host invalidates and checks every
 *                         other host's patterns. Shows the device is shared at the same
 *                         offsets everywhere. OVERWRITES those 4 KB blocks.
 *   sb [-i N] [-d NS] [--weak]
 *                         Store buffering across hosts, the pattern every Dekker-style lock
 *                         relies on (Peterson, Lamport, the bakery): each host stores its
 *                         x = i, writes the line back, mfence, invalidates the others'
 *                         x lines, mfence, loads them (what cached-flush does). Forbidden:
 *                         two hosts that both miss each other's store of round i. Rounds
 *                         are paced through the device; each host waits a random 0..NS ns
 *                         (default 2000) before its store. --weak drops both fences (the
 *                         store may still sit in the store buffer, the invalidates may not
 *                         have completed): a positive control, 00 outcomes are expected
 *                         at least across hosts.
 *   mark [--step BYTES] / find [--step BYTES]
 *                         Which offsets are shared, and with whom, without relying on the
 *                         device: mark writes a signature (run ID, host, offset) in this
 *                         host's 4 KB slot at every --step (default 1 GB) of the whole
 *                         device; after every host has marked (the caller orders the two
 *                         steps, scripts/ncl_hosts.sh map), find reads every slot at every
 *                         step and prints, per range of offsets, whose signature from which
 *                         of their offsets it sees. OVERWRITES 4 KB per host per step.
 *   pingpong [-i N] [--peer P]
 *                         Host 0 and host P (default 1) bounce a counter: round-trip time
 *                         of a cross-host write -> visible.
 *
 * --len: use only the device's first BYTES (default: all of it; share, mark and find
 * stay inside, and the control window's default moves with it). Every test writes only
 * inside the control window at --off (default: the last 64 MB of the used length
 * of the device), except share. Exit status: 0 = passed, 1 = check failed, 2 = usage
 * or setup error, 3 = timeout waiting for the other hosts.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <immintrin.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define LINE 64
#define SLOT 4096          /* one control word per 4 KB: no shared line or prefetch pair */
#define MAXH 16
#define WIN (64ull << 20)  /* control window */

static int use_clwb = 1, H, me, timeout_s = 300;
static uint64_t len_lim = ~0ull; /* --len */
static uint64_t run_tag;   /* 32-bit hash of --run, never 0 */
static char *win;          /* control window mapping */

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void wb(const void *p)
{
    if (use_clwb)
        __asm__ __volatile__("clwb %0" : "+m"(*(volatile char *)p));
    else
        _mm_clflushopt((void *)p);
}
static void inv(const void *p) { _mm_clflushopt((void *)p); }

static _Atomic uint64_t *word(int area, int k) { return (_Atomic uint64_t *)(win + ((size_t)area * MAXH * 2 + (size_t)k) * SLOT); }
enum { A_HELLO, A_X, A_DONE, A_PP };

static void put(_Atomic uint64_t *w, uint64_t v)
{
    atomic_store_explicit(w, v, memory_order_relaxed);
    wb((const void *)w);
    _mm_mfence();
}
static uint64_t get(_Atomic uint64_t *w)
{
    inv((const void *)w);
    _mm_mfence();
    return atomic_load_explicit(w, memory_order_relaxed);
}

static uint64_t hash64(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ull;
    return x ^ (x >> 33);
}

/* Barrier p (p >= 1): every host's hello word = run_tag << 32 | phase. A stale word from
 * another run has another tag and does not count. */
static int barrier(uint32_t p)
{
    put(word(A_HELLO, me), run_tag << 32 | p);
    uint64_t t0 = now_ns(), last = t0;
    for (int o = 0; o < H; o++) {
        for (;;) {
            uint64_t v = get(word(A_HELLO, o));
            if (v >> 32 == run_tag && (uint32_t)v >= p)
                break;
            uint64_t t = now_ns();
            if (t - t0 > (uint64_t)timeout_s * 1000000000ull) {
                fprintf(stderr, "xhost %d: timeout in barrier %u waiting for host %d (sees %#llx)\n",
                        me, p, o, (unsigned long long)v);
                return -1;
            }
            if (t - last > 10000000000ull) {
                fprintf(stderr, "xhost %d: barrier %u still waiting for host %d\n", me, p, o);
                last = t;
            }
            _mm_pause();
        }
    }
    return 0;
}

static int map_dev(const char *dev, uint64_t off_arg, int need_full, int *fd_out, uint64_t *size_out,
                   uint64_t *align_out)
{
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    struct stat sb;
    if (fd < 0 || fstat(fd, &sb) < 0) {
        fprintf(stderr, "xhost: open %s: %s\n", dev, strerror(errno));
        return -1;
    }
    uint64_t size = 0, align = 2ull << 20;
    if (S_ISCHR(sb.st_mode)) {
        char p[128];
        unsigned long long v;
        snprintf(p, sizeof p, "/sys/dev/char/%u:%u/size", major(sb.st_rdev), minor(sb.st_rdev));
        FILE *f = fopen(p, "r");
        if (f && fscanf(f, "%llu", &v) == 1)
            size = v;
        if (f)
            fclose(f);
        snprintf(p, sizeof p, "/sys/dev/char/%u:%u/align", major(sb.st_rdev), minor(sb.st_rdev));
        f = fopen(p, "r");
        if (f && fscanf(f, "%llu", &v) == 1 && v)
            align = v;
        if (f)
            fclose(f);
    } else {
        size = (uint64_t)sb.st_size; /* a plain file: for trying the tool on one host */
        align = 4096;
    }
    if (len_lim < size)
        size = len_lim & ~(align - 1);
    if (size < 2 * WIN) {
        fprintf(stderr, "xhost: %s: size %llu too small or unknown\n", dev, (unsigned long long)size);
        return -1;
    }
    uint64_t off = off_arg != ~0ull ? off_arg : (size - WIN) & ~(align - 1);
    if (off % align || off + WIN > size) {
        fprintf(stderr, "xhost: --off %#llx not %llu-aligned or beyond the device\n",
                (unsigned long long)off, (unsigned long long)align);
        return -1;
    }
    win = mmap(NULL, WIN, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
    if (win == MAP_FAILED) {
        fprintf(stderr, "xhost: mmap %s at %#llx: %s\n", dev, (unsigned long long)off, strerror(errno));
        return -1;
    }
    (void)need_full;
    *fd_out = fd;
    *size_out = size;
    *align_out = align;
    printf("xhost %d/%d: %s size %llu align %llu, control window at %#llx, writeback %s\n", me, H,
           dev, (unsigned long long)size, (unsigned long long)align, (unsigned long long)off,
           use_clwb ? "clwb" : "clflushopt");
    return 0;
}

/* ---- share ------------------------------------------------------------------- */

static int test_share(int fd, uint64_t size, uint64_t align, int spots)
{
    /* Spot k: a 2 MB-aligned (align) block at k/spots of the device, outside the window;
     * host h writes words at + h * SLOT. */
    uint64_t span = size - 2 * WIN;
    char *maps[256];
    uint64_t offs[256], blk = ((uint64_t)H * SLOT + align - 1) & ~(align - 1);
    if (spots < 1 || spots > 256)
        return 2;
    for (int k = 0; k < spots; k++) {
        offs[k] = (span / (uint64_t)spots * (uint64_t)k) & ~(align - 1);
        maps[k] = mmap(NULL, blk, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)offs[k]);
        if (maps[k] == MAP_FAILED) {
            fprintf(stderr, "xhost: mmap spot %#llx: %s\n", (unsigned long long)offs[k], strerror(errno));
            return 2;
        }
    }
    for (int k = 0; k < spots; k++) {
        uint64_t *w = (uint64_t *)(maps[k] + (size_t)me * SLOT);
        for (int i = 0; i < SLOT / 8; i++)
            w[i] = hash64(run_tag << 40 ^ (uint64_t)me << 32 ^ offs[k] ^ (uint64_t)i);
        for (int i = 0; i < SLOT; i += LINE)
            wb((char *)w + i);
    }
    _mm_mfence();
    if (barrier(1) < 0)
        return 3;
    int bad = 0;
    for (int k = 0; k < spots; k++) {
        int bad_k = 0;
        for (int h = 0; h < H; h++) {
            uint64_t *w = (uint64_t *)(maps[k] + (size_t)h * SLOT);
            for (int i = 0; i < SLOT; i += LINE)
                inv((char *)w + i);
            _mm_mfence();
            int miss = 0;
            for (int i = 0; i < SLOT / 8; i++)
                miss += w[i] != hash64(run_tag << 40 ^ (uint64_t)h << 32 ^ offs[k] ^ (uint64_t)i);
            if (miss) {
                printf("share: offset %#14llx: host %d's pattern: %d of %d words wrong\n",
                       (unsigned long long)offs[k], h, miss, SLOT / 8);
                bad_k++;
            }
        }
        bad += bad_k;
    }
    printf("share: %d spots x %d hosts: %s\n", spots, H, bad ? "MISMATCH -> FAIL" : "all patterns seen -> PASS");
    int rc = barrier(2) < 0 ? 3 : bad ? 1 : 0;
    for (int k = 0; k < spots; k++)
        munmap(maps[k], blk);
    return rc;
}

/* ---- sb ---------------------------------------------------------------------- */

static void spin_ns(uint64_t ns)
{
    uint64_t t = now_ns() + ns;
    while (now_ns() < t)
        _mm_pause();
}

static int test_sb(long iters, uint64_t delay_ns, int weak)
{
    /* done word of host h for round i: area A_DONE, slot h*2 + (i & 1): i << 16 | mask of
     * the hosts whose store of round i it saw. A host is at most one round ahead of any
     * other (it waits for everyone's previous round), so two slots never get overwritten
     * before they are read. */
    static uint64_t cnt[MAXH][4]; /* per other host: bit1 = I saw it, bit0 = it saw me */
    uint64_t seed = hash64(run_tag ^ (uint64_t)me * 0x9e3779b97f4a7c15ull ^ now_ns());
    put(word(A_X, me), 0);
    put(word(A_DONE, me * 2), 0);
    put(word(A_DONE, me * 2 + 1), 0);
    if (barrier(1) < 0)
        return 3;
    uint64_t prev_mine = 0, t0 = now_ns();
    for (long i = 1; i <= iters + 1; i++) {
        /* Wait for every host's round i-1, and tally round i-1. */
        for (int o = 0; o < H; o++) {
            if (o == me || i == 1)
                continue;
            uint64_t v, tw = now_ns();
            while (((v = get(word(A_DONE, o * 2 + (int)((i - 1) & 1)))) >> 16) != (uint64_t)(i - 1)) {
                if (now_ns() - tw > (uint64_t)timeout_s * 1000000000ull) {
                    fprintf(stderr, "xhost %d: sb timeout in round %ld waiting for host %d\n", me, i, o);
                    return 3;
                }
                _mm_pause();
            }
            int i_saw = (int)(prev_mine >> o & 1), it_saw = (int)(v >> me & 1);
            cnt[o][i_saw << 1 | it_saw]++;
        }
        if (i > iters)
            break;
        seed = hash64(seed + (uint64_t)i);
        if (delay_ns)
            spin_ns(seed % (delay_ns + 1));
        _Atomic uint64_t *x = word(A_X, me);
        atomic_store_explicit(x, (uint64_t)i, memory_order_relaxed);
        wb((const void *)x);
        if (!weak)
            _mm_mfence(); /* store + writeback before the loads: the fence under test */
        for (int o = 0; o < H; o++)
            if (o != me)
                inv((const void *)word(A_X, o));
        if (!weak)
            _mm_mfence();
        uint64_t mask = 0;
        for (int o = 0; o < H; o++)
            if (o != me && atomic_load_explicit(word(A_X, o), memory_order_relaxed) >= (uint64_t)i)
                mask |= 1ull << o;
        prev_mine = mask;
        put(word(A_DONE, me * 2 + (int)(i & 1)), (uint64_t)i << 16 | mask);
    }
    double secs = (double)(now_ns() - t0) / 1e9;
    uint64_t forbidden = 0;
    printf("sb%s: %ld rounds in %.2f s (%.2f us per round), delay 0..%llu ns\n", weak ? " --weak" : "",
           iters, secs, secs * 1e6 / (double)iters, (unsigned long long)delay_ns);
    printf("sb: host  other  both-saw  only-I-saw  only-it-saw  neither(forbidden)\n");
    for (int o = 0; o < H; o++) {
        if (o == me)
            continue;
        printf("sb: %4d %6d %9llu %11llu %12llu %19llu\n", me, o, (unsigned long long)cnt[o][3],
               (unsigned long long)cnt[o][2], (unsigned long long)cnt[o][1],
               (unsigned long long)cnt[o][0]);
        forbidden += cnt[o][0];
    }
    printf("sb%s: %s\n", weak ? " --weak" : "",
           weak ? (forbidden ? "store buffering observed (expected without the fence)"
                             : "no 00 outcome seen without the fence: the test may not race enough")
                : (forbidden ? "FORBIDDEN outcome observed -> FAIL" : "no forbidden outcome -> PASS"));
    if (barrier(2) < 0)
        return 3;
    return !weak && forbidden ? 1 : 0;
}

/* ---- pingpong ----------------------------------------------------------------- */

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int test_pingpong(long iters, int peer)
{
    if (peer <= 0 || peer >= H) {
        fprintf(stderr, "xhost: --peer %d: want 1..%d\n", peer, H - 1);
        return 2;
    }
    _Atomic uint64_t *ping = word(A_PP, 0), *pong = word(A_PP, 1);
    if (me == 0) {
        put(ping, 0);
        put(pong, 0);
    }
    if (barrier(1) < 0)
        return 3;
    uint64_t *rtt = me == 0 ? malloc(sizeof *rtt * (size_t)iters) : NULL;
    for (long i = 1; i <= iters && (me == 0 || me == peer); i++) {
        uint64_t tag = run_tag << 32 | (uint64_t)i, t = now_ns();
        if (me == 0) {
            put(ping, tag);
            while (get(pong) != tag)
                if (now_ns() - t > (uint64_t)timeout_s * 1000000000ull) {
                    fprintf(stderr, "xhost 0: pingpong timeout in round %ld\n", i);
                    return 3;
                }
            rtt[i - 1] = now_ns() - t;
        } else {
            while (get(ping) != tag)
                if (now_ns() - t > (uint64_t)timeout_s * 1000000000ull) {
                    fprintf(stderr, "xhost %d: pingpong timeout in round %ld\n", me, i);
                    return 3;
                }
            put(pong, tag);
        }
    }
    if (me == 0) {
        qsort(rtt, (size_t)iters, sizeof *rtt, cmp_u64);
        printf("pingpong 0<->%d: %ld round trips, RTT min %.2f median %.2f p99 %.2f max %.2f us "
               "(one-way ~ median/2)\n", peer, iters, rtt[0] / 1e3, rtt[iters / 2] / 1e3,
               rtt[iters * 99 / 100] / 1e3, rtt[iters - 1] / 1e3);
        free(rtt);
    }
    return barrier(2) < 0 ? 3 : 0;
}


/* ---- mark / find ---------------------------------------------------------------- */

static char *map_whole(int fd, uint64_t size)
{
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "xhost: mmap the whole device: %s\n", strerror(errno));
        return NULL;
    }
    return p;
}

static uint64_t sig_check(uint64_t w0) { return hash64(w0 ^ 0x6e636c6d6170ull); }

static int test_mark(int fd, uint64_t size, uint64_t step)
{
    char *dev = map_whole(fd, size);
    if (!dev)
        return 2;
    uint64_t n = 0;
    for (uint64_t off = 0; off + MAXH * SLOT <= size; off += step, n++) {
        uint64_t *w = (uint64_t *)(dev + off + (size_t)me * SLOT);
        w[0] = run_tag << 32 | (uint64_t)me << 24 | (off / step & 0xffffff);
        w[1] = sig_check(w[0]);
        wb(w);
    }
    _mm_mfence();
    printf("mark: host %d marked %llu offsets, step %llu\n", me, (unsigned long long)n,
           (unsigned long long)step);
    return 0;
}

static int test_find(int fd, uint64_t size, uint64_t step)
{
    char *dev = map_whole(fd, size);
    if (!dev)
        return 2;
    /* Per offset: for each slot h, the writer's offset index seen there (-1: none of
     * this run). A range is printed while every slot's delta (seen - here) stays. */
    uint64_t n = 0, range_lo = 0;
    long long prev[MAXH], cur[MAXH];
    int have_prev = 0;
    for (uint64_t off = 0;; off += step, n++) {
        int end = off + MAXH * SLOT > size;
        if (!end) {
            for (int h = 0; h < H; h++) {
                uint64_t *w = (uint64_t *)(dev + off + (size_t)h * SLOT);
                inv(w);
                _mm_mfence();
                uint64_t w0 = w[0], w1 = w[1];
                cur[h] = w0 >> 32 == run_tag && (int)(w0 >> 24 & 0xff) == h && w1 == sig_check(w0)
                             ? (long long)(w0 & 0xffffff) - (long long)(n & 0xffffff) : LLONG_MIN;
            }
        }
        int same = have_prev && !end;
        for (int h = 0; same && h < H; h++)
            same = cur[h] == prev[h];
        if (have_prev && !same) {
            printf("find: host %d, step %llu-%llu:", me, (unsigned long long)range_lo,
                   (unsigned long long)(n - 1));
            for (int h = 0; h < H; h++) {
                if (prev[h] == LLONG_MIN)
                    printf("  h%d -", h);
                else if (prev[h] == 0)
                    printf("  h%d same", h);
                else
                    printf("  h%d %+lld", h, prev[h]);
            }
            printf("\n");
        }
        if (end)
            break;
        if (!same) {
            range_lo = n;
            memcpy(prev, cur, sizeof cur);
            have_prev = 1;
        }
    }
    printf("find: steps are %llu bytes; 'same' = that host's mark for this offset, '+k' = its "
           "mark for k steps further, '-' = none\n", (unsigned long long)step);
    return 0;
}

/* ---- main --------------------------------------------------------------------- */

static void usage(void)
{
    fprintf(stderr, "usage: ncl_xhost --dev DEV --hosts H --me h --run ID [--len BYTES] [--off BYTES] [--wb clwb|clflushopt]\n"
                    "                 [--timeout S] share [--spots K] | sb [-i N] [-d NS] [--weak] |\n"
                    "                 mark|find [--step BYTES] |\n"
                    "                 pingpong [-i N] [--peer P]\n");
}

int main(int argc, char **argv)
{
    const char *dev = NULL, *run = NULL, *test = NULL;
    uint64_t off = ~0ull;
    long iters = -1;
    long long delay = 2000;
    int spots = 16, weak = 0, peer = 1;
    uint64_t step = 1ull << 30;
    me = -1;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
#define VAL() (i + 1 < argc ? argv[++i] : (usage(), exit(2), ""))
        if (!strcmp(a, "--dev")) dev = VAL();
        else if (!strcmp(a, "--hosts")) H = atoi(VAL());
        else if (!strcmp(a, "--me")) me = atoi(VAL());
        else if (!strcmp(a, "--run")) run = VAL();
        else if (!strcmp(a, "--off")) off = strtoull(VAL(), NULL, 0);
        else if (!strcmp(a, "--timeout")) timeout_s = atoi(VAL());
        else if (!strcmp(a, "--wb")) {
            const char *w = VAL();
            if (!strcmp(w, "clwb")) use_clwb = 1;
            else if (!strcmp(w, "clflushopt")) use_clwb = 0;
            else { usage(); return 2; }
        }
        else if (!strcmp(a, "--spots")) spots = atoi(VAL());
        else if (!strcmp(a, "-i")) iters = atol(VAL());
        else if (!strcmp(a, "-d")) delay = atoll(VAL());
        else if (!strcmp(a, "--weak")) weak = 1;
        else if (!strcmp(a, "--peer")) peer = atoi(VAL());
        else if (!strcmp(a, "--step")) step = strtoull(VAL(), NULL, 0);
        else if (!strcmp(a, "--len")) len_lim = strtoull(VAL(), NULL, 0);
        else if (!test && (!strcmp(a, "share") || !strcmp(a, "sb") || !strcmp(a, "pingpong") ||
                           !strcmp(a, "mark") || !strcmp(a, "find"))) test = a;
        else { usage(); return 2; }
    }
    if (!dev || !run || !test || H < 2 || H > MAXH || me < 0 || me >= H || delay < 0 || timeout_s < 1) {
        usage();
        return 2;
    }
    if (use_clwb) {
        unsigned a, b, c, d;
        __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
        if (!(b >> 24 & 1)) {
            fprintf(stderr, "xhost: this CPU has no clwb; use --wb clflushopt\n");
            return 2;
        }
    }
    run_tag = hash64((uint64_t)strlen(run) * 31);
    for (const char *p = run; *p; p++)
        run_tag = hash64(run_tag ^ (uint8_t)*p);
    run_tag = (run_tag & 0xffffffffull) | 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    int fd;
    uint64_t size, align;
    if (map_dev(dev, off, 0, &fd, &size, &align) < 0)
        return 2;
    if (!strcmp(test, "mark") || !strcmp(test, "find")) {
        if (step < MAXH * SLOT || step % SLOT) {
            fprintf(stderr, "xhost: --step must be a multiple of 4096, >= %d\n", MAXH * SLOT);
            return 2;
        }
        return !strcmp(test, "mark") ? test_mark(fd, size, step) : test_find(fd, size, step);
    }
    if (!strcmp(test, "share"))
        return test_share(fd, size, align, spots);
    if (!strcmp(test, "sb"))
        return test_sb(iters > 0 ? iters : 1000000, (uint64_t)delay, weak);
    return test_pingpong(iters > 0 ? iters : 100000, peer);
}
