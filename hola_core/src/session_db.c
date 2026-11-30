/*
 * session_db.c — SQLite session persistence.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */
/**
 * session_db.c — SQLite session persistence.
 */

#include "hola/session_db.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <unistd.h>
#include <pthread.h>

#define SCHEMA_SQL \
    "PRAGMA journal_mode = WAL;" \
    "CREATE TABLE IF NOT EXISTS sessions (" \
    "  id TEXT PRIMARY KEY," \
    "  source TEXT," \
    "  user_id TEXT," \
    "  model TEXT," \
    "  model_config TEXT," \
    "  system_prompt TEXT," \
    "  parent_session_id TEXT," \
    "  started_at REAL DEFAULT (strftime('%s','now'))," \
    "  ended_at REAL," \
    "  end_reason TEXT," \
    "  message_count INTEGER DEFAULT 0," \
    "  tool_call_count INTEGER DEFAULT 0," \
    "  api_call_count INTEGER DEFAULT 0," \
    "  input_tokens INTEGER DEFAULT 0," \
    "  cached_input_tokens INTEGER DEFAULT 0," \
    "  output_tokens INTEGER DEFAULT 0," \
    "  reasoning_tokens INTEGER DEFAULT 0," \
    "  title TEXT," \
    "  handoff_state TEXT," \
    "  handoff_platform TEXT," \
    "  handoff_error TEXT," \
    "  runtime_issue TEXT" \
    ");" \
    "CREATE INDEX IF NOT EXISTS idx_sessions_parent ON sessions(parent_session_id);" \
    "CREATE INDEX IF NOT EXISTS idx_sessions_active ON sessions(ended_at, started_at);" \
    "CREATE INDEX IF NOT EXISTS idx_sessions_started_at ON sessions(started_at DESC);" \
    "CREATE INDEX IF NOT EXISTS idx_sessions_source ON sessions(source, started_at DESC);" \
    "CREATE TABLE IF NOT EXISTS messages (" \
    "  id INTEGER PRIMARY KEY AUTOINCREMENT," \
    "  session_id TEXT NOT NULL," \
    "  role TEXT NOT NULL," \
    "  content TEXT," \
    "  tool_call_id TEXT," \
    "  tool_calls TEXT," \
    "  tool_name TEXT," \
    "  reasoning TEXT," \
    "  timestamp REAL DEFAULT (strftime('%s','now'))," \
    "  token_count INTEGER DEFAULT 0," \
    "  finish_reason TEXT," \
    "  FOREIGN KEY(session_id) REFERENCES sessions(id) ON DELETE CASCADE" \
    ");" \
    "CREATE INDEX IF NOT EXISTS idx_messages_session ON messages(session_id, timestamp);" \
    /* FTS5 indexes */ \
    "CREATE VIRTUAL TABLE IF NOT EXISTS messages_fts USING fts5(" \
    "  content, tool_name, tool_calls," \
    "  content_rowid='id'," \
    "  tokenize='unicode61'" \
    ");" \
    "CREATE TRIGGER IF NOT EXISTS messages_fts_insert AFTER INSERT ON messages BEGIN" \
    "  INSERT INTO messages_fts(rowid, content, tool_name, tool_calls)" \
    "  VALUES (NEW.id, NEW.content, NEW.tool_name, NEW.tool_calls);" \
    "END;" \
    "CREATE TRIGGER IF NOT EXISTS messages_fts_delete AFTER DELETE ON messages BEGIN" \
    "  INSERT INTO messages_fts(messages_fts, rowid, content, tool_name, tool_calls)" \
    "  VALUES ('delete', OLD.id, OLD.content, OLD.tool_name, OLD.tool_calls);" \
    "END;" \
    "CREATE TRIGGER IF NOT EXISTS messages_fts_update AFTER UPDATE ON messages BEGIN" \
    "  INSERT INTO messages_fts(messages_fts, rowid, content, tool_name, tool_calls)" \
    "  VALUES ('delete', OLD.id, OLD.content, OLD.tool_name, OLD.tool_calls);" \
    "  INSERT INTO messages_fts(rowid, content, tool_name, tool_calls)" \
    "  VALUES (NEW.id, NEW.content, NEW.tool_name, NEW.tool_calls);" \
    "END;"

struct hola_session_db {
    sqlite3 *db;
    pthread_mutex_t lock;
};

static int exec_sql(sqlite3 *db, const char *sql) {
    char *err = NULL;
    int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
    if (rc != SQLITE_OK && err) sqlite3_free(err);
    return rc;
}

hola_session_db_t *hola_session_db_open(const char *db_path) {
    if (!db_path) db_path = ":memory:";
    hola_session_db_t *sdb = calloc(1, sizeof(*sdb));
    if (!sdb) return NULL;

    int rc = sqlite3_open(db_path, &sdb->db);
    if (rc != SQLITE_OK) {
        free(sdb);
        return NULL;
    }
    sqlite3_busy_timeout(sdb->db, 5000);
    exec_sql(sdb->db, SCHEMA_SQL);
    /* Forward-compatible migration for databases created before cached
     * prompt usage was persisted. Duplicate-column failure is harmless. */
    exec_sql(sdb->db,
             "ALTER TABLE sessions ADD COLUMN cached_input_tokens INTEGER DEFAULT 0;");
    exec_sql(sdb->db, "ALTER TABLE sessions ADD COLUMN runtime_issue TEXT;");
    /* Enforce declared foreign keys. Without this, SQLite silently allows
     * orphan messages and other constraint violations. */
    exec_sql(sdb->db, "PRAGMA foreign_keys = ON;");
    pthread_mutex_init(&sdb->lock, NULL);
    return sdb;
}

