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
#include "transaction.h"
#include "connection.h"
#include "neo4j-client.h"
#include "memory.h"
#include "metadata.h"
#include "result_stream.h"
#include "util.h"
#include "values.h"
#include "atomic.h"
#include <assert.h>
#include <string.h>
#include <stddef.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <stdio.h>

neo4j_transaction_t *new_transaction(neo4j_config_t *config, neo4j_connection_t *connection, int timeout, const char *mode, const char *dbname);
int begin_callback(void *cdata, neo4j_message_type_t type, const neo4j_value_t *argv, uint16_t argc);
static int drained_callback(neo4j_transaction_t *tx);
static int failure_reply(neo4j_transaction_t *tx, const char *request, const neo4j_value_t *argv, uint16_t argc);
static bool is_tx_timeout_code(const char *code);
int commit_callback(void *cdata, neo4j_message_type_t type, const neo4j_value_t *argv, uint16_t argc);
int rollback_callback(void *cdata, neo4j_message_type_t type, const neo4j_value_t *argv, uint16_t argc);
int tx_failure(neo4j_transaction_t *tx);
bool tx_defunct(neo4j_transaction_t *tx);
int tx_commit(neo4j_transaction_t *tx);
int tx_rollback(neo4j_transaction_t *tx);
neo4j_result_stream_t *tx_run(neo4j_transaction_t *tx, const char *statement, neo4j_value_t params, int send);


// rough out the transaction based calls
// there will be bookkeeping to do - handling errors when server state
// is mismatch with the request:
// - when server is READY but run_in_tx is exec'd
// - when server is STREAMING but run is exec'd <- may be handled by the results->starting,
//   results->streaming flags
// - when server is TX_READY but run or send is exec'd
// - when server is TX_STREAMING but run or send is exec'd
// erroring when negotiated protocol is not 3+

// Note, BEGIN, COMMIT, ROLLBACK responses don't belong on a results stream. So maybe
// should have a transaction structure, analogous to the results structure, that
// stores info like success responses, failure responses, bookmarks.

// begin_tx - specify timeout and mode, but ignore bookmarks and metadata ATM
// must check neo4j_tx_failure(tx)
neo4j_transaction_t *neo4j_begin_tx(neo4j_connection_t *connection,
        int tx_timeout, const char *tx_mode, const char *dbname)
{
    REQUIRE(connection != NULL, NULL);

    neo4j_config_t *config = connection->config;
    if (connection->version < 3)
      {
        errno = NEO4J_FEATURE_UNAVAILABLE;
        char ebuf[256];
        neo4j_log_error(connection->logger,
                "Cannot create transaction on %p: %s\n", (void *)connection,
                        neo4j_strerror(errno, ebuf, sizeof(ebuf)));
        return NULL;
      }
    neo4j_transaction_t *tx = new_transaction(config, connection, tx_timeout, tx_mode, dbname);
    if (tx == NULL)
      {
        return NULL; // errno set
      }
    if (neo4j_session_transact(connection, "BEGIN", begin_callback, tx))
      {
        neo4j_log_error_errno(tx->logger, "tx begin failed");
        tx->failed = 1;
        tx->failure = errno;
      }
    return tx;
}

// Neo4j 4.x sends Neo.ClientError.Transaction.TransactionTimedOut; 5.x sends
// Neo.ClientError.Transaction.TransactionTimedOutClientConfiguration for a client-set tx_timeout. Match the prefix.
bool is_tx_timeout_code(const char *code)
{
  static const char prefix[] = "Neo.ClientError.Transaction.TransactionTimedOut";
  return code != NULL && strncmp(code, prefix, sizeof(prefix) - 1) == 0;
}

static int drained_callback(neo4j_transaction_t *tx)
{
  tx->failed = 1;
  tx->is_open = 0;
  tx->failure = NEO4J_CONNECTION_CLOSED;
  neo4j_log_trace(tx->logger, "tx request drained without a reply");
  return 0;
}

// Records the FAILURE reply to BEGIN, COMMIT or ROLLBACK. It must carry one map. A malformed one leaves the failure code
// empty and reports EPROTO, so the caller cannot take it for a coded server verdict on the transaction.
static int failure_reply(neo4j_transaction_t *tx, const char *request, const neo4j_value_t *argv, uint16_t argc)
{
  char description[128];
  snprintf(description, sizeof(description), "FAILURE in %p (response to %s)", (void *)tx->connection, request);

  tx->failed = 1;
  tx->failure_code = neo4j_null;
  tx->failure_message = neo4j_null;
  const neo4j_value_t *metadata = neo4j_validate_metadata(argv, argc, description, tx->logger);
  if (metadata == NULL)
    {
      tx->failure = EPROTO;
    }
  else
    {
      tx->failure = NEO4J_TRANSACTION_FAILED;
      tx->failure_code = neo4j_map_get(*metadata, "code");
      tx->failure_message = neo4j_map_get(*metadata, "message");
    }
  errno = tx->failure;
  neo4j_log_error_errno(tx->logger, description);
  return -1;
}

