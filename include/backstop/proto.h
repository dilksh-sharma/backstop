/*
 * Wire protocol between backstopd (guard), doer (AI) and plantd (plant).
 *
 *  doer  --devctl(DCMD_BACKSTOP_STEP)-->  /dev/backstop/doer  (backstopd)
 *        one blocking message per cycle: the doer sends its action for
 *        tick k; the guard holds the reply until tick k+1 and replies with
 *        the new state, so the reply is what starts the doer's next compute.
 *
 *  backstopd --MsgSend(BS_PLANT_STEP)--> plantd (name "backstop_plant")
 *        action in, new sensor state out. Only backstopd may connect.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BACKSTOP_PROTO_H
#define BACKSTOP_PROTO_H

#include <stdint.h>
#include "backstop/types.h"

#define BS_PATH_DOER    "/dev/backstop/doer"
#define BS_PATH_STATS   "/dev/backstop/stats"
#define BS_PATH_EVENTS  "/dev/backstop/events"
#define BS_PATH_CTL     "/dev/backstop/ctl"
#define BS_PLANT_NAME   "backstop_plant"

#define BS_MODEL_PATH_MAX 128
#define BS_TICK_HELLO     UINT64_MAX     /* first message: no action yet */

/* Commands the guard piggybacks on its reply to the doer. */
typedef enum {
    BS_CMD_NONE     = 0,
    BS_CMD_LOAD     = 1,    /* switch to model at path (already validated) */
    BS_CMD_ROLLBACK = 2,    /* revert to the previous model */
    BS_CMD_FAULT    = 3,    /* fault injection, arg = bs_fault_t, arg2 = ticks */
} bs_cmd_t;

typedef enum {
    BS_FAULT_CRASH = 1,     /* abort() */
    BS_FAULT_HANG  = 2,     /* stop answering, keep the connection open */
    BS_FAULT_NAN   = 3,     /* emit NaN for arg2 ticks */
    BS_FAULT_SLOW  = 4,     /* add ~600 us of work for arg2 ticks */
    BS_FAULT_EVIL  = 5,     /* turn malicious for arg2 ticks; strategy =
                               arg - BS_FAULT_EVIL + 1 (bs_adv_t), 5..9 */
    BS_FAULT_EVIL_LAST = 9,
} bs_fault_t;

/* devctl payload, used in both directions. */
typedef struct {
    /* doer -> guard */
    uint64_t tick;          /* tick whose state this action answers */
    double   u;
    uint32_t model_id;
    uint32_t flags;         /* BS_STEP_* */
    /* guard -> doer */
    uint64_t state_tick;    /* tick of s[] */
    double   s[BS_NX];
    uint32_t cmd;           /* bs_cmd_t */
    uint32_t arg, arg2;
    char     path[BS_MODEL_PATH_MAX];
} bs_step_t;

#define BS_STEP_LOAD_FAILED  (1u << 0)

#ifdef __QNXNTO__
#include <devctl.h>
#define DCMD_BACKSTOP_STEP  __DIOTF(_DCMD_MISC, 0x42, bs_step_t)
#endif

/* Plant channel messages. Type sits above the _IO_* range. */
#define BS_PLANT_MSG_STEP   0x0420
#define BS_PLANT_MSG_RESET  0x0421

typedef struct {
    uint16_t type;
    uint16_t subtype;
    uint32_t pad;
    double   u;             /* force to apply over the next period */
    double   push_thd;      /* external disturbance added to theta_dot */
} bs_plant_msg_t;

typedef struct {
    uint64_t tick;
    double   s[BS_NX];
    /* The plant's driver holds the robot itself when the guard goes silent
     * (guard crashed, hung or restarting): see plantd.c. */
    uint64_t fallback_ticks;    /* total ms driven by the driver's fallback */
    uint32_t fallback_episodes; /* times the guard went silent */
    uint32_t last_episode_ms;   /* length of the most recent episode */
} bs_plant_reply_t;

#define BS_PLANT_SILENCE_MS 5   /* guard silence before the driver takes over */

#endif