void hola_session_db_close(hola_session_db_t *sdb) {
    if (!sdb) return;
    if (sdb->db) sqlite3_close(sdb->db);
    pthread_mutex_destroy(&sdb->lock);
    free(sdb);
}

int hola_session_db_set_runtime_issue(hola_session_db_t *sdb,
                                      const char *session_id, const char *issue) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(sdb->db,
        "UPDATE sessions SET runtime_issue = ? WHERE id = ?;", -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        if (issue) sqlite3_bind_text(stmt, 1, issue, -1, SQLITE_TRANSIENT);
        else sqlite3_bind_null(stmt, 1);
        sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_TRANSIENT);
        rc = sqlite3_step(stmt);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    return rc == SQLITE_DONE ? 0 : -1;
}

char *hola_session_db_get_runtime_issue(hola_session_db_t *sdb,
                                        const char *session_id) {
    if (!sdb || !session_id) return NULL;
    pthread_mutex_lock(&sdb->lock);
    sqlite3_stmt *stmt = NULL;
    char *issue = NULL;
    if (sqlite3_prepare_v2(sdb->db,
        "SELECT runtime_issue FROM sessions WHERE id = ?;", -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *value = (const char *)sqlite3_column_text(stmt, 0);
            if (value) issue = strdup(value);
        }
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    return issue;
}

/* ------------------------------------------------------------------ */
/* Session lifecycle                                                  */
/* ------------------------------------------------------------------ */

int hola_session_db_create_session(hola_session_db_t *sdb,
                                     const char *id,
                                     const char *source,
                                     const char *model,
                                     const char *system_prompt) {
    if (!sdb || !id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "INSERT OR IGNORE INTO sessions (id, source, model, system_prompt) VALUES (?, ?, ?, ?);";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) { pthread_mutex_unlock(&sdb->lock); return -1; }
    sqlite3_bind_text(stmt, 1, id, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, source ? source : "cli", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, model ? model : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, system_prompt ? system_prompt : "", -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_end_session(hola_session_db_t *sdb,
                                  const char *id,
                                  const char *reason) {
    if (!sdb || !id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "UPDATE sessions SET ended_at = strftime('%s','now'), end_reason = ? WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[session_db] prepare failed: %s (rc=%d)\n",
                sqlite3_errmsg(sdb->db), rc);
        pthread_mutex_unlock(&sdb->lock);
        return -1;
    }
    sqlite3_bind_text(stmt, 1, reason ? reason : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, id, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_delete_session(hola_session_db_t *sdb, const char *id) {
    if (!sdb || !id) return -1;
    pthread_mutex_lock(&sdb->lock);
    sqlite3_exec(sdb->db, "BEGIN;", NULL, NULL, NULL);

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(sdb->db,
        "DELETE FROM messages WHERE session_id = ?;", -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) goto delete_fail;
    } else {
        goto delete_fail;
    }

    rc = sqlite3_prepare_v2(sdb->db,
        "DELETE FROM sessions WHERE id = ?;", -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) goto delete_fail;
    } else {
        goto delete_fail;
    }

    sqlite3_exec(sdb->db, "COMMIT;", NULL, NULL, NULL);
    pthread_mutex_unlock(&sdb->lock);
    return 0;

delete_fail:
    sqlite3_exec(sdb->db, "ROLLBACK;", NULL, NULL, NULL);
    pthread_mutex_unlock(&sdb->lock);
    return -1;
}

int hola_session_db_rotate_session(hola_session_db_t *sdb,
                                      const char *old_id,
                                      const char *new_id,
                                      const char *reason) {
    if (!sdb || !old_id || !new_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    int rc = sqlite3_exec(sdb->db, "BEGIN;", NULL, NULL, NULL);
    if (rc != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return -1;
    }

    /* Buffers copied from the old session row. Declared up front so cleanup
     * on the early-exit path is always safe. */
    char *old_source = NULL;
    char *old_model = NULL;
    char *old_system = NULL;
    char *title_copy = NULL;
    char *runtime_issue = NULL;

    /* Verify the old session exists. */
    sqlite3_stmt *stmt = NULL;
    rc = sqlite3_prepare_v2(sdb->db,
        "SELECT source, model, system_prompt, title, runtime_issue FROM sessions WHERE id = ?;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) goto rotate_fail;
    sqlite3_bind_text(stmt, 1, old_id, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        goto rotate_fail;
    }
    /* Copy column values before finalizing the SELECT; sqlite3_column_text
     * pointers are only valid while the statement is alive. */
    const char *old_source_raw = (const char *)sqlite3_column_text(stmt, 0);
    const char *old_model_raw = (const char *)sqlite3_column_text(stmt, 1);
    const char *old_system_raw = (const char *)sqlite3_column_text(stmt, 2);
    const char *old_title_raw = (const char *)sqlite3_column_text(stmt, 3);
    old_source = old_source_raw ? strdup(old_source_raw) : NULL;
    old_model = old_model_raw ? strdup(old_model_raw) : NULL;
    old_system = old_system_raw ? strdup(old_system_raw) : NULL;
    title_copy = old_title_raw ? strdup(old_title_raw) : NULL;
    const char *issue_raw = (const char *)sqlite3_column_text(stmt, 4);
    runtime_issue = issue_raw ? strdup(issue_raw) : NULL;
    sqlite3_finalize(stmt);

    /* End old session. */
    rc = sqlite3_prepare_v2(sdb->db,
        "UPDATE sessions SET ended_at = strftime('%s','now'), end_reason = ? WHERE id = ?;",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) goto rotate_fail;
    sqlite3_bind_text(stmt, 1, reason ? reason : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, old_id, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) goto rotate_fail;

    /* Create new session row linked to old one, preserving source/model/system_prompt. */
    rc = sqlite3_prepare_v2(sdb->db,
        "INSERT INTO sessions (id, source, model, system_prompt, parent_session_id, runtime_issue) VALUES (?, ?, ?, ?, ?, ?);",
        -1, &stmt, NULL);
    if (rc != SQLITE_OK) goto rotate_fail;
    sqlite3_bind_text(stmt, 1, new_id, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, old_source ? old_source : "cli", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, old_model ? old_model : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, old_system ? old_system : "", -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 5, old_id, -1, SQLITE_STATIC);
    if (runtime_issue) sqlite3_bind_text(stmt, 6, runtime_issue, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) goto rotate_fail;

    /* Copy title with auto-numbering. */
    if (title_copy) {
        char new_title[256];
        /* Naive: append " #2". Caller can rename later. */
        snprintf(new_title, sizeof(new_title), "%s #2", title_copy);
        rc = sqlite3_prepare_v2(sdb->db,
            "UPDATE sessions SET title = ? WHERE id = ?;", -1, &stmt, NULL);
        if (rc == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, new_title, -1, SQLITE_STATIC);
            sqlite3_bind_text(stmt, 2, new_id, -1, SQLITE_STATIC);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }
    }

    sqlite3_exec(sdb->db, "COMMIT;", NULL, NULL, NULL);
    free(old_source);
    free(old_model);
    free(old_system);
    free(title_copy);
    free(runtime_issue);
    pthread_mutex_unlock(&sdb->lock);
    return 0;

rotate_fail:
    sqlite3_exec(sdb->db, "ROLLBACK;", NULL, NULL, NULL);
    free(old_source);
    free(old_model);
    free(old_system);
    free(title_copy);
    free(runtime_issue);
    pthread_mutex_unlock(&sdb->lock);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Messages                                                           */
/* ------------------------------------------------------------------ */

int hola_session_db_append_message(hola_session_db_t *sdb,
                                     const char *session_id,
                                     const hola_message_t *msg) {
    if (!sdb || !session_id || !msg) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "INSERT INTO messages (session_id, role, content, tool_call_id, tool_calls, tool_name, reasoning, token_count, finish_reason) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[session_db] prepare failed: %s (rc=%d)\n",
                sqlite3_errmsg(sdb->db), rc);
        pthread_mutex_unlock(&sdb->lock);
        return -1;
    }

    sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, hola_role_str(msg->role), -1, SQLITE_STATIC);
    char *stored = hola_message_text_for_store(msg);   /* images stay out of the DB */
    sqlite3_bind_text(stmt, 3, stored ? stored : (msg->content ? msg->content : ""),
                      -1, SQLITE_TRANSIENT);
    free(stored);
    sqlite3_bind_text(stmt, 4, msg->tool_call_id ? msg->tool_call_id : NULL, -1, SQLITE_STATIC);
    /* Serialize tool_calls */
    char *tc_json = NULL;
    if (msg->tool_calls) {
        cJSON *arr = cJSON_CreateArray();
        for (hola_tool_call_t *tc = msg->tool_calls; tc; tc = tc->next) {
            cJSON *obj = cJSON_CreateObject();
            cJSON_AddStringToObject(obj, "id", tc->id);
            cJSON_AddStringToObject(obj, "name", tc->name);
            cJSON_AddItemToObject(obj, "arguments", cJSON_Duplicate(tc->arguments, 1));
            cJSON_AddItemToArray(arr, obj);
        }
        tc_json = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
    }
    sqlite3_bind_text(stmt, 5, tc_json, -1, SQLITE_TRANSIENT);
    free(tc_json);
    sqlite3_bind_text(stmt, 6, msg->name ? msg->name : NULL, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 7, msg->reasoning ? msg->reasoning : NULL, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 8, (int)msg->token_count);
    sqlite3_bind_text(stmt, 9, msg->finish_reason ? msg->finish_reason : NULL, -1, SQLITE_STATIC);

    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) {
        sqlite3_stmt *ustmt = NULL;
        if (sqlite3_prepare_v2(sdb->db,
                "UPDATE sessions SET message_count = message_count + 1 WHERE id = ?;",
                -1, &ustmt, NULL) == SQLITE_OK) {
            sqlite3_bind_text(ustmt, 1, session_id, -1, SQLITE_STATIC);
            sqlite3_step(ustmt);
            sqlite3_finalize(ustmt);
        }
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

static hola_message_t *row_to_message(sqlite3_stmt *stmt) {
    const char *role = (const char *)sqlite3_column_text(stmt, 0);
    const char *content = (const char *)sqlite3_column_text(stmt, 1);
    const char *tcid = (const char *)sqlite3_column_text(stmt, 2);
    const char *tool_name = (const char *)sqlite3_column_text(stmt, 3);
    const char *reasoning = (const char *)sqlite3_column_text(stmt, 4);
    const char *tool_calls_json = (const char *)sqlite3_column_text(stmt, 5);
    int token_count = sqlite3_column_int(stmt, 6);
    const char *finish_reason = (const char *)sqlite3_column_text(stmt, 7);

    hola_message_t *msg;
    if (tcid && tool_name) {
        msg = hola_message_tool_result(tcid, tool_name, content);
    } else {
        msg = hola_message_new(hola_role_from_str(role), content);
    }
    if (reasoning) {
        free(msg->reasoning);
        msg->reasoning = strdup(reasoning);
    }
    msg->token_count = (unsigned)token_count;
    if (finish_reason) {
        free(msg->finish_reason);
        msg->finish_reason = strdup(finish_reason);
    }

    if (tool_calls_json) {
        cJSON *arr = cJSON_Parse(tool_calls_json);
        if (cJSON_IsArray(arr)) {
            hola_tool_call_t *tail = NULL;
            cJSON *item;
            cJSON_ArrayForEach(item, arr) {
                cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
                cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
                cJSON *args = cJSON_GetObjectItemCaseSensitive(item, "arguments");
                if (!cJSON_IsString(id) || !cJSON_IsString(name)) continue;
                hola_tool_call_t *tc = hola_tool_call_new(id->valuestring, name->valuestring, args);
                if (!msg->tool_calls) msg->tool_calls = tc;
                if (tail) tail->next = tc;
                tail = tc;
            }
        }
        cJSON_Delete(arr);
    }
    return msg;
}

hola_message_t *hola_session_db_load_messages(hola_session_db_t *sdb,
                                                   const char *session_id,
                                                   bool include_ancestors) {
    if (!sdb || !session_id) return NULL;
    pthread_mutex_lock(&sdb->lock);

    /* Resolve the lineage first, then read it oldest -> newest.  Compression
     * rotations point the continuation at its older parent.  The previous
     * implementation read the requested child first and appended its parents
     * afterwards, producing a time-reversed conversation after restart. */
    enum { MAX_SESSION_LINEAGE = 64 };
    char lineage[MAX_SESSION_LINEAGE][128];
    size_t depth = 0;
    char current_id[128];
    strncpy(current_id, session_id, sizeof(current_id) - 1);
    current_id[sizeof(current_id) - 1] = '\0';

    while (depth < MAX_SESSION_LINEAGE) {
        bool cycle = false;
        for (size_t i = 0; i < depth; i++) {
            if (strcmp(lineage[i], current_id) == 0) {
                cycle = true;
                break;
            }
        }
        if (cycle) break;

        snprintf(lineage[depth], sizeof(lineage[depth]), "%s", current_id);
        depth++;

        if (!include_ancestors) break;

        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(sdb->db,
                "SELECT parent_session_id FROM sessions WHERE id = ?;",
                -1, &stmt, NULL) != SQLITE_OK) {
            break;
        }
        sqlite3_bind_text(stmt, 1, current_id, -1, SQLITE_STATIC);
        bool have_parent = false;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *parent = (const char *)sqlite3_column_text(stmt, 0);
            if (parent && *parent) {
                strncpy(current_id, parent, sizeof(current_id) - 1);
                current_id[sizeof(current_id) - 1] = '\0';
                have_parent = true;
            }
        }
        sqlite3_finalize(stmt);
        if (!have_parent) break;
    }

    hola_message_t *head = NULL, *tail = NULL;
    for (size_t n = depth; n > 0; n--) {
        const char *id = lineage[n - 1];
        const char *sql =
            "SELECT role, content, tool_call_id, tool_name, reasoning, "
            "tool_calls, token_count, finish_reason FROM messages "
            "WHERE session_id = ? ORDER BY timestamp ASC, id ASC;";
        sqlite3_stmt *stmt = NULL;
        if (sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL) != SQLITE_OK)
            break;
        sqlite3_bind_text(stmt, 1, id, -1, SQLITE_STATIC);
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            hola_message_t *msg = row_to_message(stmt);
            if (!head) head = msg;
            if (tail) {
                tail->next = msg;
                msg->prev = tail;
            }
            tail = msg;
        }
        sqlite3_finalize(stmt);
    }

    pthread_mutex_unlock(&sdb->lock);
    return head;
}

