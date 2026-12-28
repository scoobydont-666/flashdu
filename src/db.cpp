#include "common.hpp"
#include "sqlite_api.hpp"
#include <chrono>
#include <fcntl.h>
#include <unistd.h>

int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

DB::DB(const std::string& file, bool readonly) {
    int flags = readonly ? SQLITE_OPEN_READONLY : SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
    flags |= SQLITE_OPEN_NOMUTEX | SQLITE_OPEN_NOFOLLOW;
    if (sqlite3_open_v2(file.c_str(), &handle, flags, nullptr) != SQLITE_OK) {
        std::string reason = handle ? sqlite3_errmsg(handle) : "out of memory";
        sqlite3_close_v2(handle);
        throw std::runtime_error(file + ": " + reason + (readonly ? " (start flashdu watch first)" : ""));
    }
    sqlite3_busy_timeout(handle, 2500);
    if (readonly && file!=":memory:") probe=open(file.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
}
DB::~DB() { prepared.clear(); sqlite3_close_v2(handle); if (probe>=0) close(probe); }
void DB::fail(const std::string& context) const {
    throw std::runtime_error(context + ": " + sqlite3_errmsg(handle));
}
void DB::exec(const std::string& sql) {
    if (sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK) fail("SQL");
}
int64_t DB::rowid() const { return sqlite3_last_insert_rowid(handle); }
Stmt& DB::cached(const std::string& sql) {
    auto& statement = prepared[sql];
    if (!statement) statement = std::make_unique<Stmt>(*this,sql);
    return *statement;
}
std::string DB::get(const std::string& key) {
    auto& s = cached("SELECT v FROM meta WHERE k=?");
    auto value = s.bind(1,key).step() ? s.str(0) : "";
    s.reset();
    return value;
}
void DB::put(const std::string& key, const std::string& value) {
    cached("INSERT INTO meta VALUES(?,?) ON CONFLICT(k) DO UPDATE "
           "SET v=excluded.v WHERE v<>excluded.v").bind(1,key).bind(2,value).run();
}

Stmt::Stmt(DB& db_, const std::string& sql) : db(db_) {
    if (sqlite3_prepare_v2(db.handle, sql.c_str(), -1, &s, nullptr) != SQLITE_OK) db.fail("prepare");
}
Stmt::~Stmt() { sqlite3_finalize(s); }
Stmt& Stmt::bind(int i, int64_t value) {
    if (sqlite3_bind_int64(s,i,value) != SQLITE_OK) db.fail("bind integer");
    return *this;
}
Stmt& Stmt::bind(int i, const std::string& value) {
    if (sqlite3_bind_text(s,i,value.data(),static_cast<int>(value.size()),SQLITE_TRANSIENT) != SQLITE_OK)
        db.fail("bind text");
    return *this;
}
bool Stmt::step() {
    int r = sqlite3_step(s);
    if (r == SQLITE_ROW) return true;
    if (r == SQLITE_DONE) return false;
    db.fail("step");
}
void Stmt::run() {
    if (step()) db.fail("unexpected row");
    reset();
}
void Stmt::reset() {
    if (sqlite3_reset(s) != SQLITE_OK) db.fail("reset");
}
int64_t Stmt::num(int col) const { return sqlite3_column_int64(s,col); }
std::string Stmt::str(int col) const {
    auto p = reinterpret_cast<const char*>(sqlite3_column_text(s,col));
    return p ? std::string(p,sqlite3_column_bytes(s,col)) : std::string();
}
void DB::rollback() noexcept { sqlite3_exec(handle,"ROLLBACK",nullptr,nullptr,nullptr); }