int begin_callback(void *cdata, neo4j_message_type_t type, const neo4j_value_t *argv, uint16_t argc)
{
  assert(cdata != NULL);
  assert(argc == 0 || argv != NULL);
  neo4j_transaction_t *tx = (neo4j_transaction_t *) cdata;

  if (type == NULL)
    {
      // Drained from the queue on close/reset: no reply arrived, so the outcome is unknown and must not read as
      // success (drain_queued_requests passes a NULL type, as every other receive callback expects).
      return drained_callback(tx);
    }

#ifndef NEOCLIENT_BUILD  
  if (type == NEO4J_FAILURE_MESSAGE)
#else
  if ( MESSAGE_TYPE_IS(type,FAILURE) )
#endif
    {
      return failure_reply(tx, "BEGIN", argv, argc);
    }

#ifndef NEOCLIENT_BUILD  
  if (type == NEO4J_IGNORED_MESSAGE)
#else
  if ( MESSAGE_TYPE_IS(type,IGNORED) )
#endif
    {
      neo4j_log_trace(tx->logger, "tx begin ignored");
      return 0;
    }

#ifndef NEOCLIENT_BUILD  
  if (type != NEO4J_SUCCESS_MESSAGE)
#else
  if ( !MESSAGE_TYPE_IS(type,SUCCESS) )
#endif
    {
      char description[128];
      snprintf(description, sizeof(description), "%s in %p (response to BEGIN)",
               neo4j_message_type_str(type), (void *)tx->connection);
      neo4j_log_error(tx->logger, "Unexpected %s", description);
      tx->failed = 1;
      tx->failure = EPROTO;
      errno = tx->failure;
      return -1;
    }
  tx->is_open = 1;
  return 0;
}

// commit_tx
int tx_commit(neo4j_transaction_t *tx)
{
    REQUIRE(tx != NULL, -1);
    // The callback latches failed for a reply that is not SUCCESS but does not fail the pump (IGNORED, drained).
    tx->failed = 0;
    if (neo4j_session_transact(tx->connection, "COMMIT", commit_callback, tx))
      {
        neo4j_log_error_errno(tx->logger, "tx commit failed");
        tx->failed = 1;
        tx->failure = errno;
      }
    else if (tx->failed)
      {
        errno = tx->failure;
        neo4j_log_error_errno(tx->logger, "tx commit not acknowledged");
      }
    else
    {
	tx->is_open = 0;
	tx->failed = 0;
	tx->failure_code = neo4j_null;
	tx->failure_message = neo4j_null;	
    }
    return -tx->failed;
}

int commit_callback(void *cdata, neo4j_message_type_t type, const neo4j_value_t *argv, uint16_t argc)
{
  assert(cdata != NULL);
  assert(argc == 0 || argv != NULL);
  neo4j_transaction_t *tx = (neo4j_transaction_t *) cdata;

  if (type == NULL)
    {
      // Drained from the queue on close/reset: no reply arrived, so the outcome is unknown and must not read as
      // success (drain_queued_requests passes a NULL type, as every other receive callback expects).
      return drained_callback(tx);
    }

#ifndef NEOCLIENT_BUILD  
  if (type == NEO4J_FAILURE_MESSAGE)
#else
  if ( MESSAGE_TYPE_IS(type,FAILURE) )
#endif
    {
      return failure_reply(tx, "COMMIT", argv, argc);
    }
#ifndef NEOCLIENT_BUILD  
  if (type == NEO4J_IGNORED_MESSAGE)
#else
  if ( MESSAGE_TYPE_IS(type,IGNORED) )
#endif
    {
      // An earlier request in this pipeline failed: the server ignored the COMMIT and the RESET that follows rolls
      // the transaction back. That is a failed commit, never a success.
      neo4j_log_error(tx->logger, "tx commit ignored (an earlier request failed)");
      tx->failed = 1;
      tx->is_open = 0;
      tx->failure = NEO4J_TRANSACTION_FAILED;
      return 0;
    }

#ifndef NEOCLIENT_BUILD  
  if (type != NEO4J_SUCCESS_MESSAGE)
#else
  if ( !MESSAGE_TYPE_IS(type,SUCCESS) )
#endif
    {
      char description[128];
      snprintf(description, sizeof(description), "%s in %p (response to COMMIT)",
               neo4j_message_type_str(type), (void *)tx->connection);
      neo4j_log_error(tx->logger, "Unexpected %s", description);
      tx->failed = 1;
      tx->failure = EPROTO;
      errno = tx->failure;
      return -1;
    }
  if (argc) {
    neo4j_value_t svr_extra = argv[0];
    neo4j_value_t bookmark = neo4j_map_get(svr_extra,"bookmark");
    if (!neo4j_is_null(bookmark))
      {
        tx->commit_bookmark = bookmark;
      }
  }
  tx->is_open = 0;
  return 0;
}

