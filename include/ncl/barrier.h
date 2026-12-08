/*
 * Barriers on non-coherent memory (no cross-node atomics, no cross-node futex). Not
 * model-checked. Design §3.8.
 *
 * Shared state: per barrier, two scan-region lines per node (cfg.nbarriers;
 * ncl_barrier_line), one for even and one for odd episodes. Node n's line of parity
 * e & 1 holds (e << 32) | (arrivals of node n's threads in episode e); only node n
 * writes it (one 8-byte store, serialized within the node).
 *
 *   arrive: read all 2N lines; the current episode is the highest tag E seen, or E + 1
 *           if E's arrivals already reach count. Own line of parity e & 1 = (e, +1).
 *   wait:   until the arrivals tagged e in the parity-(e & 1) lines reach count.
 *
 * Why two lines: episode e + 2 cannot start before every thread of e has arrived in
 * e + 1, i.e. has left e, so a parity line keeps episode e's count as long as anyone
 * still waits in e (no reset, no early pass from an older episode's count). Why the
 * read at arrival: a node none of whose threads took part in an episode never saw it
 * complete; the device says which episode is current. That relies on the usual
 * barrier use: a thread arrives in episode e + 1 only after episode e completed for
 * it (it passed e, or it is a new thread that arrives after the episode's last one).
 *
 * The serial thread (PTHREAD_BARRIER_SERIAL_THREAD): the first arriver of episode e on
 * the lowest-numbered node with arrivals in e (read from the lines that completed e).
 *
 * Waiting: per node and barrier one waiter polls the device (spin, then
 * ncl_cond_poll_us sleeps); the others sleep on a node-local futex.
 * Episode tags are 32 bits (wrap after 2^32 episodes is not handled). Data written
 * before the barrier is NOT written back or invalidated: the barrier orders only its own
 * state (pair it with a lock's data maintenance, or keep the data coherent).
 */
#ifndef NCL_BARRIER_H
#define NCL_BARRIER_H

#include <stdint.h>

#include "ncl/lock.h"

/* DEBUG, UNSAFE (must FAIL ncl_stress --barrier): 1 = the wait counts the parity line's
 * arrivals whatever their episode (an older episode's count passes it early), 2 = the
 * arrival trusts the node's own idea of the current episode (no device read: a node that
 * skipped an episode joins a finished one; --barrier alt), 4 = arrivals stay node-local
 * (no device store: other nodes never complete). */
extern int ncl_debug_barrier;

/* Wait until count threads (over all nodes) have called it for barrier b in this episode.
 * Returns 1 in exactly one thread per episode (the serial thread), else 0. */
int ncl_barrier_wait(struct ncl_thread *t, int b, unsigned count);

struct ncl_barrier_stats {
    uint64_t waits;     /* ncl_barrier_wait calls */
    uint64_t serials;   /* ...that returned 1 */
    uint64_t catchups;  /* arrivals that moved the node to a later episode (it skipped one) */
    uint64_t polls;     /* batched reads of the episode's lines while waiting */
    uint64_t sleeps;    /* futex waits */
};
/* Sum over the nodes of this process. */
void ncl_barrier_stats(struct ncl_barrier_stats *out);

#endif
