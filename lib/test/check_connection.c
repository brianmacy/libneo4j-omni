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
#include "../src/connection.h"
#include "../src/util.h"
#include "memiostream.h"
#include "../src/buffering_iostream.h"
#include <check.h>
#include <errno.h>
#ifndef _WIN32
#include "../src/network.h"
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/syscall.h>
#endif


struct received_response
{
    unsigned int condition;
    neo4j_message_type_t type;
};


#define EXPECTED_VERSIONS_DEFAULT \
    { htonl(0x000005), htonl(0x000404), htonl(0x000003), htonl(0x000001) }

#define STUB_FAILURE_CODE -99

static neo4j_iostream_t *stub_connect(
        struct neo4j_connection_factory *factory,
        const char *hostname, unsigned int port, neo4j_config_t *config,
        uint_fast32_t flags, struct neo4j_logger *logger);
static neo4j_iostream_t *stub_failing_connect(
        struct neo4j_connection_factory *factory,
        const char *hostname, unsigned int port, neo4j_config_t *config,
        uint_fast32_t flags, struct neo4j_logger *logger);
static int ios_noop_close(struct neo4j_iostream *self);


static neo4j_value_t empty_map;
static neo4j_value_t failure_metadata;
static neo4j_map_entry_t failure_metadata_entries[2];
static struct neo4j_logger_provider *logger_provider;
static ring_buffer_t *in_rb;
static ring_buffer_t *out_rb;
static neo4j_iostream_t *client_ios;
static neo4j_iostream_t *server_ios;
static struct neo4j_connection_factory stub_factory;
static const char *username = "user";
static const char *password = "pass";
static neo4j_config_t *config;
static int (*client_ios_close)(struct neo4j_iostream *self);
static neo4j_mpool_t mpool;
static uint_fast32_t stub_last_flags;


static void setup(void)
{
    empty_map = neo4j_map(NULL, 0);
    failure_metadata_entries[0] =
            neo4j_map_entry("code", neo4j_string("unknown"));
    failure_metadata_entries[1] =
            neo4j_map_entry("message", neo4j_string("unknown"));
    failure_metadata = neo4j_map(failure_metadata_entries, 2);

    logger_provider = neo4j_std_logger_provider(stderr, NEO4J_LOG_ERROR, 0);
    in_rb = rb_alloc(1024);
    out_rb = rb_alloc(1024);
    client_ios = neo4j_memiostream(in_rb, out_rb);
    client_ios_close = client_ios->close;
    client_ios->close = ios_noop_close;
    server_ios = neo4j_memiostream(out_rb, in_rb);

    stub_factory.tcp_connect = stub_connect;
    // a test may change the credentials stub_connect expects; restore them, or under CK_FORK=no (the
    // ASan run) every later test inherits that test's credentials
    username = "user";
    password = "pass";
    config = neo4j_new_config();
    neo4j_config_set_logger_provider(config, logger_provider);
    neo4j_config_set_connection_factory(config, &stub_factory);
    ck_assert_int_eq(neo4j_config_set_username(config, username), 0);
    ck_assert_int_eq(neo4j_config_set_password(config, password), 0);

    mpool = neo4j_std_mpool(config);
}


static void teardown(void)
{
    neo4j_config_free(config);
    client_ios_close(client_ios);
    neo4j_ios_close(server_ios);
    rb_free(in_rb);
    rb_free(out_rb);
    neo4j_mpool_drain(&mpool);
    neo4j_std_logger_provider_free(logger_provider);
}


neo4j_iostream_t *stub_connect(struct neo4j_connection_factory *factory,
        const char *hostname, unsigned int port, neo4j_config_t *config,
        uint_fast32_t flags, struct neo4j_logger *logger)
{
    if (strcmp(hostname, "localhost") != 0)
    {
        errno = EHOSTDOWN;
        return NULL;
    }
    if (port != 7687)
    {
        errno = ECONNRESET;
        return NULL;
    }
    if (strcmp(config->username, username) != 0 ||
            strcmp(config->password, password) != 0)
    {
        errno = NEO4J_INVALID_CREDENTIALS;
        return NULL;
    }
    stub_last_flags = flags;
    return client_ios;
}


neo4j_iostream_t *stub_failing_connect(
        struct neo4j_connection_factory *factory,
        const char *hostname, unsigned int port, neo4j_config_t *config,
        uint_fast32_t flags, struct neo4j_logger *logger)
{
    errno = STUB_FAILURE_CODE;
    return NULL;
}


// As stub_connect, but buffered like std_tcp_connect, so a test sees the writes the socket would see. The
// buffering stream does not close client_ios (teardown does).
static neo4j_iostream_t *stub_buffered_connect(struct neo4j_connection_factory *factory,
        const char *hostname, unsigned int port, neo4j_config_t *config,
        uint_fast32_t flags, struct neo4j_logger *logger)
{
    neo4j_iostream_t *ios = stub_connect(factory, hostname, port, config, flags, logger);
    return (ios == NULL)? NULL : neo4j_buffering_iostream(ios, false,
            neo4j_config_get_sndbuf_size(config), neo4j_config_get_rcvbuf_size(config));
}


static int ios_noop_close(struct neo4j_iostream *self)
{
    return 0;
}


static void queue_message(neo4j_iostream_t *ios, neo4j_message_type_t type,
        const neo4j_value_t *argv, uint16_t argc)
{
    int result = neo4j_message_send(ios, type, argv, argc, NULL, 0, 1024);
    ck_assert_int_eq(result, 0);
}


static neo4j_message_type_t recv_message(neo4j_iostream_t *ios,
        neo4j_mpool_t *mpool, const neo4j_value_t **argv, uint16_t *argc)
{
    neo4j_message_type_t type;
    int result = neo4j_message_recv(ios, mpool, &type, argv, argc);
    ck_assert_int_eq(result, 0);
    return type;
}


static int response_recv_callback(void *cdata, neo4j_message_type_t type,
        const neo4j_value_t *argv, uint16_t argc)
{
    struct received_response *resp = (struct received_response *)cdata;
    resp->condition = 0;
    resp->type = type;
    return 0;
}


