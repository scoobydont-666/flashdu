#pragma once
// A minimal declaration of the stable sqlite3 C ABI for Linux builds with
// just the runtime package installed. Use the system header when available.
#if __has_include(<sqlite3.h>)
#include <sqlite3.h>
#else
extern "C" {
struct sqlite3;
struct sqlite3_stmt;
int sqlite3_open_v2(const char*,sqlite3**,int,const char*);
int sqlite3_close_v2(sqlite3*);
int sqlite3_busy_timeout(sqlite3*,int);
void sqlite3_progress_handler(sqlite3*,int,int(*)(void*),void*);
const char* sqlite3_errmsg(sqlite3*);
int sqlite3_exec(sqlite3*,const char*,int(*)(void*,int,char**,char**),void*,char**);
int sqlite3_prepare_v2(sqlite3*,const char*,int,sqlite3_stmt**,const char**);
int sqlite3_finalize(sqlite3_stmt*);
int sqlite3_step(sqlite3_stmt*);
int sqlite3_reset(sqlite3_stmt*);
int sqlite3_bind_int64(sqlite3_stmt*,int,long long);
int sqlite3_bind_text(sqlite3_stmt*,int,const char*,int,void(*)(void*));
long long sqlite3_last_insert_rowid(sqlite3*);
long long sqlite3_column_int64(sqlite3_stmt*,int);
const unsigned char* sqlite3_column_text(sqlite3_stmt*,int);
int sqlite3_column_bytes(sqlite3_stmt*,int);
}
#define SQLITE_TRANSIENT ((void(*)(void*))-1)
constexpr int SQLITE_OPEN_READONLY=1, SQLITE_OPEN_READWRITE=2, SQLITE_OPEN_CREATE=4;
constexpr int SQLITE_OPEN_NOMUTEX=0x8000, SQLITE_OPEN_NOFOLLOW=0x01000000;
constexpr int SQLITE_OK=0, SQLITE_ROW=100, SQLITE_DONE=101;
#endif
