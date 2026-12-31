/* tinyproxy - A fast light-weight HTTP proxy
 * Copyright (C) 1998 Steven Young <sdyoung@miranda.org>
 * Copyright (C) 1999 Robert James Kaes <rjkaes@users.sourceforge.net>
 * Copyright (C) 2009 Michael Adam <obnox@samba.org>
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

/* Logs the various messages which tinyproxy produces to either a log file
 * or the syslog daemon. Not much to it...
 */

#include "main.h"

#include "heap.h"
#include "log.h"
#include "utils.h"
#include "sblist.h"
#include "conf.h"
#include <pthread.h>

static const char *syslog_level[] = {
        NULL,
        NULL,
        "CRITICAL",
        "ERROR",
        "WARNING",
        "NOTICE",
        "INFO",
        "DEBUG",
        "CONNECT"
};

#define TIME_LENGTH 16
#define STRING_LENGTH 800

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Global file descriptor for the log file
 */
int log_file_fd = -1;

/*
 * Store the log level setting.
 */
static int log_level = LOG_INFO;
static int log_using_syslog;

/*
 * Hold a listing of log messages which need to be sent once the log
 * file has been established.
 * The key is the actual messages (already filled in full), and the value
 * is the log level.
 */
static sblist *log_message_storage;

static unsigned int logging_initialized = FALSE;     /* boolean */

static void write_stderr (const char *message)
{
        size_t len = strlen (message);
        size_t written = 0;

        while (written < len) {
                ssize_t ret = write (STDERR_FILENO, message + written,
                                     len - written);
                if (ret < 0 && errno == EINTR)
                        continue;
                if (ret <= 0)
                        return;
                written += ret;
        }
}

/*
 * Open the log file and store the file descriptor in a global location.
 */
static int open_log_file_locked (const char *log_file_name)
{
        if (log_file_name == NULL) {
                log_file_fd = fileno(stdout);
        } else {
                log_file_fd = create_file_safely (log_file_name, FALSE);
        }
        return log_file_fd;
}

/*
 * Close the log file
 */
static void close_log_file_locked (void)
{
        if (log_file_fd < 0 || log_file_fd == fileno(stdout)) {
                return;
        }

        close (log_file_fd);
        log_file_fd = -1;
}

/*
 * Set the log level for writing to the log file.
 */
void set_log_level (int level)
{
        pthread_mutex_lock (&log_mutex);
        log_level = level;
        pthread_mutex_unlock (&log_mutex);
}

/*
 * This routine logs messages to either the log file or the syslog function.
 */
