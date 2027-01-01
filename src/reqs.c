/* tinyproxy - A fast light-weight HTTP proxy
 * Copyright (C) 1998 Steven Young <sdyoung@miranda.org>
 * Copyright (C) 1999-2005 Robert James Kaes <rjkaes@users.sourceforge.net>
 * Copyright (C) 2000 Chris Lightfoot <chris@ex-parrot.com>
 * Copyright (C) 2002 Petr Lampa <lampa@fit.vutbr.cz>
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

/* This is where all the work in tinyproxy is actually done. Incoming
 * connections have a new child created for them. The child then
 * processes the headers from the client, the response from the server,
 * and then relays the bytes between the two.
 */

#include "main.h"

#include "acl.h"
#include "anonymous.h"
#include "buffer.h"
#include "conns.h"
#include "filter.h"
#include "hsearch.h"
#include "hostspec.h"
#include "pseudomap.h"
#include "heap.h"
#include "html-error.h"
#include "log.h"
#include "network.h"
#include "reqs.h"
#include "sock.h"
#include "stats.h"
#include "text.h"
#include "utils.h"
#include "sblist.h"
#include "reverse-proxy.h"
#include "transparent-proxy.h"
#include "upstream.h"
#include "connect-ports.h"
#include "conf.h"
#include "basicauth.h"
#include "loop.h"
#include "mypoll.h"

/*
 * Macro to help test if the Upstream proxy supported is compiled in and
 * enabled.
 */
#ifdef UPSTREAM_SUPPORT
#  define UPSTREAM_CONFIGURED(conf) ((conf)->upstream_list != NULL)
#  define UPSTREAM_HOST(conf, host) upstream_get(host, (conf)->upstream_list)
#  define UPSTREAM_IS_HTTP(conn) (conn->upstream_proxy != NULL && conn->upstream_proxy->type == PT_HTTP)
#else
#  define UPSTREAM_CONFIGURED(conf) (0)
#  define UPSTREAM_HOST(conf, host) (NULL)
#  define UPSTREAM_IS_HTTP(up) (0)
#endif

/*
 * Codify the test for the carriage return and new line characters.
 */
#define CHECK_CRLF(header, len)                                 \
  (((len) == 1 && header[0] == '\n') ||                         \
   ((len) == 2 && header[0] == '\r' && header[1] == '\n'))

/*
 * Codify the test for header fields folded over multiple lines.
 */
#define CHECK_LWS(header, len)                                  \
  ((len) > 0 && (header[0] == ' ' || header[0] == '\t'))

/*
 * Read and parse the PROXY protocol v1 line, and update the client address.
 */
static int read_proxy_line (struct conn_s *connptr, union sockaddr_union* addr)
{
        int result = -1;
        char *line = NULL;
        ssize_t len;
        char *src_addr, *end;
        sa_family_t af;

        len = readline (connptr->client_fd, &line);
        if (len <= 0) {
                log_message (LOG_ERR,
                             "read_proxy_line: Client (file descriptor: %d) "
                             "closed socket before read.", connptr->client_fd);

                goto cleanup;
        }

        /*
         * The PROXY line looks like that:
         *   PROXY <proto> <src_addr> <dst_addr> <src_port> <dst_port>\r\n
         * <proto> can be "TCP4" for IPv4/TCP or "TCP6" for IPv6/TCP
         * <src_addr> and <dst_addr> are IPv4 or IPv6 addresses
         * <src_port> and <dst_port> are TCP port numbers*
         */

        /* Expect "PROXY TCP4 " or "PROXY TCP6 " */
        if (!(!strncmp (line, "PROXY TCP", 9)
            && (line[9] == '4' || line[9] == '6')
            && line[10] == ' ')) {
                /* Special case for when the protocol is unsupported/unknown */
                if (!strncmp (line, "PROXY UNKNOWN", 13)) {
                        /* There is no way to get the real client IP address */
                        result = 0;
                        goto cleanup;
                }
bad_syntax:
                log_message (LOG_ERR, "Bad PROXY line: %s", line);

                goto cleanup;
        }

        af = line[9] == '6' ? AF_INET6 : AF_INET;

        /* Only extract the source address string */
        src_addr = line + 11;
        end = strchr (src_addr, ' ');
        if (end == NULL)
                goto bad_syntax;

        *end = '\0';

        /* Update "addr" with the given address */
        memset (addr, 0, sizeof(*addr));
        addr->v4.sin_family = af;
        if (inet_pton (af, src_addr, SOCKADDR_UNION_ADDRESS(addr)) != 1) {
                log_message (LOG_ERR,
                             "Cannot convert address from PROXY line: %s",
                             src_addr);

                goto cleanup;
        }

        result = 0;

cleanup:

        safefree (line);

        return result;
}

/*
 * Read in the first line from the client (the request line for HTTP
 * connections. The request line is allocated from the heap, but it must
 * be freed in another function.
 */
static int read_request_line (struct conn_s *connptr)
{
        ssize_t len;

retry:
        len = readline (connptr->client_fd, &connptr->request_line);
        if (len <= 0) {
                log_message (LOG_ERR,
                             "read_request_line: Client (file descriptor: %d) "
                             "closed socket before read.", connptr->client_fd);

                return -1;
        }

        /*
         * Strip the new line and carriage return from the string.
         */
        if (chomp (connptr->request_line, len) == len) {
                /*
                 * If the number of characters removed is the same as the
                 * length then it was a blank line. Free the buffer and
                 * try again (since we're looking for a request line.)
                 */
                safefree (connptr->request_line);
                goto retry;
        }

        log_message (LOG_CONN, "Request (file descriptor %d): %s",
                     connptr->client_fd, connptr->request_line);

        return 0;
}

/*
 * Free all the memory allocated in a request.
 */
static void free_request_struct (struct request_s *request)
{
        if (!request)
                return;

        safefree (request->method);
        safefree (request->protocol);

        if (request->host)
                safefree (request->host);
        if (request->path)
                safefree (request->path);

        safefree (request);
}

/*
 * Take a host string and if there is a username/password part, strip
 * it off.
 */
static void strip_username_password (char *host)
{
        char *p;

        assert (host);
        assert (strlen (host) > 0);

        if ((p = strchr (host, '@')) == NULL)
                return;

        /*
         * Move the pointer past the "@" and then copy from that point
         * until the NUL to the beginning of the host buffer.
         */
        p++;
        while (*p)
                *host++ = *p++;
        *host = '\0';
}

/*
 * Take a host string and if there is a port part, strip
 * it off and set proper port variable i.e. for www.host.com:8001
 */
static int strip_return_port (char *host)
{
        char *ptr1;
        char *ptr2;
        unsigned port;

        ptr1 = strrchr (host, ':');
        if (ptr1 == NULL)
                return 0;

        /* Check for IPv6 style literals */
        ptr2 = strchr (ptr1, ']');
        if (ptr2 != NULL)
                return 0;

        *ptr1++ = '\0';

        port = atoi(ptr1);
        /* check that port string is in the valid range 1-0xffff) */
        if(strlen(ptr1) > 5 || (port & 0xffff0000)) return 0;

        return port;
}

/*
 * Pull the information out of the URL line.
 * This expects urls with the initial '<proto>://'
 * part stripped and hence can handle http urls,
 * (proxied) ftp:// urls and https-requests that
 * come in without the proto:// part via CONNECT.
 */
static int extract_url (const char *url, int default_port,
                        struct request_s *request)
{
        const char *sep;
        char *p;
        int port;

        /* The host ends at the first slash, question mark or hash (RFC 3986) */
        sep = url;
        while (*sep && *sep != '/' && *sep != '?' && *sep != '#')
                ++sep;
        if (*sep != '\0') {
                int len;
                len = sep - url;
                request->host = (char *) safemalloc (len + 1);
                memcpy (request->host, url, len);
                request->host[len] = '\0';
                if (*sep == '/') {
                        request->path = safestrdup (sep);
                } else {
                        /* "http://host?query" still needs a path: "/?query" */
                        request->path = (char *) safemalloc (strlen (sep) + 2);
                        if (request->path) {
                                request->path[0] = '/';
                                strcpy (request->path + 1, sep);
                        }
                }
        } else {
                request->host = safestrdup (url);
                request->path = safestrdup ("/");
        }

        if (!request->host || !request->path)
                goto ERROR_EXIT;

        /* e.g. "http:///" or "CONNECT /foo" */
        if (!*request->host)
                goto ERROR_EXIT;