// rollback_tx
// must check tx->failed after call
int tx_rollback(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  tx->failed = 0;
  if (neo4j_session_transact(tx->connection, "ROLLBACK", rollback_callback, tx))
    {
      neo4j_log_error_errno(tx->logger, "tx rollback failed");
      tx->failed = 1;
      tx->failure = errno;
    }
  else if (tx->failed)
    {
      // drained without a reply: the connection is gone, so the rollback is unconfirmed
      errno = tx->failure;
    }
  else {
      tx->is_open = 0;
      tx->failed = 0;
      tx->failure_code = neo4j_null;
      tx->failure_message = neo4j_null;
  }
  return -tx->failed;
}

int rollback_callback(void *cdata, neo4j_message_type_t type, const neo4j_value_t *argv, uint16_t argc)
{
  assert(cdata != NULL);
  assert(argc == 0 || argv != NULL);
  neo4j_transaction_t *tx = (neo4j_transaction_t *) cdata;

  if (type == NULL)
    {
      // Drained from the queue on close/reset: no reply arrived, so the outcome is unknown and must not read as
      // success (drain_queued_requests passes a NULL type, as every other receive callback expects).
      return drained_callback(tx);
    }
#ifndef NEOCLIENT_BUILD  
  if (type == NEO4J_FAILURE_MESSAGE)
#else
  if ( MESSAGE_TYPE_IS(type,FAILURE) )
#endif
    {
      return failure_reply(tx, "ROLLBACK", argv, argc);
    }
#ifndef NEOCLIENT_BUILD  
  if (type == NEO4J_IGNORED_MESSAGE)
#else
  if ( MESSAGE_TYPE_IS(type,IGNORED) )
#endif
    {
      // An earlier request in this pipeline failed; the RESET that follows rolls the transaction back, which is
      // what was asked for.
      neo4j_log_trace(tx->logger, "tx rollback ignored (an earlier request failed; RESET rolls back)");
      tx->is_open = 0;
      return 0;
    }

#ifndef NEOCLIENT_BUILD  
  if (type != NEO4J_SUCCESS_MESSAGE)
#else
  if ( !MESSAGE_TYPE_IS(type,SUCCESS) )
#endif
    {
      char description[128];
      snprintf(description, sizeof(description), "%s in %p (response to ROLLBACK)",
               neo4j_message_type_str(type), (void *)tx->connection);
      neo4j_log_error(tx->logger, "Unexpected %s", description);
      tx->failed = 1;
      fprintf(stderr,"Unexpected %s", description);
      tx->failure = EPROTO;
      errno = tx->failure;
      return -1;
    }

  // Bolt 3.0 spec sez SUCCESS argv "may contain metadata relating to the outcome". Pfft.
  tx->is_open = 0;
  tx->failed = 0;
  return 0;
}

// run_in_tx
// returns a result stream, namely, tx->results
// returns NULL and expires tx if tx has timed out