START_TEST (test_connects_URI_and_sends_init)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    neo4j_map_entry_t init_metadata_entries[1];
    init_metadata_entries[0] =
        neo4j_map_entry("server", neo4j_string("neo4j/1.2.3"));
    neo4j_value_t map = neo4j_map(init_metadata_entries, 1);
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);
    ck_assert_ptr_eq(connection->iostream, client_ios);

    // check resulting connection
    ck_assert(!neo4j_credentials_expired(connection));
    ck_assert_str_eq(neo4j_server_id(connection), "neo4j/1.2.3");

    // check protocol HELLO was sent
    uint8_t expected_hello[4] = { 0x60, 0x60, 0xB0, 0x17 };
    uint8_t hello[4];
    rb_extract(out_rb, hello, 4);
    ck_assert(memcmp(hello, expected_hello, 4) == 0);

    // check expected versions was sent
    uint32_t expected_versions[4] = EXPECTED_VERSIONS_DEFAULT;
    uint32_t versions[4];
    rb_extract(out_rb, versions, 16);
    ck_assert(memcmp(versions, expected_versions, 16) == 0);

    // check content sent in INIT message
    const neo4j_value_t *argv;
    uint16_t argc;
    neo4j_message_type_t type = recv_message(server_ios, &mpool, &argv, &argc);
    ck_assert(type == NEO4J_INIT_MESSAGE);
    ck_assert_int_eq(argc, connection->version < 3? 2 : 1);

    char buf[256];
    if (connection->version < 3)
      {
        ck_assert(neo4j_type(argv[0]) == NEO4J_STRING);
        ck_assert_str_eq(neo4j_string_value(argv[0], buf, sizeof(buf)),
                         config->client_id);

        ck_assert(neo4j_type(argv[1]) == NEO4J_MAP);
      }
    else
      {
        ck_assert(neo4j_type(argv[0]) == NEO4J_MAP);
      }
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3?1:0], "scheme"), buf, sizeof(buf)),
            "basic");
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3?1:0], "principal"), buf, sizeof(buf)),
            "user");
    ck_assert_str_eq(neo4j_string_value(
             neo4j_map_get(argv[connection->version<3?1:0], "credentials"), buf, sizeof(buf)),
            "pass");

    neo4j_close(connection);
}
END_TEST


START_TEST (test_connects_URI_containing_credentials_and_sends_init)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    neo4j_map_entry_t init_metadata_entries[1];
    init_metadata_entries[0] =
        neo4j_map_entry("server", neo4j_string("neo4j/1.2.3"));
    neo4j_value_t map = neo4j_map(init_metadata_entries, 1);
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &map, 1); // INIT

    username = "john";
    password = "smith";
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://john:smith@localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);
    ck_assert_ptr_eq(connection->iostream, client_ios);

    // check resulting connection
    ck_assert(!neo4j_credentials_expired(connection));
    ck_assert_str_eq(neo4j_server_id(connection), "neo4j/1.2.3");

    // check protocol HELLO was sent
    uint8_t expected_hello[4] = { 0x60, 0x60, 0xB0, 0x17 };
    uint8_t hello[4];
    rb_extract(out_rb, hello, 4);
    ck_assert(memcmp(hello, expected_hello, 4) == 0);

    // check expected versions was sent
    uint32_t expected_versions[4] = EXPECTED_VERSIONS_DEFAULT;
    uint32_t versions[4];
    rb_extract(out_rb, versions, 16);
    ck_assert(memcmp(versions, expected_versions, 16) == 0);

    // check content sent in INIT message
    const neo4j_value_t *argv;
    uint16_t argc;
    neo4j_message_type_t type = recv_message(server_ios, &mpool, &argv, &argc);
    ck_assert(type == NEO4J_INIT_MESSAGE);
    ck_assert_int_eq(argc, connection->version <3 ? 2: 1);

    char buf[256];
    if (connection->version < 3)
      {
         ck_assert(neo4j_type(argv[0]) == NEO4J_STRING);
         ck_assert_str_eq(neo4j_string_value(argv[0], buf, sizeof(buf)),
                 config->client_id);

         ck_assert(neo4j_type(argv[1]) == NEO4J_MAP);
      }
    else
      {
         ck_assert(neo4j_type(argv[0]) == NEO4J_MAP);
      }
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3? 1:0], "scheme"), buf, sizeof(buf)),
            "basic");
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3? 1:0], "principal"), buf, sizeof(buf)),
            "john");
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3? 1:0], "credentials"), buf, sizeof(buf)),
            "smith");

    neo4j_close(connection);
}
END_TEST


START_TEST (test_connects_tcp_and_sends_init)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    neo4j_map_entry_t init_metadata_entries[1];
    init_metadata_entries[0] =
        neo4j_map_entry("server", neo4j_string("neo4j/1.2.3"));
    neo4j_value_t map = neo4j_map(init_metadata_entries, 1);
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &map, 1); // INIT

    neo4j_connection_t *connection = neo4j_tcp_connect(
            "localhost", 7687, config, 0);
    ck_assert_ptr_ne(connection, NULL);
    ck_assert_ptr_eq(connection->iostream, client_ios);

    // check resulting connection
    ck_assert(!neo4j_credentials_expired(connection));
    ck_assert_str_eq(neo4j_server_id(connection), "neo4j/1.2.3");

    // check protocol HELLO was sent
    uint8_t expected_hello[4] = { 0x60, 0x60, 0xB0, 0x17 };
    uint8_t hello[4];
    rb_extract(out_rb, hello, 4);
    ck_assert(memcmp(hello, expected_hello, 4) == 0);

    // check expected versions was sent
    uint32_t expected_versions[4] = EXPECTED_VERSIONS_DEFAULT;
    uint32_t versions[4];
    rb_extract(out_rb, versions, 16);
    ck_assert(memcmp(versions, expected_versions, 16) == 0);

    // check content sent in INIT message
    const neo4j_value_t *argv;
    uint16_t argc;
    neo4j_message_type_t type = recv_message(server_ios, &mpool, &argv, &argc);
    ck_assert(type == NEO4J_INIT_MESSAGE);
    ck_assert_int_eq(argc, connection->version <3? 2 : 1);

    char buf[256];
    if (connection->version < 3)
      {
        ck_assert(neo4j_type(argv[0]) == NEO4J_STRING);
        ck_assert_str_eq(neo4j_string_value(argv[0], buf, sizeof(buf)),
                config->client_id);

        ck_assert(neo4j_type(argv[1]) == NEO4J_MAP);
      }
    else
      {
        ck_assert(neo4j_type(argv[0]) == NEO4J_MAP);
      }
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3? 1:0], "scheme"), buf, sizeof(buf)),
            "basic");
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3? 1:0], "principal"), buf, sizeof(buf)),
            username);
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(argv[connection->version<3? 1:0], "credentials"), buf, sizeof(buf)),
            password);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_expired_credentials)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    neo4j_map_entry_t init_metadata_entries[1];
    init_metadata_entries[0] =
        neo4j_map_entry("credentials_expired", neo4j_bool(true));
    neo4j_value_t map = neo4j_map(init_metadata_entries, 1);
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);
    ck_assert_ptr_eq(connection->iostream, client_ios);

    ck_assert(neo4j_credentials_expired(connection));

    neo4j_close(connection);
}
END_TEST


