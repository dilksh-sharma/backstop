/*
 * bs_load - put the target under CPU load, for the timing-under-load test.
 *
 *   bs_load [-t threads] [-p priority] [-s seconds]
 *
 * Starts `threads` threads that spin at SCHED_FIFO `priority` and stop by
 * themselves after `seconds` (so a load above the shell's priority cannot
 * lock you out). Each thread reports how many loop iterations it ran.
 *
 * Backstop's priorities: guard RT thread 60, AI (doer) 40, everything else
 * 10. A load at 10 competes with ordinary programs; at 50 it starves the AI
 * but not the guard, which is the case the guard exists for.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double seconds = 10.0;
static double t_end;            /* shared: every spinner stops at the same time */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void *spin(void *arg)
{
    volatile uint64_t n = 0;
    while (now_s() < t_end)
        for (int i = 0; i < 10000; i++) n++;
    *(uint64_t *)arg = n;
    return NULL;
}

int main(int argc, char **argv)
{
    int threads = 4, prio = 10, opt;
    while ((opt = getopt(argc, argv, "t:p:s:")) != -1) {
        switch (opt) {
        case 't': threads = atoi(optarg); break;
        case 'p': prio = atoi(optarg); break;
        case 's': seconds = atof(optarg); break;
        default:
            fprintf(stderr, "usage: bs_load [-t threads] [-p priority] [-s seconds]\n");
            return 2;
        }
    }
    if (threads < 1 || threads > 64 || seconds <= 0 || seconds > 600) {
        fprintf(stderr, "bs_load: 1..64 threads, 0..600 s\n");
        return 2;
    }

    /* Create the spinners from above their priority, or the first few would
     * starve this thread before it starts the rest. */
    struct sched_param me = { .sched_priority = prio + 1 };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &me);
    t_end = now_s() + seconds;

    pthread_t th[64];
    uint64_t count[64] = { 0 };
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_FIFO);
    struct sched_param sp = { .sched_priority = prio };
    pthread_attr_setschedparam(&at, &sp);

    for (int i = 0; i < threads; i++) {
        int rc = pthread_create(&th[i], &at, spin, &count[i]);
        if (rc != 0) { fprintf(stderr, "bs_load: pthread_create: %s\n", strerror(rc)); return 1; }
    }
    uint64_t total = 0;
    for (int i = 0; i < threads; i++) { pthread_join(th[i], NULL); total += count[i]; }
    printf("bs_load: %d threads at priority %d for %.1f s, %llu iterations\n",
           threads, prio, seconds, (unsigned long long)total);
    return 0;
}