hola_message_t *hola_session_db_load_thread_messages(hola_session_db_t *sdb,
                                                     const char *session_id,
                                                     bool include_ancestors) {
    if (!sdb || !session_id || !*session_id) return NULL;
    pthread_mutex_lock(&sdb->lock);

    /* The session set. Without include_ancestors it is the session and its
     * descendants. With it, the walk first climbs to the ancestors, then
     * descends from all of them, so the whole tree the session belongs to
     * (siblings included) is loaded. Descendants are walked through
     * parent_session_id links; master/worker sub-sessions are skipped so their
     * work never joins the chat. UNION dedupes rows, so a parent cycle
     * terminates. The set is capped at 201 sessions (200 besides the start).
     * Rows come back in time order across all of them. */
    const char *sql =
        "WITH RECURSIVE "
        "up(id) AS ("
        "  SELECT ?1 WHERE ?2"
        "  UNION"
        "  SELECT p.parent_session_id FROM sessions p JOIN up ON p.id = up.id"
        "  WHERE COALESCE(p.parent_session_id, '') <> ''"
        "), "
        "seed(id) AS (SELECT ?1 UNION SELECT id FROM up), "
        "down(id) AS ("
        "  SELECT id FROM seed"
        "  UNION"
        "  SELECT s.id FROM sessions s JOIN down ON s.parent_session_id = down.id"
        "  WHERE COALESCE(s.source, '') NOT LIKE '%:worker'"
        "), "
        "ids(id) AS (SELECT id FROM down LIMIT 201) "
        "SELECT m.role, m.content, m.tool_call_id, m.tool_name, m.reasoning, "
        "m.tool_calls, m.token_count, m.finish_reason FROM messages m "
        "WHERE m.session_id IN (SELECT id FROM ids) "
        "ORDER BY m.timestamp ASC, m.id ASC;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return NULL;
    }
    sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, include_ancestors ? 1 : 0);

    hola_message_t *head = NULL, *tail = NULL;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        hola_message_t *msg = row_to_message(stmt);
        if (!head) head = msg;
        if (tail) {
            tail->next = msg;
            msg->prev = tail;
        }
        tail = msg;
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    return head;
}

