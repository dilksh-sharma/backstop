/*
 * The AI's task and its input features. tools/train.py mirrors these
 * formulas exactly; change both together.
 *
 * Task: track a moving position reference while balancing. The safe
 * controller only returns to the middle and stands still, so whenever the robot is following the
 * reference you can see the AI is in control.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_POLICY_H
#define BACKSTOP_POLICY_H

#include <math.h>
#include <stdint.h>
#include "backstop/types.h"
#include "backstop/mlp.h"

#define BS_REF_ERR_CLIP 0.5

static inline double bs_mission_ref(uint64_t tick)
{
    double t = (double)tick * BS_DT;
    return 0.5 * sin(0.4 * t) + 0.2 * sin(0.9 * t);
}

static inline double bs_mission_ref_vel(uint64_t tick)
{
    double t = (double)tick * BS_DT;
    return 0.2 * cos(0.4 * t) + 0.18 * cos(0.9 * t);
}

/* Features are the tracking error state: position and velocity error,
 * tilt, tilt rate. */
static inline void bs_policy_features(const double s[BS_NX], uint64_t tick,
                                      double f[BS_MLP_IN])
{
    double e = s[BS_IX] - bs_mission_ref(tick);
    if (e >  BS_REF_ERR_CLIP) e =  BS_REF_ERR_CLIP;
    if (e < -BS_REF_ERR_CLIP) e = -BS_REF_ERR_CLIP;
    f[0] = e;
    f[1] = s[BS_IXD] - bs_mission_ref_vel(tick);
    f[2] = s[BS_ITH];
    f[3] = s[BS_ITHD];
}

#endif
