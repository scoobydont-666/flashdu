#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <stdexcept>

struct sqlite3;
struct sqlite3_stmt;

struct Options {
    std::string command = "query", db, root;
    std::vector<std::string> paths; // query args, empty means "."
    bool json = false, human = false, apparent = false, all = false, zero = false, quiet = false;
    int depth = -1, top = 0, batch_ms = 100, rescan_sec = 3600;
    int64_t block = 1024;
};

class DB {
public:
    sqlite3* handle = nullptr;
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