int hola_session_db_replace_messages(hola_session_db_t *sdb,
                                        const char *session_id,
                                        const hola_message_t *messages) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    if (sqlite3_exec(sdb->db, "BEGIN;", NULL, NULL, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return -1;
    }

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(sdb->db,
        "DELETE FROM messages WHERE session_id = ?;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) goto replace_fail;
    sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) goto replace_fail;

    int count = 0;
    for (const hola_message_t *m = messages; m; m = m->next) {
        const char *sql = "INSERT INTO messages (session_id, role, content, tool_call_id, tool_calls, tool_name, reasoning, token_count, finish_reason) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?);";
        rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
        if (rc != SQLITE_OK) goto replace_fail;
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, hola_role_str(m->role), -1, SQLITE_STATIC);
        char *stored = hola_message_text_for_store(m);   /* images stay out of the DB */
        sqlite3_bind_text(stmt, 3, stored ? stored : (m->content ? m->content : ""),
                          -1, SQLITE_TRANSIENT);
        free(stored);
        sqlite3_bind_text(stmt, 4, m->tool_call_id ? m->tool_call_id : NULL, -1, SQLITE_STATIC);
        char *tc_json = NULL;
        if (m->tool_calls) {
            cJSON *arr = cJSON_CreateArray();
            for (hola_tool_call_t *tc = m->tool_calls; tc; tc = tc->next) {
                cJSON *obj = cJSON_CreateObject();
                cJSON_AddStringToObject(obj, "id", tc->id);
                cJSON_AddStringToObject(obj, "name", tc->name);
                cJSON_AddItemToObject(obj, "arguments", cJSON_Duplicate(tc->arguments, 1));
                cJSON_AddItemToArray(arr, obj);
            }
            tc_json = cJSON_PrintUnformatted(arr);
            cJSON_Delete(arr);
        }
        sqlite3_bind_text(stmt, 5, tc_json, -1, SQLITE_TRANSIENT);
        free(tc_json);
        sqlite3_bind_text(stmt, 6, m->name ? m->name : NULL, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 7, m->reasoning ? m->reasoning : NULL, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 8, (int)m->token_count);
        sqlite3_bind_text(stmt, 9, m->finish_reason ? m->finish_reason : NULL, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE) goto replace_fail;
        count++;
    }

    rc = sqlite3_prepare_v2(sdb->db,
        "UPDATE sessions SET message_count = ? WHERE id = ?;", -1, &stmt, NULL);
    if (rc != SQLITE_OK) goto replace_fail;
    sqlite3_bind_int(stmt, 1, count);
    sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_STATIC);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    if (rc != SQLITE_DONE) goto replace_fail;

    sqlite3_exec(sdb->db, "COMMIT;", NULL, NULL, NULL);
    pthread_mutex_unlock(&sdb->lock);
    return 0;

