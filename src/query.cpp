#include "common.hpp"
#include "live.hpp"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <climits>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <unordered_map>

namespace {
using std::string;
constexpr char digits[] = "0123456789abcdef";

// Unix filenames are byte strings. Leave Unicode intact and provide the exact
// path as hex alongside the display path when JSON cannot represent its bytes.
bool quoted(string& out, const string& s) {
    bool exact = true;
    out += '"';
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        if (c < 0x80) {
            if (c < 32 || c == 127) {
                out += "\\u00";
                out += digits[c >> 4];
                out += digits[c & 15];
            } else {
                if (c == '"' || c == '\\') out += '\\';
                out += static_cast<char>(c);
            }
            ++i;
            continue;
        }
        size_t n = (c < 0xc2 || c > 0xf4) ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        bool valid = n != 0 && i + n <= s.size();
        for (size_t j = 1; valid && j < n; ++j) valid = (s[i + j] & 0xc0) == 0x80;
        if (valid) {
            unsigned char second = s[i + 1];
            valid = !(c == 0xe0 && second < 0xa0) && !(c == 0xed && second >= 0xa0)
                 && !(c == 0xf0 && second < 0x90) && !(c == 0xf4 && second >= 0x90);
        }
        if (valid) {
            out.append(s, i, n);
            i += n;
        } else {
            exact = false;
            out += "\\ufffd";
            ++i;
        }
    }
    out += '"';
    return exact;
}

void json_path(string& out, const string& path, const char* key) {
    if (quoted(out, path)) return;
    out += ",\"";
    out += key;
    out += "_hex\":\"";
    for (unsigned char c : path) {
        out += digits[c >> 4];
        out += digits[c & 15];
    }
    out += '"';
}

string display(const string& s) {
    if (std::none_of(s.begin(), s.end(), [](unsigned char c){ return c < 32 || c == 127; }))
        return s;
    string result;
    quoted(result, s);
    return result;
}

string human(int64_t bytes) {
    char text[40];
    live_api::format(text,bytes,1,true);
    return text;
}

struct Node {
    int64_t id = 0, kind = 0, alloc = 0, size = 0, items = 0;
    Node() = default;
    explicit Node(const Stmt& s)
        : id(s.num(0)), kind(s.num(1)), alloc(s.num(2)), size(s.num(3)), items(s.num(4)) {}
    string totals() const {
        return ",\"allocated\":" + std::to_string(alloc) + ",\"apparent\":" +
               std::to_string(size) + ",\"items\":" + std::to_string(items);
    }
};

struct Snapshot {
    std::unordered_map<string,string> meta;
    Node root;
    string path, state, reason;
    std::vector<string> skipped_paths;
    int64_t age, heartbeat_age;

    int64_t number(const string& key) const {
        auto it = meta.find(key);
        if (it == meta.end()) return 0;
        const auto& v = it->second;
        int64_t n = 0;
        auto res = std::from_chars(v.data(), v.data() + v.size(), n);
        return res.ec == std::errc() && res.ptr == v.data() + v.size() ? n : 0;
    }

    explicit Snapshot(DB& db) {
        Stmt metadata(db, "SELECT k,v FROM meta");
        while (metadata.step()) meta.emplace(metadata.str(0), metadata.str(1));
        path = meta["root"];
        state = meta["state"];
        reason = meta["reason"];
        const auto& sp = meta["skipped_paths"];
        for (size_t pos = 0; pos < sp.size(); ) {
            auto nl = sp.find('\n', pos);
            auto part = sp.substr(pos, nl == string::npos ? string::npos : nl - pos);
            if (!part.empty()) skipped_paths.push_back(std::move(part));
            if (nl == string::npos) break;
            pos = nl + 1;
        }
        if (state.empty()) state = "empty";
        auto now = now_ms();
        auto updated = number("updated"), heartbeat = number("heartbeat");
        age = updated > 0 ? std::max<int64_t>(0, now - updated) : -1;
        heartbeat_age = heartbeat > 0 ? std::max<int64_t>(0, now / 1000 - heartbeat) : -1;
        if (state == "ready" || state == "scanning" || state == "repairing" || state == "degraded") {
            auto pid = number("pid");
            if (pid <= 0 || pid > INT_MAX || (kill(static_cast<pid_t>(pid), 0) && errno == ESRCH)) {
                state = "stale";
                reason = "indexer is no longer running";
            } else if (state == "ready" && heartbeat_age > 30) {
                state = "stale";
                reason = "indexer heartbeat is overdue";
            }
        }
        Stmt row(db, "SELECT id,kind,alloc,size,items FROM nodes WHERE id=1");
        if (row.step()) root = Node(row);
    }
};

