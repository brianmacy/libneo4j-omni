/* vi:set ts=4 sw=4 expandtab:
 *
 * Copyright 2016, Chris Leishman (http://github.com/cleishm)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "../../config.h"
#include "network.h"
#include "logging.h"
#include "util.h"
#include <assert.h>
#include <errno.h>
#ifdef _WIN32
#include "win32_compat.h"
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <limits.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#endif

#ifdef _WIN32
#define NEO4J_SOCKOPT_FD(fd) ((SOCKET)(fd))
#define NEO4J_SOCKOPT_VAL(p) ((char *)(p))
#else
#define NEO4J_SOCKOPT_FD(fd) fd
#define NEO4J_SOCKOPT_VAL(p) p
#endif

static void init_getaddrinfo_hints(struct addrinfo *hints);
static int unsupported_sock_error(int err);
static void set_socket_options(int fd, const neo4j_config_t *config,
        neo4j_logger_t *logger);
static void set_keepalive_timing(int fd, unsigned int idle,
        unsigned int interval, unsigned int count, neo4j_logger_t *logger);
static int connect_with_timeout(int fd, const struct sockaddr *address,
        socklen_t address_len, time_t timeout, neo4j_logger_t *logger);
#ifdef _WIN32
static int win32_set_nonblocking(int fd, bool nonblocking,
        neo4j_logger_t *logger);
#else
static int wait_writable(int fd, time_t timeout);
#endif
static void close_socket(int fd);


int neo4j_connect_tcp_socket(const char *hostname, const char *servname,
        const neo4j_config_t *config, neo4j_logger_t *logger)
{
    REQUIRE(hostname != NULL, -1);

    struct addrinfo hints;
    struct addrinfo *candidate_addresses = NULL;
    int err = 0;

    init_getaddrinfo_hints(&hints);
    err = getaddrinfo(hostname, servname, &hints, &candidate_addresses);
    if (err)
    {
        errno = NEO4J_UNKNOWN_HOST;
        return -1;
    }

    int fd = -1;
    struct addrinfo *addr;
    for (addr = candidate_addresses; addr != NULL; addr = addr->ai_next)
    {
#ifdef _WIN32
        SOCKET s = socket(addr->ai_family, addr->ai_socktype,
                addr->ai_protocol);
        if (s == INVALID_SOCKET)
        {
            neo4j_win32_wsa_fail();
            fd = -1;
        }
        else
        {
            /* see win32_compat.h: SOCKET values fit in an int */
            fd = (int)s;
        }
#else
        fd = socket(addr->ai_family, addr->ai_socktype, addr->ai_protocol);
#endif
        if (fd < 0)
        {
            if (!unsupported_sock_error(errno))
                continue;
            neo4j_log_error_errno(logger, "socket");
            freeaddrinfo(candidate_addresses);
            return -1;
        }

        set_socket_options(fd, config, logger);

        char hostnum[NI_MAXHOST];
        char servnum[NI_MAXSERV];
        err = getnameinfo(addr->ai_addr, addr->ai_addrlen,
                hostnum, sizeof(hostnum), servnum, sizeof(servnum),
                NI_NUMERICHOST | NI_NUMERICSERV);
        if (err)
        {
            neo4j_log_error(logger, "getnameinfo: %s", gai_strerror(err));
            close_socket(fd);
            freeaddrinfo(candidate_addresses);
            errno = NEO4J_UNEXPECTED_ERROR;
            return -1;
        }

        neo4j_log_debug(logger, "attempting connection to %s [%s]",
                hostnum, servnum);

        err = connect_with_timeout(fd, addr->ai_addr, addr->ai_addrlen,
                    config->connect_timeout, logger);
        if (err == 0)
        {
            break;
        }
        else if (err < 0)
        {
            int errsv = errno;
            close_socket(fd);
            freeaddrinfo(candidate_addresses);
            errno = errsv;
            return -1;
        }

        char ebuf[256];
        neo4j_log_info(logger, "connection to %s [%s] failed: %s",
                hostnum, servnum, neo4j_strerror(errno, ebuf, sizeof(ebuf)));

        close_socket(fd);
        fd = -1;
    }

    freeaddrinfo(candidate_addresses);
    return fd;
}


void init_getaddrinfo_hints(struct addrinfo *hints)
{
    memset(hints, 0, sizeof(struct addrinfo));
    hints->ai_family = PF_UNSPEC;
    hints->ai_socktype = SOCK_STREAM;
    hints->ai_protocol = IPPROTO_TCP;
#ifdef HAVE_AI_ADDRCONFIG
    /* make calls to getaddrinfo send AAAA queries only if at least one
     * IPv6 interface is configured */
    hints->ai_flags |= AI_ADDRCONFIG;
#endif
}


