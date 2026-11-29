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
#include "../src/neo4j-client.h"
#include "../src/util.h"
#include "../src/iostream.h"
#include "../src/network.h"
#ifndef _WIN32
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <check.h>
#include <errno.h>
#include <limits.h>
#include <string.h>


START_TEST (test_neo4j_dirname)
{
    char buf[256];
    ck_assert_int_eq(neo4j_dirname("/foo/bar.baz/", NULL, 0), 4);
    ck_assert_int_eq(neo4j_dirname("/foo/bar.baz/", buf, sizeof(buf)), 4);
    ck_assert_str_eq(buf, "/foo");

    ck_assert_int_eq(neo4j_dirname("foo/bar.baz/", NULL, 0), 3);
    ck_assert_int_eq(neo4j_dirname("foo/bar.baz/", buf, sizeof(buf)), 3);
    ck_assert_str_eq(buf, "foo");

    ck_assert_int_eq(neo4j_dirname("foo", NULL, 0), 1);
    ck_assert_int_eq(neo4j_dirname("foo", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, ".");

    ck_assert_int_eq(neo4j_dirname("////", NULL, 0), 1);
    ck_assert_int_eq(neo4j_dirname("////", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, "/");

    ck_assert_int_eq(neo4j_dirname("", NULL, 0), 1);
    ck_assert_int_eq(neo4j_dirname("", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, ".");

    ck_assert_int_eq(neo4j_dirname(NULL, NULL, 0), 1);
    ck_assert_int_eq(neo4j_dirname(NULL, buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, ".");
}
END_TEST


START_TEST (test_neo4j_basename)
{
    char buf[256];
    ck_assert_int_eq(neo4j_basename("/foo/bar.baz/", NULL, 0), 7);
    ck_assert_int_eq(neo4j_basename("/foo/bar.baz/", buf, sizeof(buf)), 7);
    ck_assert_str_eq(buf, "bar.baz");

    ck_assert_int_eq(neo4j_basename("bar.baz/", NULL, 0), 7);
    ck_assert_int_eq(neo4j_basename("bar.baz/", buf, sizeof(buf)), 7);
    ck_assert_str_eq(buf, "bar.baz");

    ck_assert_int_eq(neo4j_basename("bar.baz", NULL, 0), 7);
    ck_assert_int_eq(neo4j_basename("bar.baz", buf, sizeof(buf)), 7);
    ck_assert_str_eq(buf, "bar.baz");

    ck_assert_int_eq(neo4j_basename("a", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, "a");
    ck_assert_int_eq(neo4j_basename("a/", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, "a");
    ck_assert_int_eq(neo4j_basename("/a", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, "a");

    ck_assert_int_eq(neo4j_basename("////", NULL, 0), 1);
    ck_assert_int_eq(neo4j_basename("////", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, "/");

    ck_assert_int_eq(neo4j_basename("", NULL, 0), 1);
    ck_assert_int_eq(neo4j_basename("", buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, ".");

    ck_assert_int_eq(neo4j_basename(NULL, NULL, 0), 1);
    ck_assert_int_eq(neo4j_basename(NULL, buf, sizeof(buf)), 1);
    ck_assert_str_eq(buf, ".");
}
END_TEST


START_TEST (test_strcasecmp_indep)
{
    ck_assert_int_eq(strcasecmp_indep(
                "Fear and loathing",
                "Fear and loathing"), 0);
    ck_assert_int_eq(strcasecmp_indep(
                "the rum diary",
                "THE rum DIARY"), 0);
    ck_assert_int_lt(strcasecmp_indep(
                "She rum diary",
                "the rum DIARY"), 0);
    ck_assert_int_gt(strcasecmp_indep(
                "the sum diary",
                "THe rum DIARY"), 0);
    ck_assert_int_lt(strcasecmp_indep(
                "Fear and loathing",
                "Fear and loathing2"), 0);
    ck_assert_int_gt(strcasecmp_indep(
                "Fear and loathing ",
                "Fear and loathing"), 0);
}
END_TEST


START_TEST (test_strncasecmp_indep)
{
    ck_assert_int_eq(strncasecmp_indep(
                "Fear and loathing",
                "Fear and loathing", 99), 0);
    ck_assert_int_eq(strncasecmp_indep(
                "the rum diary",
                "THE rum DIARY", 99), 0);
    ck_assert_int_lt(strncasecmp_indep(
                "She rum diary",
                "the rum DIARY", 99), 0);
    ck_assert_int_gt(strncasecmp_indep(
                "the sum diary",
                "THe rum DIARY", 99), 0);
    ck_assert_int_lt(strncasecmp_indep(
                "Fear and loathing",
                "Fear and loathing2", 99), 0);
    ck_assert_int_gt(strncasecmp_indep(
                "Fear and loathing ",
                "Fear and loathing", 99), 0);
    ck_assert_int_eq(strncasecmp_indep(
                "Fear and loathing",
                "The RUM diary", 0), 0);
    ck_assert_int_eq(strncasecmp_indep(
                "Fear and loathing",
                "Fear and loathing on the campaign trail", 17), 0);
    ck_assert_int_eq(strncasecmp_indep(
                "Fear and loathing in las vegas",
                "Fear and loathing on the campaign trail", 5), 0);
}
END_TEST


START_TEST (test_hostname_matching)
{
    ck_assert(hostname_matches("neo4j.com", "neo4j.com"));
    ck_assert(hostname_matches("test.neo4j.com", "*.neo4j.com"));
    ck_assert(hostname_matches("test.neo4j.com", "*st.neo4j.com"));
    ck_assert(hostname_matches("test.neo4j.com", "te*.neo4j.com"));
    ck_assert(hostname_matches("test.neo4j.com", "t*t.neo4j.com"));
    ck_assert(!hostname_matches("neo4j.com", "google.com"));
    ck_assert(!hostname_matches("test.neo4j.com", "*.google.com"));
    ck_assert(!hostname_matches("neo4j.com", "neo4j.net"));
    ck_assert(!hostname_matches("status.neo4j.com", "*st.neo4j.com"));
    ck_assert(!hostname_matches("status.neo4j.com", "te*.neo4j.com"));
    ck_assert(!hostname_matches("test.neo4j.com", "tes*t.neo4j.com"));
}
END_TEST


// #6: a zero-length iovector after the skip point must be dropped alone; the next one must be kept and no
// destination slot left unwritten.
START_TEST (test_iov_skip_drops_only_zero_length)
{
    char a[4], b[4], c[4];
    struct iovec siov[4] = {
        { a, sizeof(a) }, { b, 0 }, { c, sizeof(c) }, { a, 2 } };
    struct iovec diov[4];
    memset(diov, 0xA5, sizeof(diov));
    unsigned int n = iov_skip(diov, siov, 4, 1);
    ck_assert_uint_eq(n, 3);
    ck_assert_ptr_eq(diov[0].iov_base, a + 1);
    ck_assert_uint_eq(diov[0].iov_len, 3);
    ck_assert_ptr_eq(diov[1].iov_base, c);
    ck_assert_uint_eq(diov[1].iov_len, sizeof(c));
    ck_assert_ptr_eq(diov[2].iov_base, a);
    ck_assert_uint_eq(diov[2].iov_len, 2);
    ck_assert_uint_eq(iovlen(diov, n), 3 + sizeof(c) + 2);
}
END_TEST


static ssize_t failing_readv(struct neo4j_iostream *self, const struct iovec *iov, unsigned int iovcnt)
{
    errno = EIO;
    return -1;
}


// #7: readv_all/writev_all must report 0 bytes when the first call fails, not leave *received unwritten
// (chunking_iostream reads it on that path).
START_TEST (test_readv_all_reports_zero_on_first_failure)
{
    struct neo4j_iostream ios;
    memset(&ios, 0, sizeof(ios));
    ios.readv = failing_readv;
    ios.writev = (ssize_t (*)(struct neo4j_iostream *, const struct iovec *, unsigned int))failing_readv;
    char buf[8];
    struct iovec iov[1] = { { buf, sizeof(buf) } };
    size_t received = 12345;
    ck_assert_int_eq(neo4j_ios_readv_all(&ios, iov, 1, &received), -1);
    ck_assert_int_eq(errno, EIO);
    ck_assert_uint_eq(received, 0);
    size_t written = 12345;
    ck_assert_int_eq(neo4j_ios_writev_all(&ios, iov, 1, &written), -1);
    ck_assert_uint_eq(written, 0);
}
END_TEST


#ifndef _WIN32
// #14: clearing must keep every other flag and setting must stick (the old `&= flags_to_clear` zeroed them all,
// so the socket never went non-blocking and connect_timeout did nothing).
START_TEST (test_update_socket_flags_masks)
{
    int sv[2];
    ck_assert_int_eq(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    ck_assert_int_eq(update_socket_flags(sv[0], O_NONBLOCK, 0, NULL), 0);
    ck_assert(fcntl(sv[0], F_GETFL, 0) & O_NONBLOCK);
    ck_assert_int_eq(update_socket_flags(sv[0], 0, 0, NULL), 0);
    ck_assert(fcntl(sv[0], F_GETFL, 0) & O_NONBLOCK);
    ck_assert_int_eq(update_socket_flags(sv[0], 0, O_NONBLOCK, NULL), 0);
    ck_assert(!(fcntl(sv[0], F_GETFL, 0) & O_NONBLOCK));
    close(sv[0]);
    close(sv[1]);
}
END_TEST
#endif


#ifndef _WIN32
// #14: keepalive, I/O timeout and connect timeout reach the socket. With connect_timeout set, the connect runs
// non-blocking and the socket must come back blocking; a silent peer must fail a read with EAGAIN, not hang.
START_TEST (test_tcp_socket_options_applied)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    ck_assert_int_ge(lfd, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ck_assert_int_eq(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ck_assert_int_eq(listen(lfd, 1), 0);
    socklen_t alen = sizeof(addr);
    ck_assert_int_eq(getsockname(lfd, (struct sockaddr *)&addr, &alen), 0);
    char port[16];
    snprintf(port, sizeof(port), "%u", (unsigned)ntohs(addr.sin_port));

    neo4j_config_t *config = neo4j_new_config();
    ck_assert(neo4j_config_get_tcp_keepalive(config));
    ck_assert_int_eq(neo4j_config_set_connect_timeout(config, 5), 0);
    ck_assert_int_eq(neo4j_config_set_io_timeout(config, 200), 0);
    ck_assert_int_eq(neo4j_config_set_tcp_keepalive(config, true, 30, 5, 4), 0);

    int fd = neo4j_connect_tcp_socket("127.0.0.1", port, config, NULL);
    ck_assert_int_ge(fd, 0);
    ck_assert(!(fcntl(fd, F_GETFL, 0) & O_NONBLOCK));

    int v = 0;
    socklen_t vlen = sizeof(v);
    ck_assert_int_eq(getsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &v, &vlen), 0);
    ck_assert_int_ne(v, 0);
#ifdef TCP_KEEPIDLE
    vlen = sizeof(v);
    ck_assert_int_eq(getsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &v, &vlen), 0);
    ck_assert_int_eq(v, 30);
#endif
#ifdef TCP_KEEPCNT
    vlen = sizeof(v);
    ck_assert_int_eq(getsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &v, &vlen), 0);
    ck_assert_int_eq(v, 4);
#endif
    char b;
    ck_assert_int_eq(read(fd, &b, 1), -1);
    ck_assert(errno == EAGAIN || errno == EWOULDBLOCK);

    close(fd);
    close(lfd);
    neo4j_config_free(config);
}
END_TEST
#endif


TCase* util_tcase(void)
{
    TCase *tc = tcase_create("util");
    tcase_add_test(tc, test_neo4j_dirname);
    tcase_add_test(tc, test_neo4j_basename);
    tcase_add_test(tc, test_strcasecmp_indep);
    tcase_add_test(tc, test_strncasecmp_indep);
    tcase_add_test(tc, test_hostname_matching);
    tcase_add_test(tc, test_iov_skip_drops_only_zero_length);
    tcase_add_test(tc, test_readv_all_reports_zero_on_first_failure);
#ifndef _WIN32
    tcase_add_test(tc, test_update_socket_flags_masks);
    tcase_add_test(tc, test_tcp_socket_options_applied);
#endif
    return tc;
}