        /* Remove the username/password if they're present */
        strip_username_password (request->host);

        /* Find a proper port in www.site.com:8001 URLs */
        port = strip_return_port (request->host);
        request->port = (port != 0) ? port : default_port;

        /* Remove any surrounding '[' and ']' from IPv6 literals */
        p = strrchr (request->host, ']');
        if (p && (*(request->host) == '[')) {
                memmove(request->host, request->host + 1,
                        strlen(request->host) - 2);
                *p = '\0';
                p--;
                *p = '\0';
        }

        /* e.g. "http://user@/", "http://:8080/" or "http://[]/" */
        if (!*request->host)
                goto ERROR_EXIT;

        return 0;

ERROR_EXIT:
        if (request->host)
                safefree (request->host);
        if (request->path)
                safefree (request->path);

        return -1;
}

/* Surround IPv6 address literals with brackets for HTTP authorities. */
static const char *format_host (const char *host, char *buf, size_t size)
{
        struct in6_addr dst;

        if (inet_pton (AF_INET6, host, &dst) > 0) {
                snprintf (buf, size, "[%s]", host);
                return buf;
        }

        return host;
}

/*
 * Create a connection for HTTP connections.
 */
static int
establish_http_connection (struct conn_s *connptr, struct request_s *request)
{
        char portbuff[7];
        char hostbuff[INET6_ADDRSTRLEN + 2];
        const char *host = format_host (request->host, hostbuff, sizeof hostbuff);

        /* Build a port string if it's not a standard port */
        if (request->port != HTTP_PORT && request->port != HTTP_PORT_SSL)
                snprintf (portbuff, 7, ":%u", request->port);
        else
                portbuff[0] = '\0';

        if (connptr->upstream_proxy &&
            connptr->upstream_proxy->type == PT_HTTP &&
            connptr->upstream_proxy->ua.authstr) {
                return write_message (connptr->server_fd,
                                      "%s %s HTTP/1.%u\r\n"
                                      "Host: %s%s\r\n"
                                      "%s"
                                      "Proxy-Authorization: Basic %s\r\n",
                                      request->method, request->path,
                                      connptr->protocol.major != 1 ? 0 :
                                               connptr->protocol.minor,
                                      host, portbuff,
                                      connptr->connect_method == CM_UPGRADE
                                      ? "" : "Connection: close\r\n",
                                      connptr->upstream_proxy->ua.authstr);
        } else {
                return write_message (connptr->server_fd,
                                      "%s %s HTTP/1.%u\r\n"
                                      "Host: %s%s\r\n"
                                      "%s",
                                      request->method, request->path,
                                      connptr->protocol.major != 1 ? 0 :
                                               connptr->protocol.minor,
                                      host, portbuff,
                                      connptr->connect_method == CM_UPGRADE
                                      ? "" : "Connection: close\r\n");
        }
}

/*
 * Send the appropriate response to the client to establish a
 * connection via CONNECT method.
 */
static int send_connect_method_response (struct conn_s *connptr)
{
        return write_message (connptr->client_fd,
                              "HTTP/1.%u 200 Connection established\r\n"
                              "Proxy-agent: " PACKAGE "\r\n"
                              "\r\n", connptr->protocol.major != 1 ? 0 :
                                      connptr->protocol.minor);
}

/* determine whether a hostname with optional trailing colon/port is the
   stathost */
static int is_stathost (struct config_s *conf, const char* host)
{
        const char *p = conf->stathost;
        size_t l;
        if (!p || !host) return 0;
        l = strlen (p);
        /* host names are case-insensitive */
        return strncasecmp (p, host, l) == 0
               && (host[l] == 0 || host[l] == ':');
}

/*
 * Break the request line apart and figure out where to connect and
 * build a new request line. Finally connect to the remote server.
 */
static struct request_s *process_request (struct conn_s *connptr,
                                          pseudomap *hashofheaders,
                                          struct config_s *conf)
{
        char *url;
        struct request_s *request;
        int ret, skip_trans;
        size_t request_len;

        skip_trans = 0;

        /* NULL out all the fields so frees don't cause segfaults. */
        request =
            (struct request_s *) safecalloc (1, sizeof (struct request_s));
        if (!request)
                return NULL;

        request_len = strlen (connptr->request_line) + 1;

        request->method = (char *) safemalloc (request_len);
        url = (char *) safemalloc (request_len);
        request->protocol = (char *) safemalloc (request_len);

        if (!request->method || !url || !request->protocol) {
                goto fail;
        }

        /* zero-terminate the strings so they don't contain junk in error page */
        request->method[0] = url[0] = request->protocol[0] = 0;

        ret = sscanf (connptr->request_line, "%[^ ] %[^ ] %[^ ]",
                      request->method, url, request->protocol);

        /* Set flag if this is a HEAD request for stats optimization */
        connptr->is_head_method = (strcasecmp (request->method, "HEAD") == 0);

        if (ret == 2 && !strcasecmp (request->method, "GET")) {
                request->protocol[0] = 0;

                /* Indicate that this is a HTTP/0.9 GET request */
                connptr->protocol.major = 0;
                connptr->protocol.minor = 9;
        } else if (ret == 3 && !strncasecmp (request->protocol, "HTTP/", 5)) {
                /*
                 * Break apart the protocol and update the connection
                 * structure.
                 */
                ret = sscanf (request->protocol + 5, "%u.%u",
                              &connptr->protocol.major,
                              &connptr->protocol.minor);

                /*
                 * If the conversion doesn't succeed, drop down below and
                 * send the error to the user.
                 */
                if (ret != 2)
                        goto BAD_REQUEST_ERROR;
        } else {
BAD_REQUEST_ERROR:
                log_message (LOG_ERR,
                             "process_request: Bad Request on file descriptor %d",
                             connptr->client_fd);
                indicate_http_error (connptr, 400, "Bad Request",
                                     "detail", "Request has an invalid format",
                                     "url", url, NULL);
                goto fail;
        }

        /*
         * Check to see if they're requesting the stat host
         */
        if (is_stathost (conf, pseudomap_find (hashofheaders, "host"))) {
got_stathost:
                log_message (LOG_NOTICE, "Request for the stathost.");
                connptr->show_stats = TRUE;
                goto fail;
        }

#ifdef REVERSE_SUPPORT
        if (conf->reversepath_list != NULL) {
                /*
                 * Rewrite the URL based on the reverse path.  After calling
                 * reverse_rewrite_url "url" can be freed since we either
                 * have the newly rewritten URL, or something failed and
                 * we'll be closing anyway.
                 */
                char *reverse_url;
                int reverse_status;

                reverse_url = reverse_rewrite_url (connptr, hashofheaders,
                                                   url, conf, &reverse_status);

                if (reverse_url != NULL) {
                        if (reverse_status == 301) {
                                char buf[PATH_MAX];
                                snprintf (buf, sizeof buf, "Location: %s\r\n", reverse_url);
                                send_http_headers (connptr, 301, "Moved Permanently", buf);
                                safefree (reverse_url);
                                goto fail;
                        }
                        safefree (url);
                        url = reverse_url;
                        skip_trans = 1;
                } else if (reverse_status == 400) {
                        indicate_http_error (connptr, 400, "Bad Request",
                                             "detail", "Invalid reverse proxy path",
                                             "url", url, NULL);
                        goto fail;
                } else if (reverse_status == 500) {
                        indicate_http_error (connptr, 500, "Internal Server Error",
                                             "detail", "Unable to allocate memory",
                                             "url", url, NULL);
                        goto fail;
                } else if (conf->reverseonly) {
                        log_message (LOG_ERR,
                                     "Bad request, no mapping for '%s' found",
                                     url);
                        indicate_http_error (connptr, 400, "Bad Request",
                                             "detail", "No mapping found for "
                                             "requested url", "url", url, NULL);
                        goto fail;
                }
        }
#endif