void write_output(const string& text) {
    if (std::fwrite(text.data(), 1, text.size(), stdout) != text.size())
        throw std::runtime_error("cannot write output");
}

struct Output {
    const Options& opt;
    string buffer;
    bool first = true;
    explicit Output(const Options& o) : opt(o) {
        if (opt.json) buffer += '[';
    }
    void emit(const Node& row, const string& path) {
        if (opt.json) {
            if (!first) buffer += ',';
            first = false;
            buffer += "{\"path\":";
            json_path(buffer, path, "path");
            buffer += row.totals();
            buffer += ",\"kind\":\"";
            buffer += row.kind == 1 ? "directory" : row.kind == 2 ? "symlink" : "file";
            buffer += "\"}";
        } else {
            auto bytes = opt.apparent ? row.size : row.alloc;
            buffer += opt.human ? human(bytes) : std::to_string(live_api::units(bytes, opt.block));
            buffer += '\t';
            if (opt.zero) buffer += path;
            else buffer += display(path);
            buffer += opt.zero ? '\0' : '\n';
        }
        if (buffer.size() >= 65536) {
            write_output(buffer);
            buffer.clear();
        }
    }
    void finish() {
        if (opt.json) buffer += "]\n";
        write_output(buffer);
        if (std::fflush(stdout)) throw std::runtime_error("cannot flush output");
    }
};

string absolute_path(const string& arg) {
    auto p = std::filesystem::absolute(arg).lexically_normal();
    if (p != p.root_path() && p.filename().empty()) p = p.parent_path();
    return p == p.root_path() ? "/" : p.native();
}

Node lookup(DB& db, const Snapshot& snap, const string& path) {
    if (path == snap.path) return snap.root;
    if (snap.path != "/" && path.compare(0, snap.path.size() + 1, snap.path + '/') != 0) return {};
    size_t start = snap.path == "/" ? 1 : snap.path.size() + 1;
    Node node = snap.root;
    Stmt child(db, "SELECT id,kind,alloc,size,items FROM nodes WHERE parent=?1 AND name=?2");
    while (start < path.size()) {
        auto end = path.find('/', start);
        child.bind(1, node.id).bind(2, path.substr(start, end - start));
        if (!child.step()) return {};
        node = Node(child);
        child.reset();
        if (end == string::npos) break;
        start = end + 1;
    }
    return node;
}

void list(DB& db, const Options& opt, Output& out, const Node& base, string path) {
    const string select = "SELECT id,kind,alloc,size,items,name FROM nodes WHERE parent=?1 ";
    if (opt.top > 0) {
        Stmt largest(db, select + "ORDER BY " + (opt.apparent ? "size" : "alloc")
                                 + " DESC,name LIMIT ?2");
        largest.bind(1, base.id).bind(2, opt.top);
        if (path != "/") path += '/';
        while (largest.step()) out.emit(Node(largest), path + largest.str(5));
        return;
    }
    if (opt.depth == 0 || base.kind != 1) {
        out.emit(base, path);
        return;
    }

    // Reuse one ordered SQL cursor per depth. A directory with millions of
    // files never needs a separate in-memory copy of its child list.
    struct Frame { Node row; size_t restore; bool started; };
    std::vector<Frame> stack{{base, 0, false}};
    std::vector<std::unique_ptr<Stmt>> cursors;
    const string sql = select + (opt.all ? "" : "AND kind=1 ") + "ORDER BY name";
    while (!stack.empty()) {
        auto& frame = stack.back();
        size_t depth = stack.size() - 1;
        if (depth == cursors.size()) cursors.push_back(std::make_unique<Stmt>(db, sql));
        Stmt& cursor = *cursors[depth];
        if (!frame.started) {
            cursor.bind(1, frame.row.id);
            frame.started = true;
        }
        if (!cursor.step()) {
            cursor.reset();
            out.emit(frame.row, path);
            path.resize(frame.restore);
            stack.pop_back();
            continue;
        }
        Node child(cursor);
        size_t restore = path.size();
        if (path != "/") path += '/';
        path += cursor.str(5);
        if (child.kind == 1 && (opt.depth < 0 || depth + 1 < static_cast<size_t>(opt.depth))) {
            stack.push_back({child, restore, false});
        } else {
            out.emit(child, path);
            path.resize(restore);
        }
    }
}
} // namespace