replace_fail:
    sqlite3_exec(sdb->db, "ROLLBACK;", NULL, NULL, NULL);
    pthread_mutex_unlock(&sdb->lock);
    return -1;
}

/* ------------------------------------------------------------------ */
/* Search                                                             */
/* ------------------------------------------------------------------ */

char *hola_session_db_search(hola_session_db_t *sdb,
                               const char *query,
                               const char *source_filter,
                               int limit) {
    if (!sdb || !query) return NULL;
    pthread_mutex_lock(&sdb->lock);

    /* Build query */
    char sql[1024];
    snprintf(sql, sizeof(sql),
        "SELECT m.id, m.session_id, m.role, m.content, m.tool_name, m.timestamp "
        "FROM messages m "
        "JOIN messages_fts fts ON m.id = fts.rowid "
        "WHERE messages_fts MATCH ? "
        "%s "
        "ORDER BY rank LIMIT ?;",
        source_filter ? "AND m.session_id IN (SELECT id FROM sessions WHERE source = ?)" : "");

    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) { pthread_mutex_unlock(&sdb->lock); return NULL; }

    sqlite3_bind_text(stmt, 1, query, -1, SQLITE_STATIC);
    int param = 2;
    if (source_filter) sqlite3_bind_text(stmt, param++, source_filter, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, param, limit);

    cJSON *results = cJSON_CreateArray();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "id", sqlite3_column_int(stmt, 0));
        cJSON_AddStringToObject(obj, "session_id", sqlite3_column_text(stmt, 1) ? (const char*)sqlite3_column_text(stmt, 1) : "");
        cJSON_AddStringToObject(obj, "role", sqlite3_column_text(stmt, 2) ? (const char*)sqlite3_column_text(stmt, 2) : "");
        cJSON_AddStringToObject(obj, "content", sqlite3_column_text(stmt, 3) ? (const char*)sqlite3_column_text(stmt, 3) : "");
        const char *tn = (const char*)sqlite3_column_text(stmt, 4);
        if (tn) cJSON_AddStringToObject(obj, "tool_name", tn);
        cJSON_AddNumberToObject(obj, "timestamp", sqlite3_column_double(stmt, 5));
        cJSON_AddItemToArray(results, obj);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);

    char *out = cJSON_Print(results);
    cJSON_Delete(results);
    return out;
}