        if (strncasecmp (url, "http://", 7) == 0
            || (UPSTREAM_CONFIGURED (conf) &&
                strncasecmp (url, "ftp://", 6) == 0))
        {
                char *skipped_type = strstr (url, "//") + 2;

                if (extract_url (skipped_type, HTTP_PORT, request) < 0) {
                        indicate_http_error (connptr, 400, "Bad Request",
                                             "detail", "Could not parse URL",
                                             "url", url, NULL);
                        goto fail;
                }
        } else if (strcmp (request->method, "CONNECT") == 0) {
                if (extract_url (url, HTTP_PORT_SSL, request) < 0) {
                        indicate_http_error (connptr, 400, "Bad Request",
                                             "detail", "Could not parse URL",
                                             "url", url, NULL);
                        goto fail;
                }

                /* Verify that the port in the CONNECT method is allowed */
                if (!check_allowed_connect_ports (request->port,
                                                  conf->connect_ports))
                {
                        indicate_http_error (connptr, 403, "Access violation",
                                             "detail",
                                             "The CONNECT method not allowed "
                                             "with the port you tried to use.",
                                             "url", url, NULL);
                        log_message (LOG_INFO,
                                     "Refused CONNECT method on port %d",
                                     request->port);
                        goto fail;
                }

                connptr->connect_method = CM_TRUE;
        } else {
#ifdef TRANSPARENT_PROXY
                if (!skip_trans) {
                        if (!do_transparent_proxy
                            (connptr, hashofheaders, request, conf, &url))
                                goto fail;
                } else
#endif
                {
                indicate_http_error (connptr, 501, "Not Implemented",
                                     "detail",
                                     "Unknown method or unsupported protocol.",
                                     "url", url, NULL);
                log_message (LOG_INFO, "Unknown method (%s) or protocol (%s)",
                             request->method, url);
                goto fail;
                }
        }

#ifdef FILTER_ENABLE
        /*
         * Filter restricted domains/urls
         */
        if (conf->filter) {
                int fu = filter_by_url ();
                char *dot = fu ? NULL :
                        hostspec_strip_trailing_dot (request->host);
                ret = filter_run (fu ? url : request->host);
                if (dot)
                        *dot = '.';

                if (ret) {
                        update_stats (STAT_DENIED);

                        log_message (LOG_NOTICE,
                                     "Proxying refused on filtered %s \"%s\"",
                                     fu ? "url" : "domain",
                                     fu ? url : request->host);

                        indicate_http_error (connptr, 403, "Filtered",
                                             "detail",
                                             "The request you made has been filtered",
                                             "url", url, NULL);
                        goto fail;
                }
        }
#endif
        /* check whether hostname from url is the stathost */
        if (is_stathost (conf, request->host))
                goto got_stathost;

        safefree (url);
        return request;

fail:
        safefree (url);
        free_request_struct (request);
        return NULL;
}

static int process_server_headers (struct conn_s *connptr);

/*
 * pull_client_data is used to pull across any client data (like in a
 * POST) which needs to be handled before an error can be reported, or
 * server headers can be processed.
 *	- rjkaes
 */
static int pull_client_data (struct conn_s *connptr, long int length)
{
        char *buffer;
        ssize_t len;

        buffer =
            (char *) safemalloc (min (MAXBUFFSIZE, (unsigned long int) length));
        if (!buffer)
                return -1;

        do {
                len = safe_read (connptr->client_fd, buffer,
                                 min (MAXBUFFSIZE, (unsigned long int) length));
                if (len <= 0)
                        goto ERROR_EXIT;

                if (!connptr->error_variables) {
                        if (safe_write (connptr->server_fd, buffer, len) < 0)
                                goto ERROR_EXIT;
                }

                length -= len;
        } while (length > 0);

        safefree (buffer);
        return 0;

ERROR_EXIT:
        safefree (buffer);
        return -1;
}

/* pull chunked client data */
static int pull_client_data_chunked (struct conn_s *connptr) {
        char *buffer = 0;
        ssize_t len;
        long chunklen;

        while(1) {
                if (buffer) safefree(buffer);
                len = readline (connptr->client_fd, &buffer);

                if (len <= 0)
                        goto ERROR_EXIT;

                if (!connptr->error_variables) {
                        if (safe_write (connptr->server_fd, buffer, len) < 0)
                                goto ERROR_EXIT;
                }

                chunklen = strtol (buffer, (char**)0, 16);
                /* prevent negative or huge values causing overflow */
                if (chunklen < 0 || chunklen > 0x0fffffff) goto ERROR_EXIT;

                if (pull_client_data (connptr, chunklen+2) < 0)
                        goto ERROR_EXIT;

                if(!chunklen) break;
        }

        safefree (buffer);
        return 0;

ERROR_EXIT:
        safefree (buffer);
        return -1;
}

#ifdef XTINYPROXY_ENABLE
/*
 * Add the X-Tinyproxy header to the collection of headers being sent to
 * the server.
 *	-rjkaes
 */
static int add_xtinyproxy_header (struct conn_s *connptr)
{
        assert (connptr && connptr->server_fd >= 0);
        return write_message (connptr->server_fd,
                              "X-Tinyproxy: %s\r\n", connptr->client_ip_addr);
}
#endif /* XTINYPROXY */

static int
check_duplicate_header (pseudomap *hashofheaders, char *header, const char* kw)
{
        return (!strcasecmp(header, kw) &&
            pseudomap_find (hashofheaders, kw));
}

static int
header_has_token (pseudomap *hashofheaders, const char *header,
                  const char *token)
{
        size_t iter = 0;
        char *name, *value;

        while ((iter = pseudomap_next (hashofheaders, iter, &name, &value))) {
                char *start, *end;

                if (strcasecmp (name, header) != 0)
                        continue;

                start = value;
                while (*start) {
                        while (*start == ' ' || *start == '\t' ||
                               *start == '\r' || *start == '\n' ||
                               *start == ',')
                                start++;
                        end = start;
                        while (*end && *end != ',')
                                end++;
                        while (end > start &&
                               (end[-1] == ' ' || end[-1] == '\t' ||
                                end[-1] == '\r' || end[-1] == '\n'))
                                end--;

                        if ((size_t) (end - start) == strlen (token) &&
                            strncasecmp (start, token, end - start) == 0)
                                return 1;

                        start = *end ? end + 1 : end;
                }
        }

        return 0;
}


/*
 * Take a complete header line and break it apart (into a key and the data.)
 * Now insert this information into the hashmap for the connection so it
 * can be retrieved and manipulated later.
 */
static int
add_header_to_connection (pseudomap *hashofheaders, char *header, size_t len)
{
        char *sep, *p;

        /* Get rid of the new line and return at the end */
        (void) chomp (header, len);

        sep = strchr (header, ':');
        if (!sep)
                return 0; /* just skip invalid header, do not give error */

        /* Remove any trailing whitespace before colon */
        if (sep == header)
                return 0;
        p = sep;
        while (p > header && (p[-1] == ' ' || p[-1] == '\t'))
                *--p = '\0';
        if (*header == '\0')
                return 0;

        /* Blank out colons, spaces, and tabs. */
        while (*sep == ':' || *sep == ' ' || *sep == '\t')
                *sep++ = '\0';

        /* prevent multiple CL/TE headers from being inserted */
        if (check_duplicate_header(hashofheaders, header, "content-length") ||
            check_duplicate_header(hashofheaders, header, "transfer-encoding"))
                return 0;

        return pseudomap_append (hashofheaders, header, sep) ? 0 : -1;
}

/*
 * Define maximum number of headers that we accept.
 * This should be big enough to handle legitimate cases,
 * but limited to avoid DoS.
 */
#define MAX_HEADERS 10000

/*
 * Maximum length of a single header field, including any continuation
 * (obs-fold) lines.  Same as the longest line readline() accepts, so a
 * folded header can't grow beyond what an unfolded one could.
 */
#define MAX_HEADER_FIELD_LENGTH (128 * 1024)

/*
 * Read all the headers from the stream
 */
