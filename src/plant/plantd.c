/*
 * plantd - simulated two-wheeled balancing robot and its motor driver.
 *
 * While the guard is alive the plant runs in lockstep with it: every
 * BS_PLANT_MSG_STEP integrates the dynamics over one control period with the
 * commanded force and replies with the new sensor state, so the guard's
 * 1 kHz timer is the robot's clock.
 *
 * Who guards the guard: if no command arrives for BS_PLANT_SILENCE_MS (the
 * guard crashed, hung or is being restarted), the robot does not freeze. Time
 * keeps running: the motor holds the last command for the silent period, then
 * the driver's own last-line stabiliser (the same LQR the guard uses as its
 * safe controller, synthesised here independently) drives the robot every
 * millisecond until a guard commands it again. Silence is detected with
 * TimerTimeout() on MsgReceive(), so a guard that hangs is caught exactly
 * like one that died.
 *
 * Only one process commands the plant: the first one to send a step. When
 * that connection closes (the guard died), the kernel's disconnect pulse
 * frees the plant for the restarted guard. A QNX security policy
 * (policy/backstop.secpol) additionally restricts who may connect at all.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "backstop/plant_model.h"
#include "backstop/proto.h"
#include "backstop/safe_ctl.h"

typedef union {
    uint16_t          type;
    struct _pulse     pulse;
    bs_plant_msg_t    m;
} msg_u;

static double s[BS_NX] = { 0.0, 0.0, 0.02, 0.0 };
static uint64_t tick;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void step(double u)
{
    if (!isfinite(u)) u = 0.0;          /* a dead motor, not a crash */
    if (u >  BS_PLANT_DEFAULT.u_max) u =  BS_PLANT_DEFAULT.u_max;
    if (u < -BS_PLANT_DEFAULT.u_max) u = -BS_PLANT_DEFAULT.u_max;
    bs_plant_step(&BS_PLANT_DEFAULT, s, u, BS_DT);
    /* the robot lies on the floor rather than spinning forever */
    if (s[BS_ITH] >  1.4) { s[BS_ITH] =  1.4; s[BS_ITHD] = 0.0; }
    if (s[BS_ITH] < -1.4) { s[BS_ITH] = -1.4; s[BS_ITHD] = 0.0; }
    tick++;
}

int main(int argc, char **argv)
{
    int verbose = (argc > 1 && strcmp(argv[1], "-v") == 0);
    pid_t owner = -1;
    int owner_scoid = -1;
    int active = 0;             /* a guard has commanded the plant */
    int fallback = 0;           /* the driver is holding the robot */
    double last_u = 0.0;
    uint64_t fb_ticks = 0, ep_ticks = 0;
    uint32_t fb_episodes = 0, last_ep_ms = 0;
    uint64_t t_step = 0;        /* wall time of the last physics step */

    bs_safe_t safe;
    if (bs_safe_init(&safe, &BS_PLANT_DEFAULT, &BS_SAFE_DEFAULT) != 0) {
        fprintf(stderr, "plantd: safe controller synthesis failed\n");
        return 1;
    }

    name_attach_t *att = name_attach(NULL, BS_PLANT_NAME, 0);
    if (!att) { perror("plantd: name_attach"); return 1; }
    if (verbose) printf("plantd: serving /dev/name/local/%s\n", BS_PLANT_NAME);

    for (;;) {
        msg_u msg;
        struct _msg_info info;
        if (active) {
            uint64_t ns = fallback ? 1000000ull : BS_PLANT_SILENCE_MS * 1000000ull;
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, NULL, &ns, NULL);
        }
        int rcvid = MsgReceive(att->chid, &msg, sizeof msg, &info);
        if (rcvid == -1) {
            if (errno != ETIMEDOUT) { perror("plantd: MsgReceive"); continue; }
            /* Physics follows the wall clock while the guard is silent: one
             * 1 ms step per millisecond that really passed, however late the
             * timer woke us (under a VM it can be several ms). */
            uint64_t now = now_ns(), n = (now - t_step) / 1000000ull;
            if (!fallback) {
                /* The motor kept applying the last command while we waited. */
                for (uint64_t i = 0; i < n; i++) step(last_u);
                fallback = 1;
                fb_episodes++;
                ep_ticks = n;
                fprintf(stderr, "plantd: tick %llu: no command for %llu ms, driver fallback on\n",
                        (unsigned long long)tick, (unsigned long long)n);
            } else {
                for (uint64_t i = 0; i < n; i++) {
                    last_u = bs_safe_action(&safe, s);
                    step(last_u);
                }
                ep_ticks += n;
                fb_ticks += n;
            }
            t_step += n * 1000000ull;
            continue;
        }

        if (rcvid == 0) {
            if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                if (msg.pulse.scoid == owner_scoid) {
                    owner = -1;
                    owner_scoid = -1;
                    fprintf(stderr, "plantd: tick %llu: commanding guard disconnected\n",
                            (unsigned long long)tick);
                }
                ConnectDetach(msg.pulse.scoid);
            }
            continue;
        }

        /* name_open() sends an _IO_CONNECT; accept it. */
        if (msg.type == _IO_CONNECT) {
            MsgReply(rcvid, EOK, NULL, 0);
            continue;
        }
        if (msg.type > _IO_BASE && msg.type <= _IO_MAX) {
            MsgError(rcvid, ENOSYS);
            continue;
        }

        if (owner == -1) { owner = info.pid; owner_scoid = info.scoid; }
        if (info.pid != owner) { MsgError(rcvid, EPERM); continue; }

        if (fallback) {
            fallback = 0;
            last_ep_ms = (uint32_t)ep_ticks;
            fprintf(stderr, "plantd: tick %llu: guard back after %u ms, driver fallback off\n",
                    (unsigned long long)tick, last_ep_ms);
        }
        active = 1;

        t_step = now_ns();
        bs_plant_reply_t r;
        memset(&r, 0, sizeof r);
        switch (msg.type) {
        case BS_PLANT_MSG_STEP:
            if (isfinite(msg.m.push_thd)) s[BS_ITHD] += msg.m.push_thd;
            last_u = msg.m.u;
            step(last_u);
            break;
        case BS_PLANT_MSG_RESET:
            memset(s, 0, sizeof s);
            s[BS_ITH] = 0.02;
            last_u = 0.0;
            break;
        default:
            MsgError(rcvid, ENOSYS);
            continue;
        }
        r.tick = tick;
        memcpy(r.s, s, sizeof r.s);
        r.fallback_ticks = fb_ticks;
        r.fallback_episodes = fb_episodes;
        r.last_episode_ms = last_ep_ms;
        MsgReply(rcvid, EOK, &r, sizeof r);
    }
}
