/*
 * Test program for the pthread interposition library (interpose/ncl_interpose.c).
 * A plain pthread program, run with and without LD_PRELOAD=libncl_interpose.so:
 *   - mutual exclusion: each mutex guards {occupant, counter, checksum, words}; a
 *     thread checks the occupant is 0 on entry and still itself on exit, and the
 *     checksum matches the data; the counters must sum to the acquisitions.
 *     Half the mutexes are static (PTHREAD_MUTEX_INITIALIZER), half initialized.
 *   - nested locking: a quarter of the iterations take two mutexes (in index
 *     order); a fifth spin on pthread_mutex_trylock (as PARSEC's barrier does).
 *   - condition variables: producers and consumers on a bounded queue (two
 *     conds, one mutex); every item must be consumed exactly once.
 *   - a recursive mutex (stays a real pthread mutex under the library).
 *   - a timed wait nobody signals must time out (ETIMEDOUT, after the deadline), and
 *     one broadcast must release every thread waiting at a gate.
 *   - barriers: every round, each thread counts its arrival and waits; after the wait
 *     the count must show every arrival of the round and none past the next. With an
 *     even thread count, a second barrier for half the threads, the first and the second
 *     half alternating by round. One serial thread per episode.
 * Usage: ncl_ip_test [threads] [iters] [mutexes] [items]. Exit 0 = pass.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sched.h>
#include <time.h>

#define MAXL 256
#define W 8
struct guarded {
    volatile int occupant;
    uint64_t counter, checksum, words[W];
} __attribute__((aligned(64)));

static pthread_mutex_t smx[MAXL / 2] = {[0 ... MAXL / 2 - 1] = PTHREAD_MUTEX_INITIALIZER};
static pthread_mutex_t dmx[MAXL / 2];
static struct guarded g[MAXL];
static pthread_mutex_t rmx; /* recursive */
static uint64_t rcount;
static int nthreads = 8, nlocks = 16;
static long iters = 20000, items = 20000;
static volatile long violations;
static uint64_t enters_total; /* sum of every thread's enter() calls */

static pthread_mutex_t *mx(int l) { return l % 2 ? &dmx[l / 2] : &smx[l / 2]; }

static uint64_t sum(const struct guarded *d)
{
    uint64_t h = d->counter * 0x9e3779b97f4a7c15ull;
    for (int i = 0; i < W; i++)
        h = (h ^ d->words[i]) * 0xff51afd7ed558ccdull;
    return h;
}