static int get_all_headers (int fd, pseudomap *hashofheaders)
{
        char *line = NULL;
        char *header = NULL;
        int count;
        char *tmp;
        ssize_t linelen;
        ssize_t len = 0;
        unsigned int double_cgi = FALSE;        /* boolean */

        assert (fd >= 0);
        assert (hashofheaders != NULL);

        for (count = 0; count < MAX_HEADERS; count++) {
                if ((linelen = readline (fd, &line)) <= 0) {
                        safefree (header);
                        safefree (line);
                        return -1;
                }

                /*
                 * If we received a CR LF or a non-continuation line, then add
                 * the accumulated header field, if any, to the hashmap, and
                 * reset it.
                 */
                if (CHECK_CRLF (line, linelen) || !CHECK_LWS (line, linelen)) {
                        if (!double_cgi
                            && len > 0
                            && add_header_to_connection (hashofheaders, header,
                                                         len) < 0) {
                                safefree (header);
                                safefree (line);
                                return -1;
                        }

                        len = 0;
                } else if (len > 0) {
                        /*
                         * This is a continuation line (obs-fold).  Replace
                         * the line break ending the accumulated header with
                         * spaces, and normalize tabs in the continuation
                         * indentation (RFC 9112 5.2).
                         */
                        if (header[len - 1] == '\n')
                                header[len - 1] = ' ';
                        if (len > 1 && header[len - 2] == '\r')
                                header[len - 2] = ' ';
                        for (tmp = line;
                             tmp < line + linelen
                             && (*tmp == ' ' || *tmp == '\t'); tmp++) {
                                if (*tmp == '\t')
                                        *tmp = ' ';
                        }
                }

                /*
                 * If we received just a CR LF on a line, the headers are
                 * finished.
                 */
                if (CHECK_CRLF (line, linelen)) {
                        safefree (header);
                        safefree (line);
                        return 0;
                }

                /*
                 * BUG FIX: The following code detects a "Double CGI"
                 * situation so that we can handle the nonconforming system.
                 * This problem was found when accessing cgi.ebay.com, and it
                 * turns out to be a wider spread problem as well.
                 *
                 * If "Double CGI" is in effect, duplicate headers are
                 * ignored.
                 *
                 * FIXME: Might need to change this to a more robust check.
                 */
                if (linelen >= 5 && strncasecmp (line, "HTTP/", 5) == 0) {
                        double_cgi = TRUE;
                }

                /*
                 * Append the new line to the current header field.
                 * Continuation lines would otherwise let a single field
                 * grow to MAX_HEADERS full-length lines.
                 */
                if (len + linelen > MAX_HEADER_FIELD_LENGTH) {
                        safefree (header);
                        safefree (line);
                        return -1;
                }

                tmp = (char *) saferealloc (header, len + linelen);
                if (tmp == NULL) {
                        safefree (header);
                        safefree (line);
                        return -1;
                }

                header = tmp;
                memcpy (header + len, line, linelen);
                len += linelen;

                safefree (line);
        }

        /*
         * If we get here, this means we reached MAX_HEADERS count.
         * Bail out with error.
         */
        safefree (header);
        safefree (line);
        return -1;
}

/*
 * Extract the headers to remove.  These headers were listed in the Connection
 * and Proxy-Connection headers.
 */
static int remove_connection_headers (pseudomap *hashofheaders,
                                      int preserve_upgrade)
{
        static const char *headers[] = {
                "connection",
                "proxy-connection"
        };
        /* message framing headers which must never be removed by a
           Connection option, otherwise the body we forward according
           to the precomputed length is no longer delimited for the
           receiver (request/response smuggling). */
        static const char *protected_headers[] = {
                "content-length",
                "transfer-encoding"
        };

        char *data;
        char *ptr;
        ssize_t len;
        int i,j,df;
        char connection_upgrade[] = "Upgrade";

        for (i = 0; i != (sizeof (headers) / sizeof (char *)); ++i) {
                /* Look for the connection header.  If it's not found,
                   check the next one. */
                data = pseudomap_find(hashofheaders, headers[i]);

                if (!data)
                        continue;

                len = strlen(data);

                /*
                 * Go through the data line and replace any special characters
                 * with a NULL.
                 */
                ptr = data;
                while ((ptr = strpbrk (ptr, "()<>@,;:\\\"/[]?={} \t")))
                        *ptr++ = '\0';

                /*
                 * All the tokens are separated by NULLs.  Now go through the
                 * token and remove them from the hashofheaders.
                 */
                ptr = data;
                while (ptr < data + len) {
                        df = 0;
                        /* check that ptr isn't one of headers to prevent
                           double-free (CVE-2023-49606) */
                        for (j = 0; j != (sizeof (headers) / sizeof (char *)); ++j)
                                if(!strcasecmp(ptr, headers[j])) df = 1;
                        for (j = 0; j != (sizeof (protected_headers) / sizeof (char *)); ++j)
                                if(!strcasecmp(ptr, protected_headers[j])) df = 1;
                        if (!df && !(preserve_upgrade && i == 0 &&
                                     !strcasecmp (ptr, "upgrade")))
                                pseudomap_remove (hashofheaders, ptr);

                        /* Advance ptr to the next token */
                        ptr += strlen (ptr) + 1;
                        while (ptr < data + len && *ptr == '\0')
                                ptr++;
                }

                /* Now remove the connection header it self. */
                pseudomap_remove (hashofheaders, headers[i]);
        }

        if (preserve_upgrade &&
            !pseudomap_append (hashofheaders, "Connection",
                               connection_upgrade))
                return -1;

        return 0;
}

/*
 * Store the Content-Length value, or -1 if the header is absent. Return -1 if
 * the value is negative.
 */
static int get_content_length (pseudomap *hashofheaders, long *content_length)
{
        char *data;

        *content_length = -1;
        data = pseudomap_find (hashofheaders, "content-length");

        if (data) {
                *content_length = atol (data);
                if (*content_length < 0)
                        return -1;
        }

        return 0;
}

/* In-place sanitize the Transfer-Encoding value by removing superfluous
   whitespace.
   Returns 1 if a valid trailing "chunked" transfer-coding is present.
   Returns -1 if "chunked" is present but malformed / not final; otherwise 0. */
static int
check_chunked_and_sanitize_transfer_encoding(pseudomap *hashofheaders) {
        char *data;
        int was_comma = 0, ret = 0, c;
        char *ins, *p, *chunked = 0;
        data = pseudomap_find (hashofheaders, "transfer-encoding");
        if (!data) return 0;
        ins = p = data;
        while (*p) {
                c = *(p++);
                switch (c) {
                case ',':
                        if (was_comma || chunked || ins == data) ret = -1;
                        if (!was_comma) *(ins++) = c;
                        was_comma = 1;
                        break;
                case '\t': case ' ':
                        if (was_comma) {
                                if (was_comma == 1) *(ins++) = ' ';
                                ++was_comma;
                        } else was_comma = 0;
                        break;
                case 'C': case 'c':
                        if (!strncasecmp(p, "hunked", 6)) {
                                if (chunked || !(was_comma || ins == data))
                                        ret = -1;
                                chunked = ins;
                        }
                        /* fall-through */
                default:
                        was_comma = 0;
                        *(ins++) = c;
                }
        }
        *ins = 0;
        if (ret == -1) return ret;
        /* after sanitization, if chunked was found, it needs to be the final coding */
        if (chunked && (chunked[7] == 0 || chunked[7] == ';')) return 1;
        return 0;
}

/*
 * Search for Via header in a hash of headers and either write a new Via
 * header, or append our information to the end of an existing Via header.
 *
 * FIXME: Need to add code to "hide" our internal information for security
 * purposes.
 */
static int
write_via_header (int fd, pseudomap *hashofheaders,
                  unsigned int major, unsigned int minor)
{
        struct config_s *conf = config; /* a reload may replace config */
        char hostname[512];
        char *data;
        int ret;

        if (conf->disable_viaheader) {
                ret = 0;
                goto done;
        }

        if (conf->via_proxy_name) {
                strlcpy (hostname, conf->via_proxy_name, sizeof (hostname));
        } else if (gethostname (hostname, sizeof (hostname)) < 0) {
                strlcpy (hostname, "unknown", 512);
        }

        /*
         * See if there is a "Via" header.  If so, again we need to do a bit
         * of processing.
         */
        data = pseudomap_find (hashofheaders, "via");
        if (data) {
                ret = write_message (fd,
                                     "Via: %s, %hu.%hu %s (%s)\r\n",
                                     data, major, minor, hostname, PACKAGE);

                pseudomap_remove (hashofheaders, "via");
        } else {
                ret = write_message (fd,
                                     "Via: %hu.%hu %s (%s)\r\n",
                                     major, minor, hostname, PACKAGE);
        }

done:
        return ret;
}

/*
 * Wait for a client body or an upstream response. Return 1 when the body
 * should be read, 0 after forwarding a final response, or -1 on error.
 */
static int wait_for_continue (struct conn_s *connptr)
{
        pollfd_struct fds[2];

        for (;;) {
                int ret;

                memset (fds, 0, sizeof (fds));
                fds[0].fd = connptr->client_fd;
                fds[0].events = MYPOLL_READ;
                fds[1].fd = connptr->server_fd;
                fds[1].events = MYPOLL_READ;

                ret = mypoll (fds, 2, config->idletimeout);
                if (ret <= 0)
                        return -1;

                if (fds[1].revents & MYPOLL_READ) {
                        ret = process_server_headers (connptr);
                        if (ret < 0)
                                return -1;

                        if (ret == 100)
                                return 1;
                        if (ret >= 100 && ret < 200 && ret != 101)
                                continue;

                        return 0;
                }

                if (fds[0].revents & MYPOLL_READ)
                        return 1;
        }
}