int query(DB& db, const Options& opt) {
    Snapshot snap(db);
    if (!snap.root.id || snap.path.empty() || snap.number("generation") <= 0)
        throw std::runtime_error("no completed index yet; run scan or wait for watch to finish indexing");
    if (!opt.quiet && snap.state != "ready")
        std::fprintf(stderr, "flashdu: serving cached totals (state %s%s%s)\n",
                     display(snap.state).c_str(), snap.reason.empty() ? "" : ", ",
                     display(snap.reason).c_str());
    int result = 0;
    Output out(opt);
    auto visit = [&](const string& arg) {
        string path = absolute_path(arg);
        Node node = lookup(db, snap, path);
        if (!node.id) {
            std::error_code ec;
            auto canon = std::filesystem::weakly_canonical(arg, ec).native();
            if (!ec && !canon.empty() && canon != path) {
                Node cnode = lookup(db, snap, canon);
                if (cnode.id) { node = cnode; path = std::move(canon); }
            }
        }
        if (node.id) list(db, opt, out, node, path);
        else {
            string matched_skip;
            for (const auto& mp : snap.skipped_paths) {
                if (path == mp || (path.size() > mp.size() && path.compare(0, mp.size(), mp) == 0 && path[mp.size()] == '/')) {
                    matched_skip = mp;
                    break;
                }
            }
            if (!matched_skip.empty())
                std::fprintf(stderr, "flashdu: path is on another filesystem (skipped mountpoint %s, root %s)\n",
                             display(matched_skip).c_str(), display(snap.path).c_str());
            else
                std::fprintf(stderr, "flashdu: path not indexed: %s (root %s)\n",
                             display(path).c_str(), display(snap.path).c_str());
            result = 1;
        }
    };
    if (opt.paths.empty()) visit(".");
    else for (const auto& path : opt.paths) visit(path);
    out.finish();
    return result;
}

int status(DB& db, const Options& opt) {
    Snapshot s(db);
    string out;
    if (opt.json) {
        out = "{\"root\":";
        json_path(out, s.path, "root");
        out += ",\"state\":";
        quoted(out, s.state);
        out += ",\"reason\":";
        quoted(out, s.reason);
        out += s.root.totals();
        out += ",\"age_ms\":" + std::to_string(s.age);
        out += ",\"heartbeat_age_s\":" + std::to_string(s.heartbeat_age);
        for (const char* key : {"pid", "heartbeat", "updated", "watches", "errors", "overflows",
                                "generation", "last_scan_ms", "events", "skipped"}) {
            out += ",\"";
            out += key;
            out += "\":" + std::to_string(s.number(key));
        }
        out += ",\"skipped_paths\":[";
        for (size_t i = 0; i < s.skipped_paths.size(); ++i) {
            if (i) out += ',';
            quoted(out, s.skipped_paths[i]);
        }
        out += "]}\n";
    } else {
        out = display(s.state) + "  " + display(s.path) + "\n";
        if (!s.reason.empty()) out += display(s.reason) + "\n";
        out += human(s.root.alloc) + " allocated, " + human(s.root.size) + " apparent, " +
               std::to_string(s.root.items) + " items\n";
        out += "Last update " + (s.age < 0 ? "unknown" : std::to_string(s.age) + " ms ago");
        out += ", heartbeat " + (s.heartbeat_age < 0 ? "unknown" : std::to_string(s.heartbeat_age) + " s ago");
        out += ", scan " + std::to_string(s.number("last_scan_ms")) + " ms\n";
        for (const char* key : {"generation", "pid", "watches", "events", "overflows", "errors", "skipped"}) {
            out += key;
            out += " " + std::to_string(s.number(key)) + "  ";
        }
        out += '\n';
    }
    write_output(out);
    if (std::fflush(stdout)) throw std::runtime_error("cannot flush output");
    return 0;
}