START_TEST (test_fails_invalid_URI)
{
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j:/localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_INVALID_URI);
}
END_TEST


START_TEST (test_fails_unknown_URI_scheme)
{
    neo4j_connection_t *connection = neo4j_connect(
            "foo://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_UNKNOWN_URI_SCHEME);
}
END_TEST


START_TEST (test_returns_einval_for_invalid_close_argument)
{
    ck_assert_int_eq(neo4j_close(NULL), -1);
    ck_assert_int_eq(errno, EINVAL);
}
END_TEST


START_TEST (test_fails_if_connection_factory_fails)
{
    struct neo4j_connection_factory stub_failing_factory =
    {
        .tcp_connect = stub_failing_connect
    };

    neo4j_config_set_connection_factory(config, &stub_failing_factory);

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, STUB_FAILURE_CODE);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_fails_if_unknown_protocol)
{
    uint32_t version = htonl(0);
    rb_append(in_rb, &version, sizeof(version));

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_PROTOCOL_NEGOTIATION_FAILED);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_fails_if_init_failure)
{
    neo4j_config_set_logger_provider(config, NULL);

    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));

    failure_metadata_entries[0] = neo4j_map_entry("code",
            neo4j_string("Neo.ClientError.Security.Unauthorized"));
    queue_message(server_ios, NEO4J_FAILURE_MESSAGE,
            &failure_metadata, 1); // INIT
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // ACK_FAILURE

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_INVALID_CREDENTIALS);
}
END_TEST


START_TEST (test_fails_if_init_failure_and_close)
{
    neo4j_config_set_logger_provider(config, NULL);

    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));

    failure_metadata_entries[0] = neo4j_map_entry("code",
            neo4j_string("Neo.ClientError.Security.Unauthorized"));
    queue_message(server_ios, NEO4J_FAILURE_MESSAGE,
            &failure_metadata, 1); // INIT
    // No response to ACK_FAILURE

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_INVALID_CREDENTIALS);
}
END_TEST


START_TEST (test_fails_if_connection_closes)
{
    neo4j_config_set_logger_provider(config, NULL);

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_PROTOCOL_NEGOTIATION_FAILED);

    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));

    connection = neo4j_connect("neo4j://localhost:7687", config, 0);
    ck_assert_ptr_eq(connection, NULL);
    ck_assert_int_eq(errno, NEO4J_CONNECTION_CLOSED);
}
END_TEST


START_TEST (test_drains_outstanding_requests_on_close)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp);
    ck_assert_int_eq(result, 0);

    neo4j_close(connection);

    ck_assert(resp.type == NULL);
}
END_TEST


// #4: a read or send error inside session_pump drains the queue; the connection must then be latched failed, so
// a later RESET cannot read a stale reply as its own and the connection is not reused.
START_TEST (test_pump_error_latches_failed)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp);
    ck_assert_int_eq(result, 0);

    // no reply queued: the read hits end of stream
    ck_assert_int_eq(neo4j_session_sync(connection, &(resp.condition)), -1);
    ck_assert(connection->failed);
    // a RESET must not even be sent on a broken stream (its reply could be any earlier request's)
    rb_clear(out_rb);
    ck_assert_int_eq(neo4j_reset(connection), -1);
    ck_assert_int_eq(errno, NEO4J_SESSION_FAILED);
    ck_assert(rb_is_empty(out_rb));
    ck_assert(connection->failed);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_awaits_inflight_requests_on_close)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, 0);

    struct received_response resp2 = { 1, NULL };
    result = neo4j_session_pull_all(connection, -1, -1, &mpool,
            response_recv_callback, &resp2);
    ck_assert_int_eq(result, 0);

    // await only the first request (leaves the 2nd inflight)
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // RUN
    result = neo4j_session_sync(connection, &(resp1.condition));
    ck_assert_int_eq(result, 0);
    ck_assert(resp1.type == NEO4J_SUCCESS_MESSAGE);
    ck_assert_int_eq(resp2.condition, 1);

    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // PULL_ALL
    neo4j_close(connection);
    ck_assert(resp2.type == NEO4J_SUCCESS_MESSAGE);
}
END_TEST