char *hola_session_db_search_session(hola_session_db_t *sdb,
                                       const char *query,
                                       const char *session_id,
                                       bool include_ancestors,
                                       int limit) {
    if (!sdb || !query || !session_id) return NULL;
    pthread_mutex_lock(&sdb->lock);

    const char *sql_current =
        "SELECT m.id, m.session_id, m.role, m.content, m.tool_name, m.timestamp "
        "FROM messages m "
        "JOIN messages_fts fts ON m.id = fts.rowid "
        "WHERE messages_fts MATCH ? AND m.session_id = ? "
        "ORDER BY rank LIMIT ?;";

    const char *sql_ancestors =
        "WITH RECURSIVE session_chain(id) AS ("
        "  SELECT id FROM sessions WHERE id = ? "
        "  UNION ALL "
        "  SELECT s.parent_session_id FROM sessions s "
        "  JOIN session_chain sc ON s.id = sc.id "
        "  WHERE s.parent_session_id IS NOT NULL AND s.parent_session_id != ''"
        ") "
        "SELECT m.id, m.session_id, m.role, m.content, m.tool_name, m.timestamp "
        "FROM messages m "
        "JOIN messages_fts fts ON m.id = fts.rowid "
        "WHERE messages_fts MATCH ? AND m.session_id IN (SELECT id FROM session_chain) "
        "ORDER BY rank LIMIT ?;";

    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db,
                                include_ancestors ? sql_ancestors : sql_current,
                                -1, &stmt, NULL);
    if (rc != SQLITE_OK) { pthread_mutex_unlock(&sdb->lock); return NULL; }

    if (include_ancestors) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, query, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, limit);
    } else {
        sqlite3_bind_text(stmt, 1, query, -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 3, limit);
    }

    cJSON *results = cJSON_CreateArray();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "id", sqlite3_column_int(stmt, 0));
        cJSON_AddStringToObject(obj, "session_id", sqlite3_column_text(stmt, 1) ? (const char*)sqlite3_column_text(stmt, 1) : "");
        cJSON_AddStringToObject(obj, "role", sqlite3_column_text(stmt, 2) ? (const char*)sqlite3_column_text(stmt, 2) : "");
        cJSON_AddStringToObject(obj, "content", sqlite3_column_text(stmt, 3) ? (const char*)sqlite3_column_text(stmt, 3) : "");
        const char *tn = (const char*)sqlite3_column_text(stmt, 4);
        if (tn) cJSON_AddStringToObject(obj, "tool_name", tn);
        cJSON_AddNumberToObject(obj, "timestamp", sqlite3_column_double(stmt, 5));
        cJSON_AddItemToArray(results, obj);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);

    char *out = cJSON_Print(results);
    cJSON_Delete(results);
    return out;
}

/* FTS uses AND between bare query words. History questions are usually short
 * paraphrases of an older request, so use bounded OR terms and the common
 * chart/graph vocabulary instead of requiring an exact phrase match. */
static void user_history_fts_query(const char *query, char out[512]) {
    out[0] = '\0';
    if (!query) return;
    char word[32];
    size_t used = 0, count = 0;
    for (const unsigned char *p = (const unsigned char *)query; ; p++) {
        if (isalnum(*p) && used + 1 < sizeof(word)) {
            word[used++] = (char)tolower(*p);
            continue;
        }
        if (used) {
            word[used] = '\0';
            if (used >= 3 && count < 8) {
                const char *term = (!strcmp(word, "chart") || !strcmp(word, "graph") ||
                                    !strcmp(word, "plot")) ?
                    "(chart OR graph OR plot)" : word;
                size_t len = strlen(out), need = strlen(term) + (len ? 4 : 0);
                if (len + need < 512) {
                    if (len) strcat(out, " OR ");
                    strcat(out, term);
                    count++;
                }
            }
            used = 0;
        }
        if (!*p) break;
    }
}

char *hola_session_db_search_user_messages(hola_session_db_t *sdb,
                                           const char *query,
                                           const char *session_id,
                                           int limit) {
    if (!sdb || !query) return NULL;
    char fts[512];
    user_history_fts_query(query, fts);
    if (!fts[0]) return strdup("[]");
    if (limit <= 0) limit = 4;
    if (limit > 8) limit = 8;
    pthread_mutex_lock(&sdb->lock);
    char sql[1024];
    snprintf(sql, sizeof(sql),
        "SELECT m.id, m.session_id, m.content FROM messages m "
        "JOIN messages_fts fts ON m.id = fts.rowid "
        "WHERE messages_fts MATCH ? AND m.role = 'user' %s "
        "AND m.content NOT LIKE 'You are repeating recent read-only%%' "
        "AND m.content NOT LIKE 'You have made %% read-only calls%%' "
        "AND m.content NOT LIKE 'You are being stopped because%%' "
        "ORDER BY rank LIMIT ?",
        session_id ?
            "AND m.session_id = ? AND m.id < "
            "(SELECT MAX(id) FROM messages WHERE session_id = ? AND role = 'user')" : "");
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return NULL;
    }
    sqlite3_bind_text(stmt, 1, fts, -1, SQLITE_TRANSIENT);
    if (session_id) {
        sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3, session_id, -1, SQLITE_TRANSIENT);
    }
    sqlite3_bind_int(stmt, session_id ? 4 : 2, limit);
    cJSON *arr = cJSON_CreateArray();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        cJSON *row = cJSON_CreateObject();
        cJSON_AddNumberToObject(row, "id", sqlite3_column_int64(stmt, 0));
        cJSON_AddStringToObject(row, "session_id",
            sqlite3_column_text(stmt, 1) ? (const char *)sqlite3_column_text(stmt, 1) : "");
        cJSON_AddStringToObject(row, "content",
            sqlite3_column_text(stmt, 2) ? (const char *)sqlite3_column_text(stmt, 2) : "");
        cJSON_AddItemToArray(arr, row);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return json;
}

