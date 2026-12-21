// SQLite Unix VFS test for shared WAL indexes, snapshots and recovery
// SPDX-License-Identifier: GPL-2.0-only

#include "sqlite3.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static char path[] = "/ext2/tmp/sqlite-XXXXXX";

static void require(int ok, const char* what) {
    if (ok) return;
    printf("[sqlitetest] FAIL %s\n", what);
    fflush(stdout);
    _exit(1);
}

static sqlite3* open_db(void) {
    sqlite3* db = NULL;
    require(sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, "unix") == SQLITE_OK, "open");
    require(sqlite3_wal_autocheckpoint(db, 0) == SQLITE_OK, "disable autocheckpoint");
    return db;
}

static void exec_sql(sqlite3* db, const char* sql) {
    const int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
    if (rc != SQLITE_OK) printf("[sqlitetest] %d %s\n", sqlite3_extended_errcode(db), sqlite3_errmsg(db));
    require(rc == SQLITE_OK, sql);
}

static void scalar(sqlite3* db, const char* sql, const char* expected) {
    sqlite3_stmt* stmt = NULL;
    require(sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW, sql);
    const char* text = (const char*)sqlite3_column_text(stmt, 0);
    require(text && strcmp(text, expected) == 0, sql);
    require(sqlite3_finalize(stmt) == SQLITE_OK, "finalize");
}

static void join(pid_t pid) {
    int status = -1;
    require(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0, "child");
}

static void receive(int fd) {
    char token;
    require(read(fd, &token, 1) == 1, "receive");
}

static void send_token(int fd) {
    require(write(fd, "x", 1) == 1, "send");
}

int main(void) {
    const int fd = mkstemp(path);
    require(fd >= 0 && close(fd) == 0, "temporary database");
    const pid_t writer = fork();
    if (!writer) {
        sqlite3* db = open_db();
        scalar(db, "PRAGMA journal_mode=WAL", "wal");
        exec_sql(db, "CREATE TABLE t(v INTEGER); CREATE INDEX idx ON t(v); INSERT INTO t VALUES(1)");
        // Leave committed frames and an uncommitted transaction for the next process.
        exec_sql(db, "BEGIN IMMEDIATE; INSERT INTO t VALUES(999)");
        require(sqlite3_db_cacheflush(db) == SQLITE_OK, "spill uncommitted pages");
        _exit(0);
    }
    join(writer);

    int ready[2], resume[2];
    require(pipe(ready) == 0 && pipe(resume) == 0, "pipes");
    const pid_t reader = fork();
    require(reader >= 0, "fork");
    if (!reader) {
        close(ready[0]);
        close(resume[1]);
        sqlite3* db = open_db();
        scalar(db, "PRAGMA journal_mode", "wal");
        exec_sql(db, "BEGIN");
        scalar(db, "SELECT sum(v) FROM t", "1");
        send_token(ready[1]);
        receive(resume[0]);
        scalar(db, "SELECT sum(v) FROM t", "1");
        exec_sql(db, "COMMIT");
        scalar(db, "SELECT sum(v) FROM t", "42");
        require(sqlite3_close(db) == SQLITE_OK, "close reader");
        _exit(0);
    }
    close(ready[1]);
    close(resume[0]);
    receive(ready[0]);
    sqlite3* db = open_db();
    exec_sql(db, "INSERT INTO t VALUES(41)");
    int log = -1, copied = -1;
    require(sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_PASSIVE, &log, &copied) == SQLITE_OK &&
            copied >= 0 && copied < log, "reader pins snapshot");
    send_token(resume[1]);
    join(reader);
    close(ready[0]);
    close(resume[1]);
    exec_sql(db, "DELETE FROM t WHERE v=1");
    require(sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, &log, &copied) == SQLITE_OK &&
            log == 0 && copied == 0, "truncate checkpoint");
    require(sqlite3_close(db) == SQLITE_OK, "close writer");
    db = open_db();
    scalar(db, "PRAGMA mmap_size=1048576", "1048576");
    scalar(db, "SELECT sum(v) FROM t", "41");
    scalar(db, "PRAGMA integrity_check", "ok");
    require(sqlite3_close(db) == SQLITE_OK && unlink(path) == 0, "cleanup");
    printf("[sqlitetest] SQLite %s unix WAL recovery, snapshot, checkpoint and integrity OK\n", sqlite3_libversion());
    return 0;
}