// Requests queued before a flush are serialized later: each must carry its own args, not a shared scratch
// array overwritten by the next queued call.
START_TEST (test_queued_requests_keep_own_args)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);
    ck_assert_int_ge(connection->version, 4);

    neo4j_map_entry_t shared[1];
    struct received_response resp[4] = { { 1, NULL }, { 1, NULL }, { 1, NULL }, { 1, NULL } };
    shared[0] = neo4j_map_entry("db", neo4j_string("first"));
    ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null,
            neo4j_map(shared, 1), response_recv_callback, &resp[0]), 0);
    ck_assert_int_eq(neo4j_session_pull_all(connection, 5, -1, &mpool,
            response_recv_callback, &resp[1]), 0);
    shared[0] = neo4j_map_entry("db", neo4j_string("second"));
    ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 2", neo4j_null,
            neo4j_map(shared, 1), response_recv_callback, &resp[2]), 0);
    ck_assert_int_eq(neo4j_session_pull_all(connection, 7, 3, &mpool,
            response_recv_callback, &resp[3]), 0);

    for (int i = 0; i < 4; ++i)
    {
        queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0);
    }
    ck_assert_int_eq(neo4j_session_sync(connection, NULL), 0);

    rb_discard(out_rb, 20); // HELLO + versions
    const neo4j_value_t *argv;
    uint16_t argc;
    char buf[64];
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_INIT_MESSAGE);
    const char *expect_db[2] = { "first", "second" };
    const long long expect_n[2] = { 5, 7 }, expect_qid[2] = { -1, 3 };
    for (int i = 0; i < 2; ++i)
    {
        ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_RUN_MESSAGE);
        ck_assert_int_eq(argc, 3);
        ck_assert_str_eq(neo4j_string_value(neo4j_map_get(argv[2], "db"), buf, sizeof(buf)), expect_db[i]);
        ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_PULL_ALL_MESSAGE);
        ck_assert_int_eq(argc, 1);
        ck_assert_int_eq(neo4j_int_value(neo4j_map_get(argv[0], "n")), expect_n[i]);
        ck_assert_int_eq(neo4j_int_value(neo4j_map_get(argv[0], "qid")), expect_qid[i]);
    }
    neo4j_close(connection);
}
END_TEST


// A non-blocking pump must send requests queued since the last pump even when no reply is readable yet;
// otherwise a pipelined burst is serialised behind the first reply.
START_TEST (test_progress_sends_requests_queued_after_first_poll)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    struct received_response resp2 = { 1, NULL };
    ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1), 0);
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp1.condition)), 0);
    ck_assert_int_eq(resp1.condition, 1); // nothing readable yet

    ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 2", neo4j_null, neo4j_null,
            response_recv_callback, &resp2), 0);
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp1.condition)), 0);
    ck_assert_int_eq(connection->inflight_requests, 2);

    rb_discard(out_rb, 20); // HELLO + versions
    const neo4j_value_t *argv;
    uint16_t argc;
    char buf[16];
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_INIT_MESSAGE);
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_RUN_MESSAGE);
    ck_assert_str_eq(neo4j_string_value(argv[0], buf, sizeof(buf)), "RETURN 1");
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_RUN_MESSAGE);
    ck_assert_str_eq(neo4j_string_value(argv[0], buf, sizeof(buf)), "RETURN 2");

    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0);
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0);
    ck_assert_int_eq(neo4j_session_sync(connection, NULL), 0);
    ck_assert(resp1.type == NEO4J_SUCCESS_MESSAGE);
    ck_assert(resp2.type == NEO4J_SUCCESS_MESSAGE);
    neo4j_close(connection);
}
END_TEST


// A burst of queued requests is written with one flush, not one write per message.
START_TEST (test_send_requests_flushes_once_per_burst)
{
    stub_factory.tcp_connect = stub_buffered_connect;
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp[4] = { { 1, NULL }, { 1, NULL }, { 1, NULL }, { 1, NULL } };
    for (int i = 0; i < 4; i += 2)
    {
        ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
                response_recv_callback, &resp[i]), 0);
        ck_assert_int_eq(neo4j_session_pull_all(connection, -1, -1, &mpool,
                response_recv_callback, &resp[i + 1]), 0);
    }
    for (int i = 0; i < 4; ++i)
    {
        queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0);
    }
    unsigned int before = neo4j_memiostream_writes(client_ios);
    ck_assert_int_eq(neo4j_session_sync(connection, NULL), 0);
    ck_assert_int_eq(neo4j_memiostream_writes(client_ios) - before, 1);
    for (int i = 0; i < 4; ++i)
    {
        ck_assert(resp[i].type == NEO4J_SUCCESS_MESSAGE);
    }
    neo4j_close(connection);
}
END_TEST


// Non-blocking readiness on a buffered connection: a NOOP keep-alive or a partly received reply is not a
// reply, so the pump must not block in the receive.
START_TEST (test_progress_not_ready_on_noop_or_partial_reply)
{
    stub_factory.tcp_connect = stub_buffered_connect;
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp = { 1, NULL };
    ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp), 0);
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp.condition)), 0);

    // NOOP keep-alive
    uint8_t noop[2] = { 0, 0 };
    rb_append(in_rb, noop, sizeof(noop));
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp.condition)), 0);
    ck_assert_int_eq(resp.condition, 1);
    ck_assert(!connection->failed);

    // the reply, in two parts
    ring_buffer_t *msg_rb = rb_alloc(256);
    ring_buffer_t *unused_rb = rb_alloc(16);
    neo4j_iostream_t *msg_ios = neo4j_memiostream(unused_rb, msg_rb);
    queue_message(msg_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1);
    uint8_t msg[256];
    size_t msglen = rb_extract(msg_rb, msg, sizeof(msg));
    ck_assert_int_gt(msglen, 3);
    rb_append(in_rb, msg, 3);
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp.condition)), 0);
    ck_assert_int_eq(resp.condition, 1);
    ck_assert(!connection->failed);

    rb_append(in_rb, msg + 3, msglen - 3);
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp.condition)), 0);
    ck_assert_int_eq(resp.condition, 0);
    ck_assert(resp.type == NEO4J_SUCCESS_MESSAGE);

    neo4j_ios_close(msg_ios);
    rb_free(msg_rb);
    rb_free(unused_rb);
    neo4j_close(connection);
}
END_TEST