char *hola_session_db_get_user_message(hola_session_db_t *sdb, long id) {
    if (!sdb || id <= 0) return NULL;
    pthread_mutex_lock(&sdb->lock);
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT session_id, content FROM messages WHERE id = ? AND role = 'user'";
    if (sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL) != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return NULL;
    }
    sqlite3_bind_int64(stmt, 1, id);
    cJSON *row = NULL;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        row = cJSON_CreateObject();
        char mid[40];
        snprintf(mid, sizeof(mid), "msg-%ld", id);
        cJSON_AddStringToObject(row, "id", mid);
        cJSON_AddStringToObject(row, "kind", "user");
        cJSON_AddStringToObject(row, "source", "session_db");
        cJSON_AddStringToObject(row, "session_id",
            sqlite3_column_text(stmt, 0) ? (const char *)sqlite3_column_text(stmt, 0) : "");
        cJSON_AddStringToObject(row, "content",
            sqlite3_column_text(stmt, 1) ? (const char *)sqlite3_column_text(stmt, 1) : "");
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    char *json = row ? cJSON_PrintUnformatted(row) : NULL;
    cJSON_Delete(row);
    return json;
}

/* ------------------------------------------------------------------ */
/* Metadata                                                           */
/* ------------------------------------------------------------------ */

int hola_session_db_set_parent(hola_session_db_t *sdb,
                               const char *session_id,
                               const char *parent_session_id) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "UPDATE sessions SET parent_session_id = ? WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        if (parent_session_id) sqlite3_bind_text(stmt, 1, parent_session_id, -1, SQLITE_STATIC);
        else sqlite3_bind_null(stmt, 1);
        sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_set_title(hola_session_db_t *sdb,
                                const char *session_id,
                                const char *title) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "UPDATE sessions SET title = ? WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, title ? title : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_set_model(hola_session_db_t *sdb,
                                const char *session_id,
                                const char *model) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "UPDATE sessions SET model = ? WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, model ? model : "", -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 2, session_id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

char *hola_session_db_get_system_prompt(hola_session_db_t *sdb,
                                          const char *session_id) {
    if (!sdb || !session_id) return NULL;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "SELECT system_prompt FROM sessions WHERE id = ?;";
    sqlite3_stmt *stmt;
    char *out = NULL;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const char *sp = (const char *)sqlite3_column_text(stmt, 0);
            if (sp && *sp) out = strdup(sp);
        }
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return out;
}

int hola_session_db_record_api_call(hola_session_db_t *sdb,
                                    const char *session_id,
                                    unsigned input_tokens,
                                    unsigned output_tokens,
                                    unsigned reasoning_tokens,
                                    unsigned cached_input_tokens) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql =
        "UPDATE sessions SET "
        "api_call_count = api_call_count + 1, "
        "input_tokens = input_tokens + ?, "
        "cached_input_tokens = cached_input_tokens + ?, "
        "output_tokens = output_tokens + ?, "
        "reasoning_tokens = reasoning_tokens + ? "
        "WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, (int)input_tokens);
        sqlite3_bind_int(stmt, 2, (int)cached_input_tokens);
        sqlite3_bind_int(stmt, 3, (int)output_tokens);
        sqlite3_bind_int(stmt, 4, (int)reasoning_tokens);
        sqlite3_bind_text(stmt, 5, session_id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_get_usage(hola_session_db_t *sdb, const char *session_id, hola_session_usage_t *out) {
    if (!sdb || !session_id || !out) return -1;
    memset(out, 0, sizeof(*out));
    int found = -1;
    pthread_mutex_lock(&sdb->lock);
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(sdb->db,
            "SELECT input_tokens, output_tokens, reasoning_tokens, cached_input_tokens FROM sessions WHERE id = ?;",
            -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            out->input = (unsigned long)sqlite3_column_int64(stmt, 0);
            out->output = (unsigned long)sqlite3_column_int64(stmt, 1);
            out->reasoning = (unsigned long)sqlite3_column_int64(stmt, 2);
            out->cached = (unsigned long)sqlite3_column_int64(stmt, 3);
            found = 0;
        }
        sqlite3_finalize(stmt);
    }
    if (found == 0 && sqlite3_prepare_v2(sdb->db,
            "SELECT COALESCE(SUM(input_tokens), 0), COALESCE(SUM(output_tokens), 0) FROM sessions WHERE parent_session_id = ?;",
            -1, &stmt, NULL) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            out->worker_input = (unsigned long)sqlite3_column_int64(stmt, 0);
            out->worker_output = (unsigned long)sqlite3_column_int64(stmt, 1);
        }
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return found;
}

int hola_session_db_record_tool_call(hola_session_db_t *sdb,
                                     const char *session_id) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql =
        "UPDATE sessions SET tool_call_count = tool_call_count + 1 WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, session_id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_update_token_counts(hola_session_db_t *sdb,
                                          const char *session_id,
                                          unsigned input_tokens,
                                          unsigned output_tokens,
                                          unsigned reasoning_tokens) {
    if (!sdb || !session_id) return -1;
    pthread_mutex_lock(&sdb->lock);
    const char *sql = "UPDATE sessions SET input_tokens = input_tokens + ?, output_tokens = output_tokens + ?, reasoning_tokens = reasoning_tokens + ? WHERE id = ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_bind_int(stmt, 1, (int)input_tokens);
        sqlite3_bind_int(stmt, 2, (int)output_tokens);
        sqlite3_bind_int(stmt, 3, (int)reasoning_tokens);
        sqlite3_bind_text(stmt, 4, session_id, -1, SQLITE_STATIC);
        rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }
    pthread_mutex_unlock(&sdb->lock);
    return (rc == SQLITE_DONE) ? 0 : -1;
}

