/*
 * Backstop - runtime safety layer for AI-controlled machines on QNX.
 * Shared types and constants. Portable C11, no OS dependencies.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_TYPES_H
#define BACKSTOP_TYPES_H

#include <stdint.h>

/* Plant state vector: [x, x_dot, theta, theta_dot].
 * x is wheel position (m), theta is body tilt from upright (rad),
 * positive theta leans toward +x. */
#define BS_NX        4
#define BS_IX        0
#define BS_IXD       1
#define BS_ITH       2
#define BS_ITHD      3

#define BS_DT        0.001          /* control period, seconds (1 kHz) */

typedef enum {
    BS_MODE_AI   = 0,               /* AI action reaches the plant */
    BS_MODE_SAFE = 1                /* safe controller action reaches the plant */
} bs_mode_t;

/* Why a tick used the safe action. Order matters: checks run in this order
 * and the first failure is the one recorded. */
typedef enum {
    BS_R_OK       = 0,
    BS_R_DEAD     = 1,              /* AI connection closed / process died */
    BS_R_DEADLINE = 2,              /* deadline pulse beat the action */
    BS_R_RANGE    = 3,              /* not finite or exceeds motor limit */
    BS_R_ENVELOPE = 4,              /* predicted next state not recoverable */
    BS_R_FORCED   = 5,              /* operator forced SAFE via ctl */
    BS_R_REVOKED  = 6,              /* action from a model not allowed to drive:
                                       rolled back, or a third model while
                                       another is on probation */
    BS_R_COUNT
} bs_reason_t;

const char *bs_reason_name(bs_reason_t r);
const char *bs_mode_name(bs_mode_t m);

#endif
