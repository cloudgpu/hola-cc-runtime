/*
 * mcp_client.h — Model Context Protocol client for Hola Agent.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */
#ifndef HOLA_MCP_CLIENT_H
#define HOLA_MCP_CLIENT_H

#include "cJSON.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One spawned MCP server process. */
typedef struct hola_mcp_server hola_mcp_server_t;

/* Spawn an MCP server over stdio.
   command: executable path (searched via PATH)
   args:    NULL-terminated argument array (including argv[0])
   env:     optional NULL-terminated "KEY=VALUE" array
   name:    human-readable server id for error messages
   Returns NULL on failure. */
hola_mcp_server_t *hola_mcp_server_spawn(const char *command,
                                          char **args,
                                          char **env,
                                          const char *name);

/* Connect to a remote MCP server over HTTP.
   url:     Streamable HTTP endpoint that accepts JSON-RPC POST requests
   headers: optional NULL-terminated HTTP headers, e.g. "Authorization: Bearer ..."
   name:    human-readable server id for error messages
   Returns NULL on failure. */
hola_mcp_server_t *hola_mcp_server_connect_http(const char *url,
                                                 char **headers,
                                                 const char *name);

/* Stop the server process and release resources. */
void hola_mcp_server_stop(hola_mcp_server_t *server);

/* True if the server process is still running. */
bool hola_mcp_server_alive(const hola_mcp_server_t *server);

/* Perform the MCP initialize handshake. Returns 0 on success. */
int hola_mcp_server_initialize(hola_mcp_server_t *server);

/* Fetch tools/list result (caller receives the "tools" array, must free). */
cJSON *hola_mcp_server_list_tools(hola_mcp_server_t *server);

/* Call an MCP tool. Returns the tool result content array/object, or NULL.
   Caller frees the returned cJSON. */
cJSON *hola_mcp_server_call_tool(hola_mcp_server_t *server,
                                  const char *tool_name,
                                  const cJSON *arguments);

/* Interrupt an in-flight tool call without waiting for the MCP timeout.
 * Late stdio replies are ignored by request id on the next call. */
cJSON *hola_mcp_server_call_tool_cancellable(hola_mcp_server_t *server,
                                              const char *tool_name,
                                              const cJSON *arguments,
                                              bool (*cancelled)(void *),
                                              void *cancel_userdata);

/* Last error string for the most recent operation. Pointer valid until the
   next operation on the same server. */
const char *hola_mcp_server_last_error(const hola_mcp_server_t *server);

/* Merge one MCP config file's "servers" object into servers (a later file
   wins for same-named servers). Missing, unreadable or unparsable files
   are silently ignored. Shared by hola-coder's mcp_client plugin and its
   --list-mcp-servers listing so both read the same files in the same
   order: ~/.hola/mcp.json, <project>/.hola/mcp.json, then $HOLA_MCP_CONFIG. */
void hola_mcp_merge_config_file(cJSON *servers, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* HOLA_MCP_CLIENT_H */