neo4j_result_stream_t *tx_run(neo4j_transaction_t *tx,
       const char *statement, neo4j_value_t params, int send)
{
  REQUIRE(tx != NULL, NULL);

  if (!neo4j_tx_is_open(tx) || neo4j_tx_defunct(tx)) {
      errno = NEO4J_TRANSACTION_DEFUNCT;
      tx->results = NULL;
  }
  else
  {
      
      if (tx->connection->version < 4 || neo4j_tx_dbname(tx) == NULL)
      {
	  // short circuit dbname if version isn't high enough
	  tx->results = (send!=1? neo4j_run( tx->connection, statement, params ): neo4j_send(tx->connection, statement, params));
      }
      else
      {
	  tx->results = (send != 1? neo4j_run_in_db( tx->connection, statement, params, neo4j_tx_dbname(tx) ) : neo4j_send_to_db(tx->connection, statement, params, neo4j_tx_dbname(tx)));
      }
  }

  if (tx->results == NULL)
    {
      tx->failed = 1;
      tx->failure = errno;
      return NULL;
    }
  // send == 2 (neo4j_run_in_tx_deferred): return without awaiting the reply. The RUN and PULL stay queued and go out
  // with the next request that syncs the connection; the caller checks each stream in submission order.
  if (send == 2)
    {
      return tx->results;
    }
  if (neo4j_check_failure(tx->results) == NEO4J_STATEMENT_EVALUATION_FAILED &&
      is_tx_timeout_code(neo4j_error_code(tx->results)))
    {
      // Latch the expiry, but return the stream: the caller reads the server's code and message from it, and owns
      // closing it.
      tx->failed = 1;
      tx->is_expired = 1;
      tx->failure = NEO4J_TRANSACTION_FAILED;
    }
  return tx->results;
}

bool tx_defunct(neo4j_transaction_t *tx)
{
    if (tx->is_expired == 1)
    { // if set elsewhere (in tx_run)
	return true;
    }
    if (tx->connection != NULL &&
	neo4j_atomic_bool_get(&(tx->connection->poison_tx)))
    { 
	return true;
    }
    if (tx->failed == 0) {
	tx->is_expired = 0;
    }
    else {
	if (is_tx_timeout_code(neo4j_tx_failure_code(tx)))
	{
	    tx->is_expired = 1;
	}
	else
	{
	    tx->is_expired = 0;
	}
    }
    return tx->is_expired == 1? true : false;
}

// constructor

neo4j_transaction_t *new_transaction(neo4j_config_t *config, neo4j_connection_t *connection, int timeout, const char *mode, const char *dbname) {
  neo4j_transaction_t *tx = neo4j_calloc(config->allocator,
                                         NULL, 1, sizeof(neo4j_transaction_t));
  if (tx == NULL) {
    return NULL; // errno set
  }
  // no database name means the server's default (neo4j_tx_dbname returns NULL)
  if (dbname != NULL && (tx->dbname = strdup(dbname)) == NULL) {
    neo4j_free(config->allocator, tx);
    return NULL;
  }
  tx->allocator = config->allocator;
  tx->logger = neo4j_get_logger(config, "transactions");
  tx->connection = connection;
  tx->mpool = neo4j_std_mpool(config);

  tx->check_defunct = tx_defunct;
  tx->commit = tx_commit;
  tx->rollback = tx_rollback;
  tx->run = tx_run;

  tx->timeout = timeout;
  tx->mode = ( (mode == NULL || strcmp(mode, "r")) ? "w" : "r" );
  tx->is_open = 0;
  tx->is_expired = 0;
  tx->failed = 0;
  tx->failure = 0;
  tx->failure_code = neo4j_null;
  tx->failure_message = neo4j_null;
  tx->bookmarks = NULL;
  tx->num_bookmarks = 0;

  // clear the poisoner - this is a new transaction
  neo4j_atomic_bool_set(&(connection->poison_tx),false);
  return tx;
}

// methods

int neo4j_commit(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  if (!neo4j_tx_is_open(tx) || neo4j_tx_defunct(tx))
  {
      errno = NEO4J_TRANSACTION_DEFUNCT;
      neo4j_log_error(tx->logger,
		      "Attempt to run query in defunct transaction on %p\n",
		      (void *)tx->connection);
      return -1;
  }
  return tx->commit(tx);
}

int neo4j_rollback(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  if (!neo4j_tx_is_open(tx) || neo4j_tx_defunct(tx))
  {
      errno = NEO4J_TRANSACTION_DEFUNCT;
      neo4j_log_error(tx->logger,
		      "Attempt to run query in defunct transaction on %p\n",
		      (void *)tx->connection);
      return -1;
  }
  return tx->rollback(tx);
}

neo4j_result_stream_t *neo4j_run_in_tx(neo4j_transaction_t *tx, const char *statement, neo4j_value_t params)
{
  REQUIRE(tx != NULL, NULL);
  REQUIRE(statement != NULL, NULL);
  REQUIRE(neo4j_type(params) == NEO4J_MAP || neo4j_is_null(params), NULL);
  if (!neo4j_tx_is_open(tx) || neo4j_tx_defunct(tx))
  {
      errno = NEO4J_TRANSACTION_DEFUNCT;
      neo4j_log_error(tx->logger,
		      "Attempt to run query in defunct transaction on %p\n",
		      (void *)tx->connection);
      tx->results = NULL;
      return NULL;
  }
  neo4j_log_trace(tx->logger,
		  "Query on %p via transaction %p\n",
		  (void *)tx->connection, (void *)tx);
  
  return tx->run(tx, statement, params, 0);
}

