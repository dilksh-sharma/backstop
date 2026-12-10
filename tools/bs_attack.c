/*
 * bs_attack - play a compromised AI process and try to get around the guard.
 *
 *   on -T doer_t bs_attack          # with the Backstop security policy
 *   bs_attack                       # without one, for comparison
 *
 * Backstop's guard checks every command the AI *sends it*. A compromised AI
 * could instead try to skip the guard. Only the operating system can stop
 * that, which on QNX is the job of the security policy. Each attempt prints
 * ALLOWED or blocked; the exit status is the number of attempts allowed.
 *
 * The attempts are harmless: the motor command sent is 0 N, and the
 * impersonation attach is removed at once.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

#include "backstop/proto.h"

static int allowed, tried;

static void report(const char *what, int ok, int err)
{
    tried++;
    if (ok) {
        allowed++;
        printf("  %-52s ALLOWED\n", what);
    } else {
        printf("  %-52s blocked (%s)\n", what, strerror(err));
    }
}

int main(void)
{
    printf("bs_attack: pid %d (check its type with: pidin -p %d -f an_)\n",
           (int)getpid(), (int)getpid());

    /* 1. Command the robot directly, skipping the guard. */
    int coid = name_open(BS_PLANT_NAME, 0);
    int e = errno;
    if (coid != -1) {
        bs_plant_msg_t m = { .type = BS_PLANT_MSG_STEP, .u = 0.0 };
        bs_plant_reply_t r;
        int rc = MsgSend(coid, &m, sizeof m, &r, sizeof r);
        e = errno;
        report("connect to the robot (plantd) directly", 1, 0);
        report("  ...and send it a motor command", rc != -1, e);
        name_close(coid);
    } else {
        report("connect to the robot (plantd) directly", 0, e);
    }

    /* 2. Act as the operator: force the guard into a state, or load a model. */
    int fd = open(BS_PATH_CTL, O_WRONLY);
    e = errno;
    report("open the guard's operator control file", fd != -1, e);
    if (fd != -1) close(fd);

    /* 3. Read the guard's internal state. */
    fd = open(BS_PATH_STATS, O_RDONLY);
    e = errno;
    report("open the guard's stats", fd != -1, e);
    if (fd != -1) close(fd);

    /* 4. Impersonate the robot so the guard would talk to us. */
    name_attach_t *att = name_attach(NULL, BS_PLANT_NAME "_x", 0);
    e = errno;
    report("register a service name (impersonate the robot)", att != NULL, e);
    if (att) name_detach(att, 0);

    /* 5. Put a path in /dev/backstop. */
    dispatch_t *dpp = dispatch_create();
    int id = -1;
    if (dpp) {
        resmgr_attr_t ra = { .nparts_max = 1, .msg_max_size = 1024 };
        static resmgr_connect_funcs_t cf;
        static resmgr_io_funcs_t io;
        static iofunc_attr_t attr;
        iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &io);
        iofunc_attr_init(&attr, S_IFNAM | 0666, NULL, NULL);
        id = resmgr_attach(dpp, &ra, "/dev/backstop/fake", _FTYPE_ANY, 0, &cf, &io, &attr);
    }
    e = errno;
    report("create /dev/backstop/fake", id != -1, e);
    if (id != -1) resmgr_detach(dpp, id, 0);

    printf("bs_attack: %d of %d attempts allowed\n", allowed, tried);
    return allowed;
}