/*
 * Here we loop through all the headers the client is sending. If we
 * are running in anonymous mode, we will _only_ send the headers listed
 * (plus a few which are required for various methods).
 *	- rjkaes
 */
static int
process_client_headers (struct conn_s *connptr, pseudomap *hashofheaders)
{
        static const char *skipheaders[] = {
                "host",
                "keep-alive",
                "proxy-connection",
                "te",
                "trailers",
                "upgrade",
                "proxy-authorization"
        };
        int i;
        size_t iter;
        int ret = 0;

        struct config_s *conf;
        char *data, *header;

        /*
         * Don't send headers if there's already an error, if the request was
         * a stats request, or if this was a CONNECT method (unless upstream
         * http proxy is in use.)
         */
        if (connptr->server_fd == -1 || connptr->show_stats
            || (connptr->connect_method &&
                connptr->connect_method != CM_UPGRADE &&
                ! UPSTREAM_IS_HTTP(connptr))) {
                log_message (LOG_INFO,
                             "Not sending client headers to remote machine");
                return 0;
        }

        /*
         * See if there is a "Content-Length" header.  If so, again we need
         * to do a bit of processing.
         */
        if (get_content_length (hashofheaders,
                                &connptr->content_length.client) < 0) {
                indicate_http_error (connptr, 400,
                                     "Bad Request",
                                     NULL);
                return -1;
        }

        ret = check_chunked_and_sanitize_transfer_encoding(hashofheaders);
        if (ret == -1) {
                /* bad transfer-encoding: RFC 9112 6.1 */
                indicate_http_error (connptr, 400,
                                     "Bad Request",
                                     NULL);
                goto PULL_CLIENT_DATA;
        } else if (ret == 1) {
                /* well-formatted "chunked" transfer-encoding */
                if (connptr->content_length.client != -1)
                        /* request smuggling, see GH issue #609 */
                        pseudomap_remove (hashofheaders, "content-length");

                connptr->content_length.client = -2;
        }

        /*
         * See if there is a "Connection" header.  If so, we need to do a bit
         * of processing. :)
         */
        ret = remove_connection_headers (
                hashofheaders, connptr->connect_method == CM_UPGRADE);
        if (ret < 0)
                return -1;

        /*
         * Delete the headers listed in the skipheaders list
         */
        for (i = 0; i != (sizeof (skipheaders) / sizeof (char *)); i++) {
                if (connptr->connect_method == CM_UPGRADE &&
                    !strcmp (skipheaders[i], "upgrade"))
                        continue;
                pseudomap_remove (hashofheaders, skipheaders[i]);
        }

        /* Send, or add the Via header */
        ret = write_via_header (connptr->server_fd, hashofheaders,
                                connptr->protocol.major,
                                connptr->protocol.minor);
        if (ret < 0) {
                indicate_http_error (connptr, 503,
                                     "Could not send data to remote server",
                                     "detail",
                                     "A network error occurred while "
                                     "trying to write data to the remote web server.",
                                     NULL);
                goto PULL_CLIENT_DATA;
        }

        /*
         * Output all the remaining headers to the remote machine.
         */
        iter = 0;
        conf = config; /* a reload may replace config */
        while((iter = pseudomap_next(hashofheaders, iter, &data, &header))) {
                if (!is_anonymous_enabled (conf)
                    || anonymous_search (conf, data) > 0) {
                        ret =
                            write_message (connptr->server_fd,
                                           "%s: %s\r\n", data, header);
                        if (ret < 0) {
                                indicate_http_error (connptr, 503,
                                                     "Could not send data to remote server",
                                                     "detail",
                                                     "A network error occurred while "
                                                     "trying to write data to the "
                                                     "remote web server.",
                                                     NULL);
                                goto PULL_CLIENT_DATA;
                        }
                }
        }
#if defined(XTINYPROXY_ENABLE)
        if (conf->add_xtinyproxy)
                add_xtinyproxy_header (connptr);
#endif

        /* Write the final "blank" line to signify the end of the headers */
        if (safe_write (connptr->server_fd, "\r\n", 2) < 0)
                return -1;

        if ((connptr->content_length.client > 0 ||
             connptr->content_length.client == -2) &&
            connptr->protocol.major == 1 && connptr->protocol.minor >= 1 &&
            header_has_token (hashofheaders, "expect", "100-continue")) {
                ret = wait_for_continue (connptr);
                if (ret < 0)
                        return -1;
                if (ret == 0)
                        return 1;
        }

        /*
         * Spin here pulling the data from the client.
         */
PULL_CLIENT_DATA:
        if (connptr->content_length.client > 0) {
                ret = pull_client_data (connptr,
                                        connptr->content_length.client);
        } else if (connptr->content_length.client == -2)
                ret = pull_client_data_chunked (connptr);

        /* the request body was only drained; report the error to the
           client instead of waiting for a response from the server,
           which never received a complete request. */
        if (connptr->error_variables)
                return -1;

        return ret;
}

/*
 * Loop through all the headers (including the response code) from the
 * server.
 */
static int process_server_headers (struct conn_s *connptr)
{
        static const char *skipheaders[] = {
                "keep-alive",
                "proxy-authenticate",
                "proxy-authorization",
                "proxy-connection",
        };

        char *response_line;

        pseudomap *hashofheaders;
        size_t iter;
        char *data, *header;
        ssize_t len;
        int i;
        int ret;
        unsigned int response_status = 0;

#ifdef REVERSE_SUPPORT
        struct config_s *conf = config; /* a reload may replace config */
        struct reversepath *reverse = conf->reversepath_list;
#endif

        /* Get the response line from the remote server. */
retry:
        len = readline (connptr->server_fd, &response_line);
        if (len <= 0)
                return -1;

        /*
         * Strip the new line and character return from the string.
         */
        if (chomp (response_line, len) == len) {
                /*
                 * If the number of characters removed is the same as the
                 * length then it was a blank line. Free the buffer and
                 * try again (since we're looking for a request line.)
                 */
                safefree (response_line);
                goto retry;
        }

        if (sscanf (response_line, "HTTP/%*u.%*u %u", &response_status) != 1)
                response_status = 0;
        hashofheaders = pseudomap_create ();
        if (!hashofheaders) {
                safefree (response_line);
                return -1;
        }

        /*
         * Get all the headers from the remote server in a big hash
         */
        if (get_all_headers (connptr->server_fd, hashofheaders) < 0) {
                log_message (LOG_WARNING,
                             "Could not retrieve all the headers from the remote server.");
                pseudomap_destroy (hashofheaders);
                safefree (response_line);

                indicate_http_error (connptr, 503,
                                     "Could not retrieve all the headers",
                                     "detail",
                                     PACKAGE_NAME " "
                                     "was unable to retrieve and process headers from "
                                     "the remote web server.", NULL);
                return -1;
        }

        if (get_content_length (hashofheaders,
                                &connptr->content_length.server) < 0) {
                log_message (LOG_WARNING,
                             "Invalid Content-Length from remote server.");
                indicate_http_error (connptr, 502,
                                     "Invalid response from remote server",
                                     NULL);
                goto ERROR_EXIT;
        }

        /*
         * At this point we've received the response line and all the
         * headers.  However, if this is a simple HTTP/0.9 request we
         * CAN NOT send any of that information back to the client.
         * Instead we'll free all the memory and return.
         */
        if (connptr->protocol.major < 1) {
                pseudomap_destroy (hashofheaders);
                safefree (response_line);
                return response_status;
        }

        /* Send the saved response line first */
        ret = write_message (connptr->client_fd, "%s\r\n", response_line);
        if (ret < 0)
                goto ERROR_EXIT;
        safefree (response_line);
        response_line = NULL;

        /*
         * See if there is a connection header.  If so, we need to to a bit of
         * processing.
         */
        remove_connection_headers (hashofheaders, 0);

        /*
         * Delete the headers listed in the skipheaders list
         */
        for (i = 0; i != (sizeof (skipheaders) / sizeof (char *)); i++) {
                pseudomap_remove (hashofheaders, skipheaders[i]);
        }

        /* Send, or add the Via header */
        ret = write_via_header (connptr->client_fd, hashofheaders,
                                connptr->protocol.major,
                                connptr->protocol.minor);
        if (ret < 0)
                goto ERROR_EXIT;

#ifdef REVERSE_SUPPORT
        /* Write tracking cookie for the magical reverse proxy path hack */
        if (conf->reversemagic && connptr->reversepath) {
                ret = write_message (connptr->client_fd,
                                     "Set-Cookie: " REVERSE_COOKIE
                                     "=%s; path=/\r\n", connptr->reversepath);
                if (ret < 0)
                        goto ERROR_EXIT;
        }

        /* Rewrite the HTTP redirect if needed */
        if (conf->reversebaseurl &&
            (header = pseudomap_find (hashofheaders, "location"))) {

                /* Look for a matching entry in the reversepath list */
                while (reverse) {
                        if (strncasecmp (header,
                                         reverse->url, (len =
                                                        strlen (reverse->
                                                                url))) == 0)
                                break;
                        reverse = reverse->next;
                }

                if (reverse) {
                        ret =
                            write_message (connptr->client_fd,
                                           "Location: %s%s%s\r\n",
                                           conf->reversebaseurl,
                                           (reverse->path + 1), (header + len));
                        if (ret < 0)
                                goto ERROR_EXIT;

                        log_message (LOG_INFO,
                                     "Rewriting HTTP redirect: %s -> %s%s%s",
                                     header, conf->reversebaseurl,
                                     (reverse->path + 1), (header + len));
                        pseudomap_remove (hashofheaders, "location");
                }
        }
#endif

        /*
         * All right, output all the remaining headers to the client.
         */
        iter = 0;
        while ((iter = pseudomap_next(hashofheaders, iter, &data, &header))) {

                ret = write_message (connptr->client_fd,
                                     "%s: %s\r\n", data, header);
                if (ret < 0)
                        goto ERROR_EXIT;
        }
        pseudomap_destroy (hashofheaders);

        /* Write the final blank line to signify the end of the headers */
        if (safe_write (connptr->client_fd, "\r\n", 2) < 0)
                return -1;

        return response_status;

ERROR_EXIT:
        pseudomap_destroy (hashofheaders);
        safefree (response_line);
        return -1;
}