neo4j_result_stream_t *neo4j_run_in_tx_deferred(neo4j_transaction_t *tx, const char *statement, neo4j_value_t params)
{
  REQUIRE(tx != NULL, NULL);
  REQUIRE(statement != NULL, NULL);
  REQUIRE(neo4j_type(params) == NEO4J_MAP || neo4j_is_null(params), NULL);
  if (!neo4j_tx_is_open(tx) || neo4j_tx_defunct(tx))
  {
      errno = NEO4J_TRANSACTION_DEFUNCT;
      neo4j_log_error(tx->logger,
		      "Attempt to run deferred query in defunct transaction on %p\n",
		      (void *)tx->connection);
      tx->results = NULL;
      return NULL;
  }
  return tx->run(tx, statement, params, 2);
}

neo4j_result_stream_t *neo4j_send_to_tx(neo4j_transaction_t *tx, const char *statement, neo4j_value_t params)
{
  REQUIRE(tx != NULL, NULL);
  REQUIRE(statement != NULL, NULL);
  REQUIRE(neo4j_type(params) == NEO4J_MAP || neo4j_is_null(params), NULL);
  if (!neo4j_tx_is_open(tx) || neo4j_tx_defunct(tx))
  {
      errno = NEO4J_TRANSACTION_DEFUNCT;
      neo4j_log_error(tx->logger,
		      "Attempt to run query in defunct transaction on %p\n",
		      (void *)tx->connection);
      tx->results = NULL;
      return NULL;
  }
  return tx->run(tx, statement, params, 1);
}

// getters

bool neo4j_tx_is_open(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  return (tx->is_open > 0 ? true : false);
}

bool neo4j_tx_defunct(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  return tx->check_defunct(tx);
}

int neo4j_tx_failure(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  return tx->failure;
}

int neo4j_tx_timeout(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, -1);
  return tx->timeout;
}

const char *neo4j_tx_mode(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, NULL);
  return tx->mode;
}

const char *neo4j_tx_dbname(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, NULL);
  return tx->dbname;
}

// The whole string value as a NUL-terminated copy in tx->mpool, valid until neo4j_free_tx (the 128-byte
// thread_local buffer it replaces truncated server messages, and the next call overwrote it). NULL if the
// value is not a string (errno EINVAL) or the copy cannot be allocated (errno ENOMEM).
static const char *tx_cstr(neo4j_transaction_t *tx, neo4j_value_t value, struct tx_cstr *cache)
{
  REQUIRE(neo4j_type(value) == NEO4J_STRING, NULL);
  const char *src = neo4j_ustring_value(value);
  if (cache->str == NULL || cache->src != src) {
    unsigned int length = neo4j_string_length(value);
    char *str = neo4j_mpool_alloc(&tx->mpool, (size_t)length + 1);
    if (str == NULL) {
      return NULL;
    }
    memcpy(str, src, length);
    str[length] = '\0';
    cache->src = src;
    cache->str = str;
  }
  return cache->str;
}

const char *neo4j_tx_failure_code(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, NULL);
  if (neo4j_is_null(tx->failure_code)) {
    return "";
  }
  return tx_cstr(tx, tx->failure_code, &tx->failure_code_str);
}

const char *neo4j_tx_failure_message(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, NULL);
  if (neo4j_is_null(tx->failure_message)) {
    return "";
  }
  return tx_cstr(tx, tx->failure_message, &tx->failure_message_str);
}

const char *neo4j_tx_commit_bookmark(neo4j_transaction_t *tx)
{
  REQUIRE(tx != NULL, NULL);
  if (neo4j_is_null(tx->commit_bookmark)) {
    return NULL;
  }
  return tx_cstr(tx, tx->commit_bookmark, &tx->commit_bookmark_str);
}

// destructor

void neo4j_free_tx(neo4j_transaction_t *tx)
{
  // free bookmarks array space
  if (tx->num_bookmarks > 0) {
    neo4j_free(tx->allocator, (void *)tx->bookmarks);
  }
  free(tx->dbname);
  neo4j_mpool_drain(&tx->mpool);
  neo4j_logger_release(tx->logger);
  // free tx space
  neo4j_free(tx->allocator, tx);
}
