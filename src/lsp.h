// LSP transport (JSON-RPC over stdin/stdout, Content-Length framed), after rdap's dap.c: a
// reader thread queues incoming messages; the main thread takes them; sending is serialized.
// Other threads (the worker's and the indexers') post internal messages into the same queue, so all of jls's
// state lives on the main thread and needs no locks.
#pragma once

#include <stdbool.h>

#include "json.h"

void lsp_init(int in_fd, int out_fd);
void lsp_start_reader(void);

// the next queued message, waiting at most `ms` (-1: forever); NULL on timeout. A client that
// went away gives {"jls":"eof"}. The caller frees it.
Json *lsp_next(int ms);
void lsp_post(Json *msg); // from any thread

void lsp_send(Json *msg); // adds "jsonrpc"; frees msg
void lsp_respond(const Json *id, Json *result); // result may be NULL (null)
void lsp_error(const Json *id, int code, const char *message);
void lsp_notify(const char *method, Json *params);
void lsp_log_message(int type, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