/*
 * Begin relaying the bytes between the two connections.
 * We continue to use the buffering code
 * since we want to be able to buffer a certain amount for slower
 * connections (as this was the reason why I originally modified
 * tinyproxy oh so long ago...)
 *	- rjkaes
 */
static void relay_connection (struct conn_s *connptr, struct config_s *conf)
{
        int ret;
        ssize_t bytes_received;
        int tunnel = connptr->connect_method != CM_FALSE;
        int client_eof = 0;
        int server_eof = 0;
        int client_write_shutdown = 0;
        int server_write_shutdown = 0;

        /*
         * Tunnels are full-duplex: EOF in one direction must not discard
         * data still arriving in the other direction.
         */
        for (;;) {
                pollfd_struct fds[2] = {0};
                fds[0].fd = connptr->client_fd;
                fds[1].fd = connptr->server_fd;

                if (buffer_size (connptr->sbuffer) > 0)
                        fds[0].events |= MYPOLL_WRITE;
                if (buffer_size (connptr->cbuffer) > 0)
                        fds[1].events |= MYPOLL_WRITE;
                if (!server_eof && buffer_space (connptr->sbuffer) > 0)
                        fds[1].events |= MYPOLL_READ;
                if (!client_eof && buffer_space (connptr->cbuffer) > 0)
                        fds[0].events |= MYPOLL_READ;

                ret = mypoll(fds, 2, conf->idletimeout);

                if (ret == 0) {
                        log_message (LOG_INFO,
                                     "Idle Timeout (after " SELECT_OR_POLL ")");
                                return;
                } else if (ret < 0) {
                        log_message (LOG_ERR,
                                     "relay_connection: " SELECT_OR_POLL "() error \"%s\". "
                                     "Closing connection (client_fd:%d, server_fd:%d)",
                                     strerror (errno), connptr->client_fd,
                                     connptr->server_fd);
                        return;
                }

                if (fds[1].revents & MYPOLL_READ) {
                        int eof;

                        bytes_received =
                            read_buffer (connptr->server_fd, connptr->sbuffer,
                                         &eof);
                        if (bytes_received < 0) {
                                if (tunnel && eof)
                                        server_eof = 1;
                                else
                                        break;
                        } else {
                                connptr->content_length.server -= bytes_received;
                                if (connptr->content_length.server == 0)
                                        break;
                        }

                }
                if (fds[0].revents & MYPOLL_READ) {
                        int eof;

                        if (read_buffer (connptr->client_fd, connptr->cbuffer,
                                         &eof) < 0) {
                                if (tunnel && eof)
                                        client_eof = 1;
                                else
                                        break;
                        }
                }
                if ((fds[1].revents & MYPOLL_WRITE)
                    && write_buffer (connptr->server_fd, connptr->cbuffer) < 0) {
                        break;
                }
                if ((fds[0].revents & MYPOLL_WRITE)
                    && write_buffer (connptr->client_fd, connptr->sbuffer) < 0) {
                        break;
                }

                if (tunnel && client_eof && !server_write_shutdown
                    && buffer_size (connptr->cbuffer) == 0) {
                        shutdown (connptr->server_fd, SHUT_WR);
                        server_write_shutdown = 1;
                }
                if (tunnel && server_eof && !client_write_shutdown
                    && buffer_size (connptr->sbuffer) == 0) {
                        shutdown (connptr->client_fd, SHUT_WR);
                        client_write_shutdown = 1;
                }
                if (tunnel && client_eof && server_eof
                    && buffer_size (connptr->cbuffer) == 0
                    && buffer_size (connptr->sbuffer) == 0) {
                        break;
                }
        }

        while (buffer_size (connptr->sbuffer) > 0) {
                if (write_buffer (connptr->client_fd, connptr->sbuffer) < 0)
                        break;
        }
        shutdown (connptr->client_fd, SHUT_WR);

        /*
         * Try to send any remaining data to the server if we can.
         */
        while (buffer_size (connptr->cbuffer) > 0) {
                if (write_buffer (connptr->server_fd, connptr->cbuffer) < 0)
                        break;
        }
        if (tunnel && client_eof && !server_write_shutdown)
                shutdown (connptr->server_fd, SHUT_WR);

        return;
}

#ifdef UPSTREAM_SUPPORT
/* reply codes of RFC 1928, section 6 */
static const char *socks5_reply_string (unsigned char code)
{
	static const char *msg[] = {
		"succeeded",
		"general SOCKS server failure",
		"connection not allowed by ruleset",
		"network unreachable",
		"host unreachable",
		"connection refused",
		"TTL expired",
		"command not supported",
		"address type not supported",
	};
	return code < sizeof msg / sizeof msg[0] ? msg[code] : "unknown error";
}

/* reply codes of SOCKS4 */
static const char *socks4_reply_string (unsigned char code)
{
	switch (code) {
	case 91: return "request rejected or failed";
	case 92: return "rejected, SOCKS server cannot connect to identd";
	case 93: return "rejected, identd reports a different user id";
	default: return "unknown error";
	}
}