void log_message (int level, const char *fmt, ...)
{
        va_list args;
        struct timespec nowtime;
        struct tm tm_buf;

        char time_string[TIME_LENGTH];
        char str[STRING_LENGTH];
        ssize_t ret;
        int write_failed = 0, write_errno = 0;

        pthread_mutex_lock (&log_mutex);
#ifdef NDEBUG
        /* Release builds filter messages below the configured log level. */
        if (log_level == LOG_CONN) {
                if (level == LOG_INFO)
                        goto out;
        } else if (log_level == LOG_INFO) {
                if (level > LOG_INFO && level != LOG_CONN)
                        goto out;
        } else if (level > log_level)
                goto out;
#endif

        if (log_using_syslog && level == LOG_CONN)
                level = LOG_INFO;

        va_start (args, fmt);

        /*
         * If the config file hasn't been processed, then we need to store
         * the messages for later processing.
         */
        if (!logging_initialized) {
                char *entry_buffer;

                if (!log_message_storage) {
                        log_message_storage = sblist_new (sizeof(char*), 64);
                        if (!log_message_storage)
                                goto va_out;
                }

                vsnprintf (str, STRING_LENGTH, fmt, args);

                entry_buffer = (char *) safemalloc (strlen (str) + 6);
                if (!entry_buffer)
                        goto va_out;

                sprintf (entry_buffer, "%d %s", level, str);
                if(!sblist_add (log_message_storage, &entry_buffer))
                        safefree (entry_buffer);
                goto va_out;
        }

        if (log_using_syslog) {
                vsnprintf (str, STRING_LENGTH, fmt, args);
                syslog (level, "%s", str);
        } else {
                char *p;

                clock_gettime(CLOCK_REALTIME, &nowtime);
                /* Format is month day hour:minute:second (24 time) */
                strftime (time_string, TIME_LENGTH, "%b %d %H:%M:%S",
                          localtime_r (&nowtime.tv_sec, &tm_buf));

                snprintf (str, STRING_LENGTH, "%-9s %s.%03lu [%ld]: ",
                          syslog_level[level], time_string,
                          (unsigned long) nowtime.tv_nsec/1000000ul,
                          (long int) getpid ());

                /*
                 * Overwrite the '\0' and leave room for a trailing '\n'
                 * be added next.
                 */
                p = str + strlen(str);
                vsnprintf (p, STRING_LENGTH - strlen(str) - 1, fmt, args);

                p = str + strlen(str);
                *p = '\n';
                *(p+1) = '\0';

                if (log_file_fd < 0) {
                        write_failed = 1;
                        write_errno = EBADF;
                } else {
                        ret = write (log_file_fd, str, strlen (str));
                        if (ret == -1) {
                                write_failed = 1;
                                write_errno = errno;
                        } else {
                                fsync (log_file_fd);
                        }
                }

                if (write_failed) {
                        log_using_syslog = TRUE;
                        openlog ("tinyproxy", LOG_PID, LOG_USER);
                }
        }

va_out:
        va_end (args);
out:
        pthread_mutex_unlock (&log_mutex);
        if (write_failed) {
                char message[STRING_LENGTH];

                snprintf (message, sizeof (message),
                          "tinyproxy: ERROR: Could not write to log file: %s. "
                          "Falling back to syslog logging.\n",
                          strerror (write_errno));
                write_stderr (message);
        }
}

/*
 * This needs to send any stored log messages.
 */
static void send_stored_logs (sblist *messages)
{
        char **string;
        char *ptr;
        int level;
        size_t i;

        if (messages == NULL)
                return;

        log_message (LOG_DEBUG, "sending stored logs");

        for (i = 0; i < sblist_getsize (messages); ++i) {
                string = sblist_get (messages, i);
                if (!string || !*string) continue;

                ptr = strchr (*string, ' ') + 1;
                level = atoi (*string);

                log_message (level, "%s", ptr);
                safefree(*string);
        }

        sblist_free (messages);

        log_message (LOG_DEBUG, "done sending stored logs");
}

/**
 * Initialize the logging subsystem, based on the configuration.
 */
int setup_logging (struct config_s *conf)
{
        sblist *messages;
        int log_open_errno = 0;
        char error_message[STRING_LENGTH];

        error_message[0] = '\0';
        pthread_mutex_lock (&log_mutex);
        if (logging_initialized) {
                if (log_using_syslog)
                        closelog ();
                else
                        close_log_file_locked ();
        }

        log_using_syslog = conf->syslog;
        if (!log_using_syslog &&
            open_log_file_locked (conf->logf_name) < 0) {
                log_open_errno = errno;
                log_using_syslog = TRUE;
                snprintf (error_message, sizeof (error_message),
                          "tinyproxy: ERROR: Could not create log file: %s. "
                          "Falling back to syslog logging.\n",
                          strerror (log_open_errno));
        }

        if (log_using_syslog)
                openlog ("tinyproxy", LOG_PID, LOG_USER);

        logging_initialized = TRUE;
        messages = log_message_storage;
        log_message_storage = NULL;
        pthread_mutex_unlock (&log_mutex);

        send_stored_logs (messages);
        if (error_message[0])
                write_stderr (error_message);
        return 0;
}

/**
 * Stop the logging subsystem.
 */
static void shutdown_logging_locked (void)
{
        if (!logging_initialized) {
                return;
        }

        if (log_using_syslog) {
                closelog ();
        } else {
                close_log_file_locked ();
        }

        logging_initialized = FALSE;
}

void shutdown_logging (void)
{
        pthread_mutex_lock (&log_mutex);
        shutdown_logging_locked ();
        pthread_mutex_unlock (&log_mutex);
}