// A FAILURE seen by a non-blocking pump sends the RESET but does not wait for its reply.
START_TEST (test_progress_defers_reset_reply_after_failure)
{
    stub_factory.tcp_connect = stub_buffered_connect;
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp = { 1, NULL };
    ck_assert_int_eq(neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp), 0);
    queue_message(server_ios, NEO4J_FAILURE_MESSAGE, &failure_metadata, 1); // RUN
    ck_assert_int_eq(neo4j_session_progress(connection, &(resp.condition)), 0);
    ck_assert(resp.type == NEO4J_FAILURE_MESSAGE);
    ck_assert(!connection->failed);
    ck_assert_int_eq(connection->inflight_requests, 1); // the RESET, awaiting its reply

    rb_discard(out_rb, 20); // HELLO + versions
    const neo4j_value_t *argv;
    uint16_t argc;
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_INIT_MESSAGE);
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_RUN_MESSAGE);
    ck_assert(recv_message(server_ios, &mpool, &argv, &argc) == NEO4J_RESET_MESSAGE);

    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // RESET
    ck_assert_int_eq(neo4j_session_sync(connection, NULL), 0);
    ck_assert_int_eq(connection->inflight_requests, 0);
    neo4j_close(connection);
}
END_TEST


// +s / +ssc URI schemes request TLS (overriding NEO4J_INSECURE); URI credentials are percent-decoded.
START_TEST (test_uri_tls_schemes_and_percent_decoded_credentials)
{
    const struct { const char *uri; bool tls; bool trust_any; } cases[] = {
        { "bolt+s://user:pass@localhost:7687", true, false },
        { "neo4j+ssc://user:pass@localhost:7687", true, true },
        { "bolt://us%65r:p%61ss@localhost:7687", false, false },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        rb_clear(in_rb);
        rb_clear(out_rb);
        uint32_t version = htonl(4);
        rb_append(in_rb, &version, sizeof(version));
        queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
        stub_last_flags = 0;
        neo4j_connection_t *connection = neo4j_connect(cases[i].uri, config, NEO4J_INSECURE);
        ck_assert_msg(connection != NULL, "%s: errno %d", cases[i].uri, errno);
        ck_assert_int_eq(!(stub_last_flags & NEO4J_INSECURE), cases[i].tls);
        ck_assert_int_eq(!!(stub_last_flags & NEO4J_INTERNAL_TLS_TRUST_ANY), cases[i].trust_any);
        neo4j_close(connection);
    }

    ck_assert_ptr_eq(neo4j_connect("bolt+x://localhost:7687", config, 0), NULL);
    ck_assert_int_eq(errno, NEO4J_UNKNOWN_URI_SCHEME);
    ck_assert_ptr_eq(neo4j_connect("bolt://user:pa%00ss@localhost:7687", config, 0), NULL);
    ck_assert_int_eq(errno, NEO4J_INVALID_URI);
    ck_assert_ptr_eq(neo4j_connect("bolt://user:pass%4@localhost:7687", config, 0), NULL);
    ck_assert_int_eq(errno, NEO4J_INVALID_URI);
}
END_TEST


START_TEST (test_sends_reset_on_reset)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // RESET
    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);
    neo4j_reset(connection);

    // skip HELLO and protocol negotiation
    rb_discard(out_rb, 20);

    // INIT msg
    const neo4j_value_t *argv;
    uint16_t argc;
    neo4j_message_type_t type = recv_message(server_ios, &mpool, &argv, &argc);
    ck_assert(type == NEO4J_INIT_MESSAGE);
    ck_assert_int_eq(argc, connection->version<3? 2: 1);

    // RESET msg
    type = recv_message(server_ios, &mpool, &argv, &argc);
    ck_assert(type == NEO4J_RESET_MESSAGE);
    ck_assert_int_eq(argc, 0);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_drains_outstanding_requests_on_reset)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp);
    ck_assert_int_eq(result, 0);

    neo4j_reset(connection);
    ck_assert(resp.type == NULL);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_awaits_inflight_requests_on_reset)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, 0);

    struct received_response resp2 = { 1, NULL };
    result = neo4j_session_pull_all(connection, -1, -1, &mpool,
            response_recv_callback, &resp2);
    ck_assert_int_eq(result, 0);

    // await only the first request (leaves the 2nd inflight)
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // RUN
    result = neo4j_session_sync(connection, &(resp1.condition));
    ck_assert_int_eq(result, 0);
    ck_assert(resp1.type == NEO4J_SUCCESS_MESSAGE);
    ck_assert_int_eq(resp2.condition, 1);

    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // PULL_ALL
    neo4j_reset(connection);
    ck_assert(resp2.type == NEO4J_SUCCESS_MESSAGE);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_drains_requests_and_acks_after_failure)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, 0);

    struct received_response resp2 = { 1, NULL };
    result = neo4j_session_pull_all(connection, -1, -1, &mpool,
            response_recv_callback, &resp2);
    ck_assert_int_eq(result, 0);

    struct received_response resp3 = { 1, NULL };
    result = neo4j_session_run(connection, &mpool, "RETURN 2", neo4j_null, neo4j_null,
            response_recv_callback, &resp3);
    ck_assert_int_eq(result, 0);

    queue_message(server_ios, NEO4J_FAILURE_MESSAGE, &failure_metadata, 1); // RUN
    queue_message(server_ios, NEO4J_IGNORED_MESSAGE, NULL, 0); // PULL_ALL
    queue_message(server_ios, NEO4J_IGNORED_MESSAGE, NULL, 0); // RUN
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // ACK_FAILURE
    result = neo4j_session_sync(connection, &(resp1.condition));
    ck_assert_int_eq(result, 0);
    ck_assert(resp1.type == NEO4J_FAILURE_MESSAGE);
    ck_assert(resp2.type == NEO4J_IGNORED_MESSAGE);
    ck_assert(resp3.type == NEO4J_IGNORED_MESSAGE);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_cant_continue_after_eproto_in_failure)
{
    neo4j_config_set_logger_provider(config, NULL);

    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, 0);

    struct received_response resp2 = { 1, NULL };
    result = neo4j_session_pull_all(connection, -1, -1, &mpool,
            response_recv_callback, &resp2);
    ck_assert_int_eq(result, 0);

    queue_message(server_ios, NEO4J_FAILURE_MESSAGE, &failure_metadata, 1); // RUN
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, NULL, 0); // PULL_ALL
    result = neo4j_session_sync(connection, NULL);
    ck_assert_int_eq(result, -1);
    ck_assert_int_eq(errno, EPROTO);
    ck_assert(resp1.type == NEO4J_FAILURE_MESSAGE);
    ck_assert(resp2.type == NULL);

    result = neo4j_session_run(connection, &mpool, "RETURN 2", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, -1);
    ck_assert_int_eq(errno, NEO4J_SESSION_FAILED);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_cant_continue_after_eproto_in_ack_failure)
{
    neo4j_config_set_logger_provider(config, NULL);

    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, 0);

    struct received_response resp2 = { 1, NULL };
    result = neo4j_session_pull_all(connection, -1, -1, &mpool,
            response_recv_callback, &resp2);
    ck_assert_int_eq(result, 0);

    queue_message(server_ios, NEO4J_FAILURE_MESSAGE, &failure_metadata, 1); // RUN
    queue_message(server_ios, NEO4J_IGNORED_MESSAGE, NULL, 0); // PULL_ALL
    queue_message(server_ios, NEO4J_FAILURE_MESSAGE, &failure_metadata, 1); // ACK_FAILURE
    result = neo4j_session_sync(connection, NULL);
    ck_assert_int_eq(result, -1);
    ck_assert_int_eq(errno, EPROTO);
    ck_assert(resp1.type == NEO4J_FAILURE_MESSAGE);
    ck_assert(resp2.type == NEO4J_IGNORED_MESSAGE);

    result = neo4j_session_run(connection, &mpool, "RETURN 2", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, -1);
    ck_assert_int_eq(errno, NEO4J_SESSION_FAILED);

    neo4j_close(connection);
}
END_TEST