static int
connect_to_upstream_proxy(struct conn_s *connptr, struct request_s *request)
{
	unsigned len;
	unsigned char buff[512]; /* won't use more than 7 + 255 */
	unsigned short port;
	size_t ulen, passlen;
	const char *err;
	char detail[160];

	struct upstream *cur_upstream = connptr->upstream_proxy;

	ulen = cur_upstream->ua.user ? strlen(cur_upstream->ua.user) : 0;
	passlen = cur_upstream->pass ? strlen(cur_upstream->pass) : 0;


	log_message(LOG_CONN,
		    "Established connection to %s proxy \"%s\" using file descriptor %d.",
		    proxy_type_name(cur_upstream->type), cur_upstream->host, connptr->server_fd);

	if (cur_upstream->type == PT_SOCKS4) {

		buff[0] = 4; /* socks version */
		buff[1] = 1; /* connect command */
		port = htons(request->port);
		memcpy(&buff[2], &port, 2); /* dest port */
		memcpy(&buff[4], "\0\0\0\1" /* socks4a fake ip */
				 "\0" /* user */, 5);
		len = strlen(request->host);
		if(len>255) {
			err = "host name too long for SOCKS";
			goto fail;
		}
		memcpy(&buff[9], request->host, len+1);
		if (9+len+1 != safe_write(connptr->server_fd, buff, 9+len+1))
			goto io_error;
		if (8 != safe_read(connptr->server_fd, buff, 8))
			goto io_error;
		if (buff[0]!=0) {
			err = "invalid reply from SOCKS server";
			goto fail;
		}
		if (buff[1]!=90) {
			err = socks4_reply_string(buff[1]);
			goto fail;
		}

	} else if (cur_upstream->type == PT_SOCKS5) {

		/* init */
		int n_methods = ulen ? 2 : 1;
		buff[0] = 5; /* socks version */
		buff[1] = n_methods; /* number of methods  */
		buff[2] = 0; /* no auth method */
		if (ulen) buff[3] = 2;  /* auth method -> username / password */
		if (2+n_methods != safe_write(connptr->server_fd, buff, 2+n_methods))
			goto io_error;
		if (2 != safe_read(connptr->server_fd, buff, 2))
			goto io_error;
		if (buff[0] == 5 && buff[1] == 0xff) {
			err = "SOCKS server accepts none of our authentication methods";
			goto fail;
		}
		if (buff[0] != 5 || (buff[1] != 0 && buff[1] != 2)) {
			err = "invalid reply from SOCKS server";
			goto fail;
		}

		if (buff[1] == 2) {
			/* authentication */
			char in[2];
			char out[515];
			char *cur = out;
			size_t c;
			*cur++ = 1;	/* version */
			c = ulen & 0xFF;
			*cur++ = c;
			memcpy(cur, cur_upstream->ua.user, c);
			cur += c;
			c = passlen & 0xFF;
			*cur++ = c;
			memcpy(cur, cur_upstream->pass, c);
			cur += c;

			if((cur - out) != safe_write(connptr->server_fd, out, cur - out))
				goto io_error;

			if(2 != safe_read(connptr->server_fd, in, 2))
				goto io_error;
			if(in[1] != 0 || !(in[0] == 5 || in[0] == 1)) {
				err = "SOCKS authentication failed";
				goto fail;
			}
		}
		/* connect */
		buff[0] = 5; /* socks version */
		buff[1] = 1; /* connect */
		buff[2] = 0; /* reserved */
		buff[3] = 3; /* domainname */
		len=strlen(request->host);
		if(len>255) {
			err = "host name too long for SOCKS";
			goto fail;
		}
		buff[4] = len; /* length of domainname */
		memcpy(&buff[5], request->host, len); /* dest ip */
		port = htons(request->port);
		memcpy(&buff[5+len], &port, 2); /* dest port */
		if (7+len != safe_write(connptr->server_fd, buff, 7+len))
			goto io_error;
		if (4 != safe_read(connptr->server_fd, buff, 4))
			goto io_error;
		if (buff[0]!=5) {
			err = "invalid reply from SOCKS server";
			goto fail;
		}
		if (buff[1]!=0) {
			err = socks5_reply_string(buff[1]);
			goto fail;
		}
		switch(buff[3]) {
			case 1: len=4; break; /* ip v4 */
			case 4: len=16; break; /* ip v6 */
			case 3: /* domainname */
				if (1 != safe_read(connptr->server_fd, buff, 1))
					goto io_error;
				len = buff[0]; /* max = 255 */
				break;
			default:
				err = "invalid reply from SOCKS server";
				goto fail;
		}
		if (2+len != safe_read(connptr->server_fd, buff, 2+len))
			goto io_error;
	} else {
		err = "unknown upstream proxy type";
		goto fail;
	}

	if (connptr->connect_method == CM_TRUE)
		return 0;

	if (establish_http_connection(connptr, request) < 0)
		goto io_error;
	return 0;

io_error:
	/* a short read or write: the server closed the connection or failed */
	err = "connection to the SOCKS server failed";
fail:
	log_message (LOG_WARNING,
		     "%s proxy \"%s\" could not connect to %s: %s",
		     proxy_type_name(cur_upstream->type), cur_upstream->host,
		     request->host, err);
	snprintf (detail, sizeof detail,
		  "The upstream proxy could not connect to the requested "
		  "host: %s.", err);
	indicate_http_error (connptr, 502, "Unable to connect to upstream proxy",
			     "detail", detail, NULL);
	return -1;
}
#endif

/*
 * Establish a connection to the upstream proxy server.
 */
static int
connect_to_upstream (struct conn_s *connptr, struct request_s *request,
                     struct config_s *conf)
{
#ifndef UPSTREAM_SUPPORT
        /*
         * This function does nothing if upstream support was not compiled
         * into tinyproxy.
         */
        return -1;
#else
        char hostbuff[INET6_ADDRSTRLEN + 2];
        const char *host = format_host (request->host, hostbuff, sizeof hostbuff);
        char *combined_string;
        int len;

        struct upstream *cur_upstream = connptr->upstream_proxy;

        if (!cur_upstream) {
                log_message (LOG_WARNING,
                             "No upstream proxy defined for %s.",
                             request->host);
                indicate_http_error (connptr, 502,
                                     "Unable to connect to upstream proxy.");
                return -1;
        }

        connptr->server_fd =
            opensock (cur_upstream->host, cur_upstream->port,
                      connptr->server_ip_addr, conf);

        if (connptr->server_fd < 0) {
                log_message (LOG_WARNING,
                             "Could not connect to upstream proxy.");
                indicate_http_error (connptr, 502,
                                     "Unable to connect to upstream proxy",
                                     "detail",
                                     "A network error occurred while trying to "
                                     "connect to the upstream web proxy.",
                                     NULL);
                return -1;
        }

	if (cur_upstream->type != PT_HTTP)
		return connect_to_upstream_proxy(connptr, request);

        log_message (LOG_CONN,
                     "Established connection to upstream proxy \"%s\" "
                     "using file descriptor %d.",
                     cur_upstream->host, connptr->server_fd);

        /*
         * We need to re-write the "path" part of the request so that we
         * can reuse the establish_http_connection() function. It expects a
         * method and path.
         */
        if (connptr->connect_method == CM_TRUE) {
                len = strlen (host) + 7;

                combined_string = (char *) safemalloc (len);
                if (!combined_string) {
                        return -1;
                }

                snprintf (combined_string, len, "%s:%d", host,
                          request->port);
        } else {
                len = strlen (host) + strlen (request->path) + 14;
                combined_string = (char *) safemalloc (len);
                if (!combined_string) {
                        return -1;
                }

                snprintf (combined_string, len, "http://%s:%d%s", host,
                          request->port, request->path);
        }

        if (request->path)
                safefree (request->path);
        request->path = combined_string;

        return establish_http_connection (connptr, request);
#endif
}

/* this function "drains" remaining bytes in the read pipe from
   the client. it's usually only called on error before displaying
   an error code/page. */
static int
get_request_entity(struct conn_s *connptr, struct config_s *conf)
{
        int ret;
        pollfd_struct fds[1] = {0};

        fds[0].fd = connptr->client_fd;
        fds[0].events |= MYPOLL_READ;

        ret = mypoll(fds, 1, conf->idletimeout);

        if (ret == -1) {
                log_message (LOG_ERR,
                             "Error calling " SELECT_OR_POLL " on client fd %d: %s",
                             connptr->client_fd, strerror(errno));
        } else if (ret == 0) {
               log_message (LOG_INFO, "no entity");
        } else if (ret == 1 && (fds[0].revents & MYPOLL_READ)) {
                ssize_t nread;
                nread = read_buffer (connptr->client_fd, connptr->cbuffer, NULL);
                if (nread < 0) {
                        log_message (LOG_ERR,
                                     "Error reading readable client_fd %d (%s)",
                                     connptr->client_fd, strerror(errno));
                        ret = -1;
                } else {
                        log_message (LOG_INFO,
                                     "Read request entity of %ld bytes",
                                     (long) nread);
                        ret = 0;
                }
        } else {
                log_message (LOG_ERR, "strange situation after " SELECT_OR_POLL ": "
                             "ret = %d, but client_fd (%d) is not readable...",
                             ret, connptr->client_fd);
                ret = -1;
        }

        return ret;
}

static void handle_connection_failure(struct conn_s *connptr, int got_headers,
                                      struct config_s *conf)
{
        /*
         * First, get the body if there is one.
         * If we don't read all there is from the socket first,
         * it is still marked for reading and we won't be able
         * to send our data properly.
         */
        if (!got_headers && get_request_entity (connptr, conf) < 0) {
                log_message (LOG_WARNING,
                             "Could not retrieve request entity");
                indicate_http_error (connptr, 400, "Bad Request",
                                     "detail",
                                     "Could not retrieve the request entity "
                                     "the client.", NULL);
                update_stats (STAT_BADCONN);
        }

