#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <stdexcept>

struct sqlite3;
struct sqlite3_stmt;

struct Options {
    std::string command = "query", db, root;
    std::vector<std::string> paths; // query args, empty means "."
    bool json = false, human = false, apparent = false, all = false, zero = false;
    int depth = -1, top = 0, batch_ms = 100, rescan_sec = 3600;
    int64_t block = 1024, min_bytes=1, since_ms=0;
    bool fanotify=false, fanotify_fs=false, require_live=false, sample_idle=false;
    std::string node, repo, commit, vectors, scope;
    std::vector<std::string> hosts;
    int max_age=120;
};

class Stmt;
class DB {
    std::map<std::string,std::unique_ptr<Stmt>> prepared;
public:
    // Only for a fixed set of hot SQL literals. Finish each use with run()
    // or reset() before borrowing the same statement again.
    Stmt& cached(const std::string& sql);
    sqlite3* handle = nullptr;
    // Keep this descriptor open through sqlite3_close. Closing a second
    // descriptor during a read transaction can release SQLite record locks.
    int probe = -1;
    int writer = -1; // borrowed from main
    int64_t heartbeat = 0;
    DB(const std::string& file, bool readonly);
    ~DB();
    DB(const DB&) = delete;
    DB& operator=(const DB&) = delete;
    void exec(const std::string& sql);
    void rollback() noexcept;
    std::string get(const std::string& key);
    void put(const std::string& key, const std::string& value);
    int64_t rowid() const;
    [[noreturn]] void fail(const std::string& context) const;
};

class Stmt {
    DB& db;
    sqlite3_stmt* s = nullptr;
public:
    Stmt(DB& db, const std::string& sql);
    ~Stmt();
    Stmt(const Stmt&) = delete;
    Stmt& operator=(const Stmt&) = delete;
    Stmt& bind(int i, int64_t value);
    Stmt& bind(int i, const std::string& value);
    bool step();
    int64_t num(int col) const;
    std::string str(int col) const;
    void reset();
    void run(); // step to DONE and reset
};

int64_t now_ms();
int query(DB& db, const Options& opt);
int status(DB& db, const Options& opt);
int index_fs(DB& db, const Options& opt);

std::string json_path_value(const std::string& path);
std::string json_string(const std::string& value);
std::string state_of(DB& db);
std::string query_path(const std::string& arg, const std::string& root);
int storage(DB&,const Options&);
int search(DB&,const Options&);
void search_begin(DB&);
void search_finish(DB&, int64_t, const std::function<void()>&);
int observe(DB&,const Options&);
int fleet(const Options&);