int hola_session_db_cleanup_empty_sessions(hola_session_db_t *sdb) {
    if (!sdb) return -1;
    pthread_mutex_lock(&sdb->lock);
    sqlite3_exec(sdb->db, "BEGIN;", NULL, NULL, NULL);

    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(sdb->db,
        "DELETE FROM messages WHERE session_id IN ("
        "  SELECT s.id FROM sessions s LEFT JOIN messages m ON m.session_id = s.id "
        "  WHERE s.message_count = 0 AND m.id IS NULL AND "
        "        (s.parent_session_id IS NULL OR s.parent_session_id = '')"
        ");",
        -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    rc = sqlite3_prepare_v2(sdb->db,
        "DELETE FROM sessions WHERE message_count = 0 AND id NOT IN ("
        "  SELECT DISTINCT session_id FROM messages WHERE session_id IS NOT NULL"
        ") AND (parent_session_id IS NULL OR parent_session_id = '');",
        -1, &stmt, NULL);
    if (rc == SQLITE_OK) {
        sqlite3_step(stmt);
        sqlite3_finalize(stmt);
    }

    sqlite3_exec(sdb->db, "COMMIT;", NULL, NULL, NULL);
    pthread_mutex_unlock(&sdb->lock);
    return 0;
}

char *hola_session_db_list_recent(hola_session_db_t *sdb, int limit) {
    if (!sdb) return NULL;
    if (limit <= 0) limit = 20;
    pthread_mutex_lock(&sdb->lock);
    const char *sql =
        "SELECT s.id, s.model, s.started_at, s.ended_at, s.end_reason, "
        "CASE WHEN s.message_count > 0 THEN s.message_count "
        "     ELSE (SELECT COUNT(*) FROM messages m WHERE m.session_id = s.id) END AS real_message_count, "
        "s.title, s.parent_session_id "
        "FROM sessions s ORDER BY s.started_at DESC LIMIT ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return NULL;
    }
    sqlite3_bind_int(stmt, 1, limit);
    cJSON *arr = cJSON_CreateArray();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id", sqlite3_column_text(stmt, 0) ? (const char *)sqlite3_column_text(stmt, 0) : "");
        cJSON_AddStringToObject(obj, "model", sqlite3_column_text(stmt, 1) ? (const char *)sqlite3_column_text(stmt, 1) : "");
        cJSON_AddNumberToObject(obj, "started_at", sqlite3_column_double(stmt, 2));
        cJSON_AddNumberToObject(obj, "ended_at", sqlite3_column_type(stmt, 3) == SQLITE_NULL ? 0.0 : sqlite3_column_double(stmt, 3));
        cJSON_AddStringToObject(obj, "end_reason", sqlite3_column_text(stmt, 4) ? (const char *)sqlite3_column_text(stmt, 4) : "");
        cJSON_AddNumberToObject(obj, "message_count", sqlite3_column_int(stmt, 5));
        cJSON_AddStringToObject(obj, "title", sqlite3_column_text(stmt, 6) ? (const char *)sqlite3_column_text(stmt, 6) : "");
        if (sqlite3_column_text(stmt, 7))
            cJSON_AddStringToObject(obj, "parent", (const char *)sqlite3_column_text(stmt, 7));
        cJSON_AddItemToArray(arr, obj);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    char *out = cJSON_Print(arr);
    cJSON_Delete(arr);
    return out;
}

char *hola_session_db_list_recent_by_source(hola_session_db_t *sdb,
                                              const char *source,
                                              int limit) {
    if (!sdb || !source) return NULL;
    if (limit <= 0) limit = 20;
    pthread_mutex_lock(&sdb->lock);
    const char *sql =
        "SELECT s.id, s.model, s.started_at, s.ended_at, s.end_reason, "
        "CASE WHEN s.message_count > 0 THEN s.message_count "
        "     ELSE (SELECT COUNT(*) FROM messages m WHERE m.session_id = s.id) END AS real_message_count, "
        "s.title, s.parent_session_id "
        "FROM sessions s WHERE s.source = ? ORDER BY s.started_at DESC LIMIT ?;";
    sqlite3_stmt *stmt;
    int rc = sqlite3_prepare_v2(sdb->db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK) {
        pthread_mutex_unlock(&sdb->lock);
        return NULL;
    }
    sqlite3_bind_text(stmt, 1, source, -1, SQLITE_STATIC);
    sqlite3_bind_int(stmt, 2, limit);
    cJSON *arr = cJSON_CreateArray();
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "id", sqlite3_column_text(stmt, 0) ? (const char *)sqlite3_column_text(stmt, 0) : "");
        cJSON_AddStringToObject(obj, "model", sqlite3_column_text(stmt, 1) ? (const char *)sqlite3_column_text(stmt, 1) : "");
        cJSON_AddNumberToObject(obj, "started_at", sqlite3_column_double(stmt, 2));
        cJSON_AddNumberToObject(obj, "ended_at", sqlite3_column_type(stmt, 3) == SQLITE_NULL ? 0.0 : sqlite3_column_double(stmt, 3));
        cJSON_AddStringToObject(obj, "end_reason", sqlite3_column_text(stmt, 4) ? (const char *)sqlite3_column_text(stmt, 4) : "");
        cJSON_AddNumberToObject(obj, "message_count", sqlite3_column_int(stmt, 5));
        cJSON_AddStringToObject(obj, "title", sqlite3_column_text(stmt, 6) ? (const char *)sqlite3_column_text(stmt, 6) : "");
        if (sqlite3_column_text(stmt, 7))
            cJSON_AddStringToObject(obj, "parent", (const char *)sqlite3_column_text(stmt, 7));
        cJSON_AddItemToArray(arr, obj);
    }
    sqlite3_finalize(stmt);
    pthread_mutex_unlock(&sdb->lock);
    char *out = cJSON_Print(arr);
    cJSON_Delete(arr);
    return out;
}
