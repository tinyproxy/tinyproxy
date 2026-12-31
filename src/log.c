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

/*
 * Hold a listing of log messages which need to be sent once the log
 * file has been established.
 * The key is the actual messages (already filled in full), and the value
 * is the log level.
 */
static sblist *log_message_storage;

static unsigned int logging_initialized = FALSE;     /* boolean */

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

static void log_message_locked (int level, const char *fmt, ...);

/*
 * The caller must hold log_mutex.
 */
static void log_message_v_locked (int level, const char *fmt, va_list args)
{
        struct timespec nowtime;
        struct tm tm_buf;

        char time_string[TIME_LENGTH];
        char str[STRING_LENGTH];

        ssize_t ret;

#ifdef NDEBUG
        /*
         * Figure out if we should write the message or not.
         */
        if (log_level == LOG_CONN) {
                if (level == LOG_INFO)
                        return;
        } else if (log_level == LOG_INFO) {
                if (level > LOG_INFO && level != LOG_CONN)
                        return;
        } else if (level > log_level)
                return;
#endif

        if (config && config->syslog && level == LOG_CONN)
                level = LOG_INFO;

        /*
         * If the config file hasn't been processed, then we need to store
         * the messages for later processing.
         */
        if (!logging_initialized) {
                char *entry_buffer;

                if (!log_message_storage) {
                        log_message_storage = sblist_new (sizeof(char*), 64);
                        if (!log_message_storage)
                                goto out;
                }

                vsnprintf (str, STRING_LENGTH, fmt, args);

                entry_buffer = (char *) safemalloc (strlen (str) + 6);
                if (!entry_buffer)
                        goto out;

                sprintf (entry_buffer, "%d %s", level, str);
                if(!sblist_add (log_message_storage, &entry_buffer))
                        safefree (entry_buffer);
                goto out;
        }

        if(!config->syslog && log_file_fd == -1)
                goto out;

        if (config->syslog) {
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

                assert (log_file_fd >= 0);

                ret = write (log_file_fd, str, strlen (str));

                if (ret == -1) {
                        config->syslog = TRUE;

                        log_message_locked (LOG_CRIT,
                                            "ERROR: Could not write to log "
                                            "file %s: %s.",
                                            config->logf_name, strerror(errno));
                        log_message_locked (LOG_CRIT,
                                            "Falling back to syslog logging");
                }

                fsync (log_file_fd);
        }

out:
        return;
}

static void log_message_locked (int level, const char *fmt, ...)
{
        va_list args;

        va_start (args, fmt);
        log_message_v_locked (level, fmt, args);
        va_end (args);
}

/*
 * This routine logs messages to either the log file or the syslog function.
 */
void log_message (int level, const char *fmt, ...)
{
        va_list args;

        pthread_mutex_lock (&log_mutex);
        va_start (args, fmt);
        log_message_v_locked (level, fmt, args);
        va_end (args);
        pthread_mutex_unlock (&log_mutex);
}

/*
 * This needs to send any stored log messages.
 */
static void send_stored_logs_locked (void)
{
        char **string;
        char *ptr;
        int level;
        size_t i;

        if (log_message_storage == NULL)
                return;

        log_message_locked (LOG_DEBUG, "sending stored logs");

        for (i = 0; i < sblist_getsize (log_message_storage); ++i) {
                string = sblist_get (log_message_storage, i);
                if (!string || !*string) continue;

                ptr = strchr (*string, ' ') + 1;
                level = atoi (*string);

#ifdef NDEBUG
                if (log_level == LOG_CONN && level == LOG_INFO)
                        goto next;
                else if (log_level == LOG_INFO) {
                        if (level > LOG_INFO && level != LOG_CONN)
                                goto next;
                } else if (level > log_level)
                        goto next;
#endif

                log_message_locked (level, "%s", ptr);
#ifdef NDEBUG
next:
#endif
                safefree(*string);
        }

        sblist_free (log_message_storage);
        log_message_storage = NULL;

        log_message_locked (LOG_DEBUG, "done sending stored logs");
}

/**
 * Initialize the logging subsystem, based on the configuration.
 * Returns 0 upon success, -1 upon failure.
 *
 * This function uses fprintf() instead of log_message(), since
 * the logging is not yet set up...
 */
static int setup_logging_locked (void)
{
        int log_open_failed = 0;

        if (!config->syslog) {
                if (open_log_file_locked (config->logf_name) < 0) {
                        /*
                         * If opening the log file fails, we try
                         * to fall back to syslog logging...
                         */
                        config->syslog = TRUE;
                        log_open_failed = 1;
                }
        }

        if (config->syslog) {
                openlog ("tinyproxy", LOG_PID, LOG_USER);
        }

        logging_initialized = TRUE;
        send_stored_logs_locked ();

        if (log_open_failed) {
                log_message_locked (LOG_CRIT, "ERROR: Could not create log "
                                    "file %s: %s.",
                                    config->logf_name, strerror (errno));
                log_message_locked (LOG_CRIT,
                                    "Falling back to syslog logging.");
        }

        return 0;
}

int setup_logging (void)
{
        int ret;

        pthread_mutex_lock (&log_mutex);
        ret = setup_logging_locked ();
        pthread_mutex_unlock (&log_mutex);
        return ret;
}

/**
 * Stop the logging subsystem.
 */
static void shutdown_logging_locked (void)
{
        if (!logging_initialized) {
                return;
        }

        if (config->syslog) {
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

int reconfigure_logging (struct config_s *new_config, int reload_logging)
{
        int ret = 0;

        pthread_mutex_lock (&log_mutex);
        if (reload_logging)
                shutdown_logging_locked ();
        if (new_config)
                config = new_config;
        if (reload_logging)
                ret = setup_logging_locked ();
        pthread_mutex_unlock (&log_mutex);

        return ret;
}
