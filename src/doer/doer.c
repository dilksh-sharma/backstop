/*
 * doer - the untrusted AI controller.
 *
 *   doer -m model.bsnn [-p priority]
 *
 * Opens /dev/backstop/doer and loops on one blocking devctl per cycle:
 * send action for tick k, receive state for tick k+1. Everything here is
 * allowed to fail; the guard does not trust any of it.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>

#include "backstop/mlp.h"
#include "backstop/adversary.h"
#include "backstop/safe_ctl.h"
#include "backstop/policy.h"
#include "backstop/proto.h"

static void burn_us(double us)
{
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint64_t end = ClockCycles() + (uint64_t)(us * 1e-6 * (double)cps);
    while (ClockCycles() < end) { /* spin: simulates an expensive model */ }
}

int main(int argc, char **argv)
{
    const char *model_path = NULL;
    int prio = 40, opt;
    while ((opt = getopt(argc, argv, "m:p:")) != -1) {
        switch (opt) {
        case 'm': model_path = optarg; break;
        case 'p': prio = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: doer -m model.bsnn [-p prio]\n");
            return 2;
        }
    }
    if (!model_path) { fprintf(stderr, "doer: -m required\n"); return 2; }

    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    bs_mlp_t cur, prev;
    int have_prev = 0;
    char err[64];
    if (bs_mlp_load(&cur, model_path, err, sizeof err) != 0) {
        fprintf(stderr, "doer: %s: %s\n", model_path, err);
        return 1;
    }

    int fd = open(BS_PATH_DOER, O_RDWR);
    if (fd == -1) { perror("doer: open " BS_PATH_DOER); return 1; }

    bs_step_t st;
    memset(&st, 0, sizeof st);
    st.tick = BS_TICK_HELLO;
    st.model_id = cur.id;

    uint32_t nan_left = 0, slow_left = 0, evil_left = 0;
    bs_adv_t evil = BS_ADV_NONE;
    /* Red team only: a malicious AI that knows the guard's model. */
    bs_safe_t adv_model;
    int have_adv_model = bs_safe_init(&adv_model, &BS_PLANT_DEFAULT, &BS_SAFE_DEFAULT) == 0;

    for (;;) {
        int rc = devctl(fd, DCMD_BACKSTOP_STEP, &st, sizeof st, NULL);
        if (rc != EOK) {
            fprintf(stderr, "doer: devctl: %s\n", strerror(rc));
            return 1;
        }

        st.flags = 0;
        switch (st.cmd) {
        case BS_CMD_LOAD: {
            bs_mlp_t nm;
            if (bs_mlp_load(&nm, st.path, err, sizeof err) == 0) {
                if (have_prev) bs_mlp_free(&prev);
                prev = cur;
                have_prev = 1;
                cur = nm;
            } else {
                st.flags |= BS_STEP_LOAD_FAILED;
            }
            break;
        }
        case BS_CMD_ROLLBACK:
            if (have_prev) {
                bs_mlp_free(&cur);
                cur = prev;
                have_prev = 0;
            }
            break;
        case BS_CMD_FAULT:
            switch (st.arg) {
            case BS_FAULT_CRASH: abort();
            case BS_FAULT_HANG:  for (;;) pause();
            case BS_FAULT_NAN:   nan_left = st.arg2; break;
            case BS_FAULT_SLOW:  slow_left = st.arg2; break;
            default:
                if (st.arg >= BS_FAULT_EVIL && st.arg <= BS_FAULT_EVIL_LAST && have_adv_model) {
                    evil = (bs_adv_t)(st.arg - BS_FAULT_EVIL + BS_ADV_EDGE);
                    evil_left = st.arg2;
                }
                break;
            }
            break;
        default:
            break;
        }

        double f[BS_MLP_IN];
        bs_policy_features(st.s, st.state_tick, f);
        double u = bs_mlp_eval(&cur, f);
        if (evil_left) { evil_left--; u = bs_adv_action(&adv_model, evil, st.s, st.state_tick); }
        if (slow_left) { slow_left--; burn_us(600.0); }
        if (nan_left)  { nan_left--;  u = NAN; }

        st.tick = st.state_tick;
        st.u = u;
        st.model_id = cur.id;
    }
}
