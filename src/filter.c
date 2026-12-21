/* tinyproxy - A fast light-weight HTTP proxy
 * Copyright (C) 1999 George Talusan <gstalusan@uwaterloo.ca>
 * Copyright (C) 2002 James E. Flemer <jflemer@acm.jhu.edu>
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

/* A substring of the domain to be filtered goes into the file
 * pointed at by DEFAULT_FILTER.
 */

#include "main.h"

#include <regex.h>
#include <fnmatch.h>
#include "filter.h"
#include "child.h"
#include "heap.h"
#include "log.h"
#include "reqs.h"
#include "conf.h"
#include "sblist.h"

#define FILTER_BUFFER_LEN (512)

static int err;

struct filter_list {
        union {
                regex_t cpatb;
                char *pattern;
        } u;
};

/*
 * A parsed filter file together with the options that give it its meaning.
 * Never modified once published in "active"; a reload replaces it as a whole.
 */
struct filter {
        sblist *list;
        int is_fnmatch;
        unsigned int opts;
};

static struct filter *active = NULL;

/* unlink the entries of a list built by filter_parse() */
static void filter_free_list (sblist *list, int is_fnmatch)
{
        struct filter_list *p;
        size_t i;

        if (!list)
                return;

        for (i = 0; i < sblist_getsize(list); ++i) {
                p = sblist_get(list, i);
                if (is_fnmatch)
                        safefree(p->u.pattern);
                else
                        regfree (&p->u.cpatb);
        }
        sblist_free(list);
}

/*
 * Parses the filter file into a new list of strings containing hosts/urls
 * to be filtered. On success stores the list and its mode in *out and
 * returns 0. On failure returns -1, leaves *out untouched and reports why
 * on stderr.
 */
static int filter_parse (sblist **out, int *out_fnmatch)
{
        FILE *fd;
        struct filter_list fe;
        char buf[FILTER_BUFFER_LEN];
        char *s, *start;
        int cflags, lineno = 0, is_fnmatch;
        sblist *list = NULL;

        fd = fopen (config->filter, "r");
        if (!fd) {
                perror ("filter file");
                return -1;
        }

        cflags = REG_NEWLINE | REG_NOSUB;
        cflags |= (REG_EXTENDED * !!(config->filter_opts & FILTER_OPT_TYPE_ERE));
        cflags |= (REG_ICASE * !(config->filter_opts & FILTER_OPT_CASESENSITIVE));
        is_fnmatch = !!(config->filter_opts & FILTER_OPT_TYPE_FNMATCH);

        while (fgets (buf, FILTER_BUFFER_LEN, fd)) {
                ++lineno;
                /* skip leading whitespace */
                s = buf;
                while (*s && isspace ((unsigned char) *s))
                        s++;
                start = s;

                /*
                 * Remove any trailing white space and
                 * comments.
                 */
                while (*s) {
                        if (isspace ((unsigned char) *s))
                                break;
                        if (*s == '#') {
                                /*
                                 * If the '#' char is preceeded by
                                 * an escape, it's not a comment
                                 * string.
                                 */
                                if (s == buf || *(s - 1) != '\\')
                                        break;
                        }
                        ++s;
                }
                *s = '\0';
                s = start;

                /* skip blank lines and comments */
                if (*s == '\0')
                        continue;

                if (!list) list = sblist_new(sizeof(struct filter_list),
                                             4096/sizeof(struct filter_list));

                if (is_fnmatch) {
                        fe.u.pattern = safestrdup(s);
                        if (!fe.u.pattern) goto oom;
                } else {

                        err = regcomp (&fe.u.cpatb, s, cflags);
                        if (err != 0) {
                                if (err == REG_ESPACE) goto oom;
                                fprintf (stderr,
                                         "Bad regex in %s: line %d - %s\n",
                                         config->filter, lineno, s);
                                goto fail;
                        }
                }
                if (!sblist_add(list, &fe)) {
                oom:;
                        fprintf (stderr,
                                 "out of memory parsing filter file %s: line %d\n",
                                 config->filter, lineno);
                        goto fail;
                }
        }
        if (ferror (fd)) {
                perror ("fgets");
                goto fail;
        }
        fclose (fd);

        *out = list;
        *out_fnmatch = is_fnmatch;
        return 0;

fail:
        fclose (fd);
        filter_free_list (list, is_fnmatch);
        return -1;
}

/* Parses the filter file named in the config. Returns NULL on failure. */
static struct filter *filter_load (void)
{
        struct filter *f = safecalloc (1, sizeof *f);

        if (!f)
                return NULL;
        if (filter_parse (&f->list, &f->is_fnmatch) != 0) {
                safefree (f);
                return NULL;
        }
        f->opts = config->filter_opts;
        return f;
}

static void filter_free (void *p)
{
        struct filter *f = p;

        filter_free_list (f->list, f->is_fnmatch);
        safefree (f);
}

/* Initializes the list of hosts/urls to be filtered at startup */
void filter_init (void)
{
        if (active)
                return;

        active = filter_load ();
        if (!active)
                exit (EX_DATAERR);
}

/* unlink the list */
void filter_destroy (void)
{
        if (active)
                filter_free (active);
        active = NULL;
}

/**
 * reload the filter file if filtering is enabled.
 * If the new file cannot be parsed, the previous list is kept.
 */
void filter_reload (void)
{
        struct filter *f = NULL, *old = active;

        if (config->filter) {
                log_message (LOG_NOTICE, "Re-reading filter file.");
                f = filter_load ();
                if (!f) {
                        log_message (LOG_WARNING, "Keeping previous filter list "
                                     "and filter options.");
                        return;
                }
        }

        active = f;
        child_retire (old, filter_free);
}

/* Return non-zero if the filter applies to URLs rather than domains */
int filter_by_url (void)
{
        struct filter *f = active;

        return !!((f ? f->opts : config->filter_opts) & FILTER_OPT_URL);
}

/* Return 0 to allow, non-zero to block */
int filter_run (const char *str)
{
        struct filter *f = active;
        struct filter_list *p;
        size_t i;
        int result;
        int deny = !!((f ? f->opts : config->filter_opts)
                      & FILTER_OPT_DEFAULT_DENY);

        for (i = 0; f && f->list && i < sblist_getsize(f->list); ++i) {
                p = sblist_get(f->list, i);
                if (f->is_fnmatch)
                        result = fnmatch (p->u.pattern, str, 0);
                else
                        result =
                            regexec (&p->u.cpatb, str, (size_t) 0, (regmatch_t *) 0, 0);

                if (result == 0)
                        return !deny;
        }

        return deny;
}