START_TEST (test_drains_acks_when_closed)
{
    uint32_t version = htonl(4);
    rb_append(in_rb, &version, sizeof(version));
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &empty_map, 1); // INIT

    neo4j_connection_t *connection = neo4j_connect(
            "neo4j://localhost:7687", config, 0);
    ck_assert_ptr_ne(connection, NULL);

    struct received_response resp1 = { 1, NULL };
    int result = neo4j_session_run(connection, &mpool, "RETURN 1", neo4j_null, neo4j_null,
            response_recv_callback, &resp1);
    ck_assert_int_eq(result, 0);

    struct received_response resp2 = { 1, NULL };
    result = neo4j_session_pull_all(connection, -1, -1, &mpool,
            response_recv_callback, &resp2);
    ck_assert_int_eq(result, 0);

    queue_message(server_ios, NEO4J_FAILURE_MESSAGE, &failure_metadata, 1); // RUN
    queue_message(server_ios, NEO4J_IGNORED_MESSAGE, NULL, 0); // PULL_ALL
    // no queued response for the ACK_FAILURE => connection closed

    result = neo4j_session_sync(connection, &(resp1.condition));
    ck_assert_int_eq(result, -1);
    ck_assert_int_eq(errno, NEO4J_CONNECTION_CLOSED);
    ck_assert(resp1.type == NEO4J_FAILURE_MESSAGE);
    ck_assert(resp2.type == NEO4J_IGNORED_MESSAGE);

    neo4j_close(connection);
}
END_TEST


// The Bolt HELLO `routing` context is what makes a Neo4j cluster member with server-side routing
// (dbms.routing.default_router=SERVER) forward a write to the leader. neo4j:// sends it from Bolt 4.1 on,
// carrying the address the client dialled; bolt:// never sends it, so a direct connection stays pinned to
// its member. Connects with the given scheme and negotiated version, returns the HELLO map the server got.
static neo4j_value_t hello_map_after_connect(const char *uri, uint32_t version_reply,
        neo4j_connection_t **connection)
{
    rb_append(in_rb, &version_reply, sizeof(version_reply));
    neo4j_map_entry_t init_metadata_entries[1];
    init_metadata_entries[0] =
        neo4j_map_entry("server", neo4j_string("neo4j/5.26.0"));
    neo4j_value_t map = neo4j_map(init_metadata_entries, 1);
    queue_message(server_ios, NEO4J_SUCCESS_MESSAGE, &map, 1); // HELLO

    *connection = neo4j_connect(uri, config, 0);
    ck_assert_ptr_ne(*connection, NULL);

    uint8_t hello[4];
    rb_extract(out_rb, hello, 4);
    uint32_t versions[4];
    rb_extract(out_rb, versions, 16);

    const neo4j_value_t *argv;
    uint16_t argc;
    neo4j_message_type_t type = recv_message(server_ios, &mpool, &argv, &argc);
    ck_assert(type == NEO4J_INIT_MESSAGE);
    ck_assert_int_eq(argc, 1);
    ck_assert(neo4j_type(argv[0]) == NEO4J_MAP);
    return argv[0];
}


START_TEST (test_neo4j_scheme_sends_routing_context_in_hello)
{
    neo4j_connection_t *connection;
    neo4j_value_t hello = hello_map_after_connect(
            "neo4j://localhost:7687", htonl(0x00000005), &connection);

    neo4j_value_t routing = neo4j_map_get(hello, "routing");
    ck_assert(neo4j_type(routing) == NEO4J_MAP);
    char buf[64];
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(routing, "address"), buf, sizeof(buf)),
            "localhost:7687");
    // the auth entries are unchanged by the extra one
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(hello, "principal"), buf, sizeof(buf)), "user");
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(hello, "credentials"), buf, sizeof(buf)), "pass");

    neo4j_close(connection);
}
END_TEST


START_TEST (test_neo4j_scheme_routing_address_carries_the_default_port)
{
    neo4j_connection_t *connection;
    neo4j_value_t hello = hello_map_after_connect(
            "neo4j://localhost", htonl(0x00000005), &connection);

    char buf[64];
    ck_assert_str_eq(neo4j_string_value(neo4j_map_get(
            neo4j_map_get(hello, "routing"), "address"), buf, sizeof(buf)),
            "localhost:7687");

    neo4j_close(connection);
}
END_TEST