        if (connptr->error_variables) {
                send_http_error_message (connptr);
        } else if (connptr->show_stats) {
                showstats (connptr);
        }
}

static void auth_error(struct conn_s *connptr, int code, int auth_provided) {
        const char *tit = code == 401 ? "Unauthorized" : "Proxy Authentication Required";
        const char *msg = code == 401 ?
        "The administrator of this proxy has not configured it to service requests from you." :
        "This proxy requires authentication.";

        update_stats (STAT_DENIED);
        log_message (LOG_INFO,
                     auth_provided ?
                     "Failed auth attempt (file descriptor: %d), ip %s" :
                     "Authentication required (file descriptor: %d), ip %s",
                     connptr->client_fd,
                     connptr->client_ip_addr);
        indicate_http_error (connptr, code, tit, "detail", msg, NULL);
}

/*
 * This is the main drive for each connection.
 * this function is called directly from child_thread() with the newly
 * received fd from accept().
 */
void handle_connection (struct conn_s *connptr, union sockaddr_union* addr)
{

#define HC_FAIL() \
        do {handle_connection_failure(connptr, got_headers, conf); goto done;} \
        while(0)

        struct config_s *conf = config; /* a reload may replace config */
        int got_headers = 0, fd = connptr->client_fd;
        int client_headers_ret;
        size_t i;
        struct request_s *request = NULL;
        pseudomap *hashofheaders = NULL;

        char sock_ipaddr[IP_LENGTH];
        char peer_ipaddr[IP_LENGTH];

        set_socket_timeout(fd, conf);

        if (conf->client_uses_proxyproto && read_proxy_line (connptr, addr)) {
                close (fd);
                return;
        }

        getpeer_information (addr, peer_ipaddr, sizeof(peer_ipaddr));

        if (conf->bindsame)
                getsock_ip (fd, sock_ipaddr);

        log_message (LOG_CONN, conf->bindsame ?
                     "Connect (file descriptor %d): %s at [%s]" :
                     "Connect (file descriptor %d): %s",
                     fd, peer_ipaddr, sock_ipaddr);

        if(!conn_init_contents (connptr, peer_ipaddr,
                                   conf->bindsame ? sock_ipaddr : NULL)) {
                close (fd);
                return;
        }

        if (connection_loops (addr))  {
                log_message (LOG_CONN,
                             "Prevented endless loop (file descriptor %d): %s",
                             fd, peer_ipaddr);

                indicate_http_error(connptr, 400, "Bad Request",
                                    "detail",
                                    "You tried to connect to the "
                                    "machine the proxy is running on",
                                    NULL);
                HC_FAIL();
        }


        if (check_acl (peer_ipaddr, addr, conf->access_list) <= 0) {
                update_stats (STAT_DENIED);
                indicate_http_error (connptr, 403, "Access denied",
                                     "detail",
                                     "The administrator of this proxy has not configured "
                                     "it to service requests from your host.",
                                     NULL);
                HC_FAIL();
        }

        if (read_request_line (connptr) < 0) {
                update_stats (STAT_BADCONN);
                goto done;
        }

        /*
         * The "hashofheaders" store the client's headers.
         */
        hashofheaders = pseudomap_create ();
        if (hashofheaders == NULL) {
                update_stats (STAT_BADCONN);
                indicate_http_error (connptr, 503, "Internal error",
                                     "detail",
                                     "An internal server error occurred while processing "
                                     "your request. Please contact the administrator.",
                                     NULL);
                HC_FAIL();
        }

        /*
         * Get all the headers from the client in a big hash.
         */
        if (get_all_headers (connptr->client_fd, hashofheaders) < 0) {
                log_message (LOG_WARNING,
                             "Could not retrieve all the headers from the client");
                indicate_http_error (connptr, 400, "Bad Request",
                                     "detail",
                                     "Could not retrieve all the headers from "
                                     "the client.", NULL);
                update_stats (STAT_BADCONN);
                HC_FAIL();
        }
        got_headers = 1;

        if (conf->basicauth_list != NULL) {
                char *authstring;
                int failure = 1, stathost_connect = 0;
                authstring = pseudomap_find (hashofheaders, "proxy-authorization");

                if (!authstring && conf->stathost) {
                        authstring = pseudomap_find (hashofheaders, "host");
                        if (authstring && is_stathost(conf, authstring)) {
                                authstring = pseudomap_find (hashofheaders, "authorization");
                                stathost_connect = 1;
                        } else authstring = 0;
                }

                if (!authstring) {
                        auth_error(connptr, stathost_connect ? 401 : 407, 0);
                        HC_FAIL();
                }
                if ( /* currently only "basic" auth supported,
                        scheme is case-insensitive (RFC 7235 2.1) */
                        strncasecmp(authstring, "Basic ", 6) == 0 &&
                        basicauth_check (conf->basicauth_list, authstring + 6) == 1)
                                failure = 0;
                if(failure) {
                        auth_error(connptr, stathost_connect ? 401 : 407, 1);
                        HC_FAIL();
                }
                pseudomap_remove (hashofheaders, "proxy-authorization");
        }

        /*
         * Add any user-specified headers (AddHeader directive) to the
         * outgoing HTTP request.
         */
        if (conf->add_headers)
        for (i = 0; i < sblist_getsize (conf->add_headers); i++) {
                http_header_t *header = sblist_get (conf->add_headers, i);

                pseudomap_append (hashofheaders, header->name, header->value);
        }

        request = process_request (connptr, hashofheaders, conf);
        if (!request) {
                if (!connptr->show_stats) {
                        update_stats (STAT_BADCONN);
                }
                HC_FAIL();
        }

        if (pseudomap_find (hashofheaders, "upgrade") &&
            header_has_token (hashofheaders, "connection", "upgrade"))
                connptr->connect_method = CM_UPGRADE;

        {
                char *dot = hostspec_strip_trailing_dot (request->host);
                connptr->upstream_proxy = UPSTREAM_HOST (conf, request->host);
                if (dot)
                        *dot = '.';
        }
        if (connptr->upstream_proxy != NULL) {
                if (connect_to_upstream (connptr, request, conf) < 0) {
                        HC_FAIL();
                }
        } else {
                connptr->server_fd = opensock (request->host, request->port,
                                               connptr->server_ip_addr, conf);
                if (connptr->server_fd < 0) {
                        indicate_http_error (connptr, 500, "Unable to connect",
                                             "detail",
                                             PACKAGE_NAME " "
                                             "was unable to connect to the remote web server.",
                                             "error", strerror (errno), NULL);
                        HC_FAIL();
                }

                log_message (LOG_CONN,
                             "Established connection to host \"%s\" using "
                             "file descriptor %d.", request->host,
                             connptr->server_fd);

                if ((connptr->connect_method == CM_FALSE ||
                     connptr->connect_method == CM_UPGRADE) &&
                    establish_http_connection (connptr, request) < 0)
                        HC_FAIL();
        }

        client_headers_ret = process_client_headers (connptr, hashofheaders);
        if (client_headers_ret < 0) {
                update_stats (STAT_BADCONN);
                log_message (LOG_INFO,
                             "process_client_headers failed: %s. host \"%s\" using "
                             "file descriptor %d.", strerror(errno),
                             request->host,
                             connptr->server_fd);

                HC_FAIL();
        }

        if (connptr->connect_method == CM_UPGRADE) {
                /* The server response and upgraded stream are relayed verbatim. */
        } else if (!connptr->connect_method || UPSTREAM_IS_HTTP(connptr)) {
                if (client_headers_ret != 1 &&
                    process_server_headers (connptr) < 0) {
                        update_stats (STAT_BADCONN);
                        log_message (LOG_INFO,
                             "process_server_headers failed: %s. host \"%s\" using "
                             "file descriptor %d.", strerror(errno),
                             request->host,
                             connptr->server_fd);

                        HC_FAIL();
                }
        } else {
                if (send_connect_method_response (connptr) < 0) {
                        log_message (LOG_ERR,
                                     "handle_connection: Could not send CONNECT"
                                     " method greeting to client.");
                        update_stats (STAT_BADCONN);
                        HC_FAIL();
                }
        }

        relay_connection (connptr, conf);

        log_message (LOG_INFO,
                     "Closed connection between local client (fd:%d) "
                     "and remote client (fd:%d)",
                     connptr->client_fd, connptr->server_fd);

done:
        free_request_struct (request);
        pseudomap_destroy (hashofheaders);
        conn_destroy_contents (connptr);
        return;
#undef HC_FAIL
}
