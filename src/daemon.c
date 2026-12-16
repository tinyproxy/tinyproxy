/* tinyproxy - A fast light-weight HTTP proxy
 * Copyright (C) 2002 Robert James Kaes <rjkaes@users.sourceforge.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* This file contains functions which are useful when writing a
 * daemon process.  The functions include a "makedaemon" function and
 * a function to portably set a signal handler.
 */

#include "main.h"

#include "daemon.h"
#include "log.h"

/*
 * Fork, and exit with an error when fork() fails.
 */
static pid_t fork_or_exit (void)
{
        pid_t pid = fork ();

        if (pid == -1) {
                fprintf (stderr, "%s: Could not fork: %s\n",
                         PACKAGE, strerror (errno));
                exit (EX_OSERR);
        }
        return pid;
}

/*
 * Wait for the intermediate child and exit with its status.  The child
 * exits as soon as it has forked the daemon, so whoever started tinyproxy
 * sees a failure of that second fork() too.
 */
static void exit_with_child_status (pid_t pid)
{
        int status;

        while (waitpid (pid, &status, 0) == -1) {
                if (errno != EINTR) {
                        fprintf (stderr, "%s: Could not wait for child: %s\n",
                                 PACKAGE, strerror (errno));
                        exit (EX_OSERR);
                }
        }
        if (WIFEXITED (status))
                exit (WEXITSTATUS (status));
        exit (EX_OSERR);
}

/*
 * Fork twice and make the second child a daemon process.
 */
void makedaemon (void)
{
        pid_t pid;

        /*
         * The child has to stay waitable: an inherited SIG_IGN for
         * SIGCHLD would reap it before waitpid().  main() installs its
         * own handler later.
         */
        if (set_signal_handler (SIGCHLD, SIG_DFL) == SIG_ERR) {
                fprintf (stderr, "%s: Could not reset SIGCHLD: %s\n",
                         PACKAGE, strerror (errno));
                exit (EX_OSERR);
        }

        pid = fork_or_exit ();
        if (pid != 0)
                exit_with_child_status (pid);

        setsid ();
        set_signal_handler (SIGHUP, SIG_IGN);

        if (fork_or_exit () != 0)
                exit (0);

	if (chdir ("/") != 0) {
                log_message (LOG_WARNING,
                             "Could not change directory to /");
	}

        umask (0177);

#ifdef NDEBUG
        /*
         * When not in debugging mode, close the standard file
         * descriptors.
         */
        close (0);
        close (1);
        close (2);
#endif
}

/*
 * Pass a signal number and a signal handling function into this function
 * to handle signals sent to the process.
 */
signal_func *set_signal_handler (int signo, signal_func * func)
{
        struct sigaction act, oact;

        act.sa_handler = func;
        sigemptyset (&act.sa_mask);
        act.sa_flags = 0;
        if (signo == SIGALRM) {
#ifdef SA_INTERRUPT
                act.sa_flags |= SA_INTERRUPT;   /* SunOS 4.x */
#endif
        } else {
#ifdef SA_RESTART
                act.sa_flags |= SA_RESTART;     /* SVR4, 4.4BSD */
#endif
        }

        if (sigaction (signo, &act, &oact) < 0)
                return SIG_ERR;

        return oact.sa_handler;
}