static uint64_t xs(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static void enter(int l, int me, uint64_t *rng)
{
    struct guarded *d = &g[l];
    if (d->occupant != 0 || d->checksum != sum(d))
        __atomic_fetch_add(&violations, 1, __ATOMIC_RELAXED);
    d->occupant = me;
    d->words[xs(rng) % W] += xs(rng) | 1;
    d->counter++;
    for (volatile int k = 0; k < (int)(xs(rng) % 64); k++)
        ;
    d->checksum = sum(d);
    if (d->occupant != me)
        __atomic_fetch_add(&violations, 1, __ATOMIC_RELAXED);
    d->occupant = 0;
}

static void *worker(void *arg)
{
    const int me = (int)(intptr_t)arg + 1;
    uint64_t n = 0;
    uint64_t rng = 0x9e3779b97f4a7c15ull * (uint64_t)me | 1;
    for (long it = 0; it < iters; it++) {
        int a = (int)(xs(&rng) % (uint64_t)nlocks), b = (int)(xs(&rng) % (uint64_t)nlocks);
        const unsigned r = (unsigned)(xs(&rng) % 20);
        if (r < 5 && a != b) { /* nested, in index order */
            int lo = a < b ? a : b, hi = a < b ? b : a;
            pthread_mutex_lock(mx(lo));
            pthread_mutex_lock(mx(hi));
            enter(lo, me, &rng);
            enter(hi, me, &rng);
            n += 2;
            pthread_mutex_unlock(mx(hi));
            pthread_mutex_unlock(mx(lo));
        } else if (r < 9) { /* trylock spin (PARSEC's barrier) */
            int rv;
            while ((rv = pthread_mutex_trylock(mx(a))) == EBUSY)
                ;
            if (rv)
                __atomic_fetch_add(&violations, 1, __ATOMIC_RELAXED);
            enter(a, me, &rng);
            enter(a, me, &rng);
            n += 2;
            pthread_mutex_unlock(mx(a));
        } else {
            pthread_mutex_lock(mx(a));
            enter(a, me, &rng);
            pthread_mutex_unlock(mx(a));
            n++;
        }
        if (r == 19) {
            pthread_mutex_lock(&rmx);
            pthread_mutex_lock(&rmx);
            rcount++;
            pthread_mutex_unlock(&rmx);
            pthread_mutex_unlock(&rmx);
        }
    }
    __atomic_fetch_add(&enters_total, n, __ATOMIC_RELAXED);
    return NULL;
}

/* Bounded queue: producers and consumers. */
#define QCAP 4
static pthread_mutex_t qm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t not_full = PTHREAD_COND_INITIALIZER, not_empty = PTHREAD_COND_INITIALIZER;
static long q[QCAP], qh, qt, consumed_sum, consumed_n;

static void *producer(void *arg)
{
    long base = (long)(intptr_t)arg * items;
    for (long i = 0; i < items; i++) {
        pthread_mutex_lock(&qm);
        while (qt - qh == QCAP)
            pthread_cond_wait(&not_full, &qm);
        q[qt++ % QCAP] = base + i + 1;
        pthread_cond_signal(&not_empty);
        pthread_mutex_unlock(&qm);
    }
    return NULL;
}

static void *consumer(void *arg)
{
    long n = (long)(intptr_t)arg;
    for (long i = 0; i < n; i++) {
        pthread_mutex_lock(&qm);
        while (qt == qh)
            pthread_cond_wait(&not_empty, &qm);
        consumed_sum += q[qh++ % QCAP];
        consumed_n++;
        pthread_cond_signal(&not_full);
        pthread_mutex_unlock(&qm);
    }
    return NULL;
}

/* Gate: threads wait until open, one broadcast opens it. */
static pthread_mutex_t gm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gc = PTHREAD_COND_INITIALIZER;
static int gate_open, gate_waiting, gate_passed;

static void *gate_waiter(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&gm);
    gate_waiting++;
    while (!gate_open)
        pthread_cond_wait(&gc, &gm);
    gate_passed++;
    pthread_mutex_unlock(&gm);
    return NULL;
}

/* 1 if a 20 ms timed wait without a signal returns ETIMEDOUT no earlier than the deadline. */
static int timedwait_ok(void)
{
    static pthread_cond_t tc = PTHREAD_COND_INITIALIZER;
    struct timespec dl, now;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_nsec += 20000000;
    if (dl.tv_nsec >= 1000000000) {
        dl.tv_sec++;
        dl.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&gm);
    int rc;
    do
        rc = pthread_cond_timedwait(&tc, &gm, &dl);
    while (rc == 0); /* spurious */
    pthread_mutex_unlock(&gm);
    clock_gettime(CLOCK_REALTIME, &now);
    int late = now.tv_sec > dl.tv_sec || (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec);
    return rc == ETIMEDOUT && late;
}

/* Barriers. */
#define BAR_ROUNDS 1000
static pthread_barrier_t bar_all, bar_half;
static long bar_arr, bar_half_arr, bar_serial, bar_half_serial;
static volatile long bar_err;