inline int unsupported_sock_error(int err)
{
    return (err == EPFNOSUPPORT ||
            err == EAFNOSUPPORT ||
            err == EPROTONOSUPPORT ||
            err == ESOCKTNOSUPPORT ||
            err == ENOPROTOOPT);
}


void set_socket_options(int fd, const neo4j_config_t *config,
        neo4j_logger_t *logger)
{
    int option = 1;

#ifdef HAVE_SO_NOSIGPIPE
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &option, sizeof(int)))
    {
        neo4j_log_warn_errno(logger, "setsockopt");
        // continue
    }
#endif

    if ((option = config->so_sndbuf_size) > 0)
    {
        assert(option > 0);
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), SOL_SOCKET, SO_SNDBUF,
                    NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
        {
            neo4j_log_warn_errno(logger, "setsockopt");
            // continue
        }
    }

    if ((option = config->so_rcvbuf_size) > 0)
    {
        assert(option > 0);
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), SOL_SOCKET, SO_RCVBUF,
                    NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
        {
            neo4j_log_warn_errno(logger, "setsockopt");
            // continue
        }
    }

    // Bolt is request/response with small trailing messages (PULL after a RUN larger than the io send buffer goes
    // out as its own write). With Nagle on, that small write is held until the RUN bytes are ACKed, which costs a
    // full round trip per statement. Every official Bolt driver sets TCP_NODELAY; the library already coalesces a
    // burst into one flush, so Nagle buys nothing here.
    option = 1;
    if (setsockopt(NEO4J_SOCKOPT_FD(fd), IPPROTO_TCP, TCP_NODELAY,
                NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
    {
        neo4j_log_warn_errno(logger, "setsockopt(TCP_NODELAY)");
        // continue
    }

    if (config->tcp_keepalive)
    {
        option = 1;
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), SOL_SOCKET, SO_KEEPALIVE,
                    NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
        {
            neo4j_log_warn_errno(logger, "setsockopt(SO_KEEPALIVE)");
        }
        set_keepalive_timing(fd, config->tcp_keepalive_idle,
                config->tcp_keepalive_interval, config->tcp_keepalive_count,
                logger);
    }

    if (config->io_timeout_ms > 0)
    {
#ifdef _WIN32
        DWORD tv = (DWORD)config->io_timeout_ms;
#else
        struct timeval tv;
        tv.tv_sec = config->io_timeout_ms / 1000;
        tv.tv_usec = (config->io_timeout_ms % 1000) * 1000;
#endif
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), SOL_SOCKET, SO_RCVTIMEO,
                    NEO4J_SOCKOPT_VAL(&tv), sizeof(tv)) ||
            setsockopt(NEO4J_SOCKOPT_FD(fd), SOL_SOCKET, SO_SNDTIMEO,
                    NEO4J_SOCKOPT_VAL(&tv), sizeof(tv)))
        {
            neo4j_log_warn_errno(logger, "setsockopt(SO_RCVTIMEO/SO_SNDTIMEO)");
        }
    }
}


void set_keepalive_timing(int fd, unsigned int idle, unsigned int interval,
        unsigned int count, neo4j_logger_t *logger)
{
    int option;
    if ((option = (int)idle) > 0)
    {
#if defined(TCP_KEEPIDLE)
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), IPPROTO_TCP, TCP_KEEPIDLE,
                    NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
#elif defined(TCP_KEEPALIVE) && !defined(_WIN32)
        // macOS spells the idle time TCP_KEEPALIVE
        if (setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &option, sizeof(int)))
#else
        errno = ENOTSUP;
        if (1)
#endif
        {
            neo4j_log_warn_errno(logger, "setsockopt(keepalive idle)");
        }
    }
    if ((option = (int)interval) > 0)
    {
#if defined(TCP_KEEPINTVL)
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), IPPROTO_TCP, TCP_KEEPINTVL,
                    NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
#else
        errno = ENOTSUP;
        if (1)
#endif
        {
            neo4j_log_warn_errno(logger, "setsockopt(TCP_KEEPINTVL)");
        }
    }
    if ((option = (int)count) > 0)
    {
#if defined(TCP_KEEPCNT)
        if (setsockopt(NEO4J_SOCKOPT_FD(fd), IPPROTO_TCP, TCP_KEEPCNT,
                    NEO4J_SOCKOPT_VAL(&option), sizeof(int)))
#else
        errno = ENOTSUP;
        if (1)
#endif
        {
            neo4j_log_warn_errno(logger, "setsockopt(TCP_KEEPCNT)");
        }
    }
}