START_TEST (test_neo4j_scheme_on_bolt_4_4_keeps_patch_bolt_and_adds_routing)
{
    neo4j_connection_t *connection;
    neo4j_value_t hello = hello_map_after_connect(
            "neo4j://localhost:7687", htonl(0x00000404), &connection);

    ck_assert(neo4j_type(neo4j_map_get(hello, "patch_bolt")) == NEO4J_LIST);
    char buf[64];
    ck_assert_str_eq(neo4j_string_value(neo4j_map_get(
            neo4j_map_get(hello, "routing"), "address"), buf, sizeof(buf)),
            "localhost:7687");

    neo4j_close(connection);
}
END_TEST


START_TEST (test_bolt_scheme_sends_no_routing_context_in_hello)
{
    neo4j_connection_t *connection;
    neo4j_value_t hello = hello_map_after_connect(
            "bolt://localhost:7687", htonl(0x00000005), &connection);

    ck_assert(neo4j_is_null(neo4j_map_get(hello, "routing")));
    // arming control: the HELLO itself was read (a missing map would also have no routing)
    char buf[64];
    ck_assert_str_eq(neo4j_string_value(
            neo4j_map_get(hello, "principal"), buf, sizeof(buf)), "user");

    neo4j_close(connection);
}
END_TEST


START_TEST (test_neo4j_scheme_before_bolt_4_1_sends_no_routing_context)
{
    // Bolt 4.0's HELLO has no routing field: the server would refuse an unknown one.
    neo4j_connection_t *connection;
    neo4j_value_t hello = hello_map_after_connect(
            "neo4j://localhost:7687", htonl(0x00000004), &connection);

    ck_assert(neo4j_is_null(neo4j_map_get(hello, "routing")));

    neo4j_close(connection);
}
END_TEST


START_TEST (test_version_specs)
{
  version_spec_t vs = { 5, 7, 0 };
  ck_assert_int_eq(vs.major, 5);
  ck_assert_int_eq(vs.minor, 7);
  ck_assert_int_eq(vs.and_lower, 0);
  ck_assert(vstonl(vs) == htonl(0x00000705));

  ck_assert_int_eq( parse_version_string("4.3", &vs), 0);
  ck_assert_int_eq(vs.major, 4);
  ck_assert_int_eq(vs.minor, 3);
  ck_assert_int_eq(vs.and_lower, 0);

  ck_assert_int_eq( parse_version_string("5.7-5.4", &vs), 0);
  ck_assert_int_eq(vs.major, 5);
  ck_assert_int_eq(vs.minor, 7);
  ck_assert_int_eq(vs.and_lower, 3);

  ck_assert_int_eq( parse_version_string("5.4-5.7", &vs), 0);
  ck_assert_int_eq(vs.major, 5);
  ck_assert_int_eq(vs.minor, 7);
  ck_assert_int_eq(vs.and_lower, 3);
  ck_assert(vstonl(vs) == htonl(0x00030705));

  ck_assert_int_eq( parse_version_string("5-5.4", &vs), 0);
  ck_assert_int_eq(vs.major, 5);
  ck_assert_int_eq(vs.minor, 4);
  ck_assert_int_eq(vs.and_lower, 4);

  ck_assert_int_eq( parse_version_string("5.4-5", &vs), 0);
  ck_assert_int_eq(vs.major, 5);
  ck_assert_int_eq(vs.minor, 4);
  ck_assert_int_eq(vs.and_lower, 4);

  ck_assert_int_eq( parse_version_string("4", &vs), 0);
  ck_assert_int_eq(vs.major, 4);
  ck_assert_int_eq(vs.minor, 0);
  ck_assert_int_eq(vs.and_lower, 0);
  
}
END_TEST

#ifndef _WIN32
// A real loopback listener, for the socket paths the in-memory stub cannot reach (GDEV-5359).
static int listen_on_loopback(int backlog, char *servname, size_t n)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    ck_assert_int_ge(fd, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_port = 0,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof(addr);
    ck_assert_int_eq(bind(fd, (struct sockaddr *)&addr, len), 0);
    ck_assert_int_eq(getsockname(fd, (struct sockaddr *)&addr, &len), 0);
    if (backlog >= 0)
    {
        ck_assert_int_eq(listen(fd, backlog), 0);
    }
    snprintf(servname, n, "%u", (unsigned int)ntohs(addr.sin_port));
    return fd;
}


// connect() waited with select(), whose fd_set holds descriptors below 1024: a higher one was written past its end.
START_TEST (test_connects_with_a_descriptor_above_fd_setsize)
{
    struct rlimit lim;
    ck_assert_int_eq(getrlimit(RLIMIT_NOFILE, &lim), 0);
    if (lim.rlim_cur < 1100)
    {
        lim.rlim_cur = 1100;
        ck_assert_int_eq(setrlimit(RLIMIT_NOFILE, &lim), 0);
    }
    char servname[16];
    int listener = listen_on_loopback(4, servname, sizeof(servname));
    int first = open("/dev/null", O_RDONLY);
    int last = first;
    while (last < 1030)
    {
        last = dup(first);
        ck_assert_int_ge(last, 0);
    }

    neo4j_logger_t *logger = neo4j_get_logger(config, "test");
    int fd = neo4j_connect_tcp_socket("127.0.0.1", servname, config, logger);
    ck_assert_int_gt(fd, 1024);
    int peer = accept(listener, NULL, NULL);
    ck_assert_int_ge(peer, 0);
    ck_assert_int_eq(write(peer, "x", 1), 1);
    char c = 0;
    ck_assert_int_eq(read(fd, &c, 1), 1);
    ck_assert_int_eq(c, 'x');

    close(peer);
    close(fd);
    for (int i = first; i <= last; ++i)
    {
        close(i);
    }
    close(listener);
    neo4j_logger_release(logger);
}
END_TEST