static void *bar_worker(void *arg)
{
    const long i = (long)(intptr_t)arg, n = nthreads, h = nthreads / 2;
    for (long r = 0; r < BAR_ROUNDS; r++) {
        if (n % 2 == 0 && (i < h) == (r % 2 == 0)) {
            __atomic_fetch_add(&bar_half_arr, 1, __ATOMIC_RELAXED);
            int rc = pthread_barrier_wait(&bar_half);
            long c = __atomic_load_n(&bar_half_arr, __ATOMIC_RELAXED);
            if (c != (r + 1) * h || (rc && rc != PTHREAD_BARRIER_SERIAL_THREAD))
                __atomic_fetch_add(&bar_err, 1, __ATOMIC_RELAXED);
            if (rc == PTHREAD_BARRIER_SERIAL_THREAD)
                __atomic_fetch_add(&bar_half_serial, 1, __ATOMIC_RELAXED);
        }
        __atomic_fetch_add(&bar_arr, 1, __ATOMIC_RELAXED);
        int rc = pthread_barrier_wait(&bar_all);
        long c = __atomic_load_n(&bar_arr, __ATOMIC_RELAXED);
        if (c < (r + 1) * n || c > (r + 2) * n || (rc && rc != PTHREAD_BARRIER_SERIAL_THREAD))
            __atomic_fetch_add(&bar_err, 1, __ATOMIC_RELAXED);
        if (rc == PTHREAD_BARRIER_SERIAL_THREAD)
            __atomic_fetch_add(&bar_serial, 1, __ATOMIC_RELAXED);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc > 1) nthreads = atoi(argv[1]);
    if (argc > 2) iters = atol(argv[2]);
    if (argc > 3) nlocks = atoi(argv[3]);
    if (argc > 4) items = atol(argv[4]);
    if (nlocks < 2 || nlocks > MAXL || nthreads < 2) {
        fprintf(stderr, "usage: %s [threads>=2] [iters] [mutexes 2..%d] [items]\n", argv[0], MAXL);
        return 2;
    }
    for (int i = 0; i < MAXL / 2; i++)
        pthread_mutex_init(&dmx[i], NULL);
    for (int l = 0; l < MAXL; l++)
        g[l].checksum = sum(&g[l]);
    pthread_mutexattr_t ra;
    pthread_mutexattr_init(&ra);
    pthread_mutexattr_settype(&ra, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&rmx, &ra);

    pthread_t th[256];
    for (int i = 0; i < nthreads; i++)
        pthread_create(&th[i], NULL, worker, (void *)(intptr_t)i);
    for (int i = 0; i < nthreads; i++)
        pthread_join(th[i], NULL);

    /* Producers / consumers: half and half. */
    const int np = nthreads / 2, nc = nthreads - np;
    const long total = (long)np * items;
    for (int i = 0; i < np; i++)
        pthread_create(&th[i], NULL, producer, (void *)(intptr_t)i);
    for (int i = 0; i < nc; i++) {
        long n = total / nc + (i < total % nc ? 1 : 0);
        pthread_create(&th[np + i], NULL, consumer, (void *)(intptr_t)n);
    }
    for (int i = 0; i < nthreads; i++)
        pthread_join(th[i], NULL);

    /* Broadcast: every gate waiter must pass after one broadcast. */
    for (int i = 0; i < nthreads; i++)
        pthread_create(&th[i], NULL, gate_waiter, NULL);
    for (;;) {
        pthread_mutex_lock(&gm);
        int w = gate_waiting;
        pthread_mutex_unlock(&gm);
        if (w == nthreads)
            break;
        sched_yield();
    }
    pthread_mutex_lock(&gm);
    gate_open = 1;
    pthread_cond_broadcast(&gc);
    pthread_mutex_unlock(&gm);
    for (int i = 0; i < nthreads; i++)
        pthread_join(th[i], NULL);
    const int timed_ok = timedwait_ok();

    pthread_barrier_init(&bar_all, NULL, (unsigned)nthreads);
    pthread_barrier_init(&bar_half, NULL, (unsigned)(nthreads / 2));
    for (int i = 0; i < nthreads; i++)
        pthread_create(&th[i], NULL, bar_worker, (void *)(intptr_t)i);
    for (int i = 0; i < nthreads; i++)
        pthread_join(th[i], NULL);
    pthread_barrier_destroy(&bar_all);
    pthread_barrier_destroy(&bar_half);
    const int bar_ok = bar_err == 0 && bar_serial == BAR_ROUNDS &&
                       bar_half_serial == (nthreads % 2 ? 0 : BAR_ROUNDS);

    uint64_t counters = 0, bad = 0;
    for (int l = 0; l < nlocks; l++) {
        counters += g[l].counter;
        bad += g[l].checksum != sum(&g[l]);
    }
    const long expect_sum = total * (total + 1) / 2; /* items 1..total */
    int ok = violations == 0 && bad == 0 && counters == enters_total && consumed_n == total &&
             consumed_sum == expect_sum && gate_passed == nthreads && timed_ok && bar_ok;
    printf("ip_test: threads=%d iters=%ld mutexes=%d enters=%llu/%llu violations=%ld bad_checksums=%llu "
           "consumed=%ld/%ld sum_ok=%d recursive=%llu gate=%d/%d timedwait_ok=%d "
           "barrier_errors=%ld serials=%ld/%ld -> %s\n",
           nthreads, iters, nlocks, (unsigned long long)counters, (unsigned long long)enters_total, violations,
           (unsigned long long)bad, consumed_n, total, consumed_sum == expect_sum,
           (unsigned long long)rcount, gate_passed, nthreads, timed_ok,
           (long)bar_err, bar_serial, bar_half_serial, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