int connect_with_timeout(int fd, const struct sockaddr *address,
        socklen_t address_len, time_t timeout, neo4j_logger_t *logger)
{
#ifdef _WIN32
    struct timeval tv, *tvp = NULL;

    if (timeout > 0)
    {
        tv.tv_sec = timeout;
        tv.tv_usec = 0;
        tvp = &tv;
    }

    if (win32_set_nonblocking(fd, true, logger))
#else
    if (update_socket_flags(fd, O_NONBLOCK, 0, logger))
#endif
    {
        return -1;
    }

#ifdef _WIN32
    int err = connect((SOCKET)fd, address, address_len);
    if (err == SOCKET_ERROR)
    {
        neo4j_win32_wsa_fail();
    }
#else
    int err = connect(fd, address, address_len);
#endif

    if (err)
    {
#ifdef _WIN32
        /* a non-blocking Winsock connect reports WSAEWOULDBLOCK */
        if (errno != EINPROGRESS && errno != EWOULDBLOCK)
#else
        if (errno != EINPROGRESS)
#endif
        {
            return 1;
        }

#ifdef _WIN32
        /* Winsock reports a failed non-blocking connect in the EXCEPT set,
         * not the write set; select()'s first argument is ignored. */
        fd_set fdset, exceptset;
        FD_ZERO(&fdset);
        FD_SET((SOCKET)fd, &fdset);
        FD_ZERO(&exceptset);
        FD_SET((SOCKET)fd, &exceptset);

        err = select(0, NULL, &fdset, &exceptset, tvp);
        if (err == SOCKET_ERROR)
        {
            neo4j_win32_wsa_fail();
        }
#else
        err = wait_writable(fd, timeout);
#endif

        if (err < 0)
        {
            neo4j_log_error_errno(logger, "waiting for connect");
            return -1;
        }

        if (err == 0)
        {
            errno = ETIMEDOUT;
            return 1;
        }

        int option_value;
        socklen_t option_len = sizeof(option_value);
#ifdef _WIN32
        err = getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR,
                (char *)&option_value, &option_len);
        if (err == SOCKET_ERROR)
        {
            neo4j_win32_wsa_fail();
        }
#else
        err = getsockopt(fd, SOL_SOCKET, SO_ERROR, &option_value, &option_len);
#endif
        if (err)
        {
            neo4j_log_error_errno(logger, "getsockopt");
            return -1;
        }

        if (option_value != 0)
        {
#ifdef _WIN32
            /* SO_ERROR holds a WSA code on Windows */
            errno = neo4j_win32_wsa_to_errno(option_value);
#else
            errno = option_value;
#endif
            return 1;
        }
    }

#ifdef _WIN32
    if (win32_set_nonblocking(fd, false, logger))
#else
    if (update_socket_flags(fd, 0, O_NONBLOCK, logger))
#endif
    {
        return -1;
    }

    return 0;
}


void close_socket(int fd)
{
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    close(fd);
#endif
}


#ifndef _WIN32
// Wait until a non-blocking connect() finishes: 1 when it has (SO_ERROR holds the outcome), 0 on timeout, -1 on error.
// timeout is in seconds and 0 waits forever. poll(), not select(): an fd_set cannot hold a descriptor of FD_SETSIZE
// (1024) or higher. An interrupted wait resumes with the time that is left.
int wait_writable(int fd, time_t timeout)
{
    struct pollfd pfd = { .fd = fd, .events = POLLOUT };
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now))
    {
        return -1;
    }
    const long long deadline = (now.tv_sec + (long long)timeout) * 1000 + now.tv_nsec / 1000000;

    for (;;)
    {
        long long left = -1;
        if (timeout > 0)
        {
            left = deadline - (now.tv_sec * 1000LL + now.tv_nsec / 1000000);
            left = left < 0 ? 0 : (left > INT_MAX ? INT_MAX : left);
        }
        int n = poll(&pfd, 1, (int)left);
        if (n > 0 || (n == 0 && left < INT_MAX))
        {
            return n;
        }
        if (n < 0 && errno != EINTR)
        {
            return -1;
        }
        if (clock_gettime(CLOCK_MONOTONIC, &now))
        {
            return -1;
        }
    }
}
#endif


#ifdef _WIN32
int win32_set_nonblocking(int fd, bool nonblocking, neo4j_logger_t *logger)
{
    u_long mode = nonblocking ? 1 : 0;
    if (ioctlsocket((SOCKET)fd, FIONBIO, &mode) == SOCKET_ERROR)
    {
        neo4j_win32_wsa_fail();
        neo4j_log_error_errno(logger, "ioctlsocket");
        return -1;
    }
    return 0;
}
#else
int update_socket_flags(int fd, int flags_to_set, int flags_to_clear,
        neo4j_logger_t *logger)
{
    int arg;
    if ((arg = fcntl(fd, F_GETFL, 0)) < 0)
    {
        neo4j_log_error_errno(logger, "fcntl");
        return -1;
    }

    arg |= flags_to_set;
    arg &= ~flags_to_clear;

    if (fcntl(fd, F_SETFL, arg) < 0)
    {
        neo4j_log_error_errno(logger, "fcntl");
        return -1;
    }

    return 0;
}
#endif