START_TEST (test_refused_connect_reports_the_socket_error)
{
    char servname[16];
    int bound = listen_on_loopback(-1, servname, sizeof(servname)); // bound, never listening
    neo4j_logger_t *logger = neo4j_get_logger(config, "test");
    ck_assert_int_eq(neo4j_connect_tcp_socket("127.0.0.1", servname, config, logger), -1);
    ck_assert_int_eq(errno, ECONNREFUSED);
    close(bound);
    neo4j_logger_release(logger);
}
END_TEST


#ifdef __linux__ // needs Linux dropping the SYN when the accept queue is full, and close() replaceable
START_TEST (test_connect_times_out)
{
    char servname[16];
    int listener = listen_on_loopback(0, servname, sizeof(servname));
    neo4j_logger_t *logger = neo4j_get_logger(config, "test");
    neo4j_config_set_connect_timeout(config, 1);
    int fds[8];
    int n = 0;
    while (n < 8 && (fds[n] = neo4j_connect_tcp_socket("127.0.0.1", servname, config, logger)) >= 0)
    {
        ++n;
    }
    int errsv = errno;
    ck_assert_int_lt(n, 8);
    ck_assert_int_eq(errsv, ETIMEDOUT);
    while (n > 0)
    {
        close(fds[--n]);
    }
    close(listener);
    neo4j_logger_release(logger);
}
END_TEST


// Counts close() calls on a descriptor that is not open. Replaces the C library's close() in this test program.
static unsigned int bad_closes;
int close(int fd)
{
    int err = (int)syscall(SYS_close, fd);
    if (err < 0 && errno == EBADF)
    {
        __atomic_add_fetch(&bad_closes, 1, __ATOMIC_SEQ_CST);
    }
    return err;
}


static void *accept_and_hang_up(void *arg)
{
    int peer = accept(*(int *)arg, NULL, NULL);
    if (peer >= 0)
    {
        close(peer);
    }
    return NULL;
}


// The failed TLS stream had closed the socket already; closing its number again could hit another thread's descriptor.
START_TEST (test_failed_tls_handshake_closes_the_socket_once)
{
    unsigned int before = bad_closes;
    ck_assert_int_eq(close(-1), -1);
    ck_assert_uint_eq(bad_closes, before + 1); // the counter is live
    before = bad_closes;

    char servname[16];
    int listener = listen_on_loopback(4, servname, sizeof(servname));
    pthread_t server;
    ck_assert_int_eq(pthread_create(&server, NULL, accept_and_hang_up, &listener), 0);
    neo4j_config_set_connection_factory(config, &neo4j_std_connection_factory);
    neo4j_connection_t *conn = neo4j_tcp_connect("127.0.0.1", (unsigned int)atoi(servname), config, 0);
    ck_assert_ptr_eq(conn, NULL);
    ck_assert_int_eq(pthread_join(server, NULL), 0);
    ck_assert_uint_eq(bad_closes, before);
    close(listener);
}
END_TEST
#endif
#endif


TCase* connection_tcase(void)
{
    TCase *tc = tcase_create("connection");
    tcase_add_checked_fixture(tc, setup, teardown);
    tcase_add_test(tc, test_connects_URI_and_sends_init);
    tcase_add_test(tc, test_connects_URI_containing_credentials_and_sends_init);
    tcase_add_test(tc, test_connects_tcp_and_sends_init);
    tcase_add_test(tc, test_expired_credentials);
    tcase_add_test(tc, test_fails_invalid_URI);
    tcase_add_test(tc, test_fails_unknown_URI_scheme);
    tcase_add_test(tc, test_returns_einval_for_invalid_close_argument);
    tcase_add_test(tc, test_fails_if_connection_factory_fails);
    tcase_add_test(tc, test_fails_if_unknown_protocol);
    tcase_add_test(tc, test_fails_if_init_failure);
    tcase_add_test(tc, test_fails_if_init_failure_and_close);
    tcase_add_test(tc, test_fails_if_connection_closes);
    tcase_add_test(tc, test_drains_outstanding_requests_on_close);
    tcase_add_test(tc, test_awaits_inflight_requests_on_close);
    tcase_add_test(tc, test_pump_error_latches_failed);
    tcase_add_test(tc, test_queued_requests_keep_own_args);
    tcase_add_test(tc, test_progress_sends_requests_queued_after_first_poll);
    tcase_add_test(tc, test_send_requests_flushes_once_per_burst);
    tcase_add_test(tc, test_progress_not_ready_on_noop_or_partial_reply);
    tcase_add_test(tc, test_progress_defers_reset_reply_after_failure);
    tcase_add_test(tc, test_uri_tls_schemes_and_percent_decoded_credentials);
    tcase_add_test(tc, test_sends_reset_on_reset);
    tcase_add_test(tc, test_drains_outstanding_requests_on_reset);
    tcase_add_test(tc, test_awaits_inflight_requests_on_reset);
    tcase_add_test(tc, test_drains_requests_and_acks_after_failure);
    tcase_add_test(tc, test_cant_continue_after_eproto_in_failure);
    tcase_add_test(tc, test_cant_continue_after_eproto_in_ack_failure);
    tcase_add_test(tc, test_drains_acks_when_closed);
    tcase_add_test(tc, test_neo4j_scheme_sends_routing_context_in_hello);
    tcase_add_test(tc, test_neo4j_scheme_routing_address_carries_the_default_port);
    tcase_add_test(tc, test_neo4j_scheme_on_bolt_4_4_keeps_patch_bolt_and_adds_routing);
    tcase_add_test(tc, test_bolt_scheme_sends_no_routing_context_in_hello);
    tcase_add_test(tc, test_neo4j_scheme_before_bolt_4_1_sends_no_routing_context);
    tcase_add_test(tc, test_version_specs);
#ifndef _WIN32
    tcase_add_test(tc, test_connects_with_a_descriptor_above_fd_setsize);
    tcase_add_test(tc, test_refused_connect_reports_the_socket_error);
#ifdef __linux__
    tcase_add_test(tc, test_connect_times_out);
    tcase_add_test(tc, test_failed_tls_handshake_closes_the_socket_once);
#endif
#endif
    return tc;
}
