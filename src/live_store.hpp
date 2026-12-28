#pragma once
// Included after the directory graph types in index.cpp. Keep only directory
// edges in the direct lookup table. The SQLite WAL remains authoritative.
class LiveStore {
    using Header=live_api::Header;
    using Slot=live_api::Slot;
    Fd file;
    Header header{};
    vector<Slot> table;
    vector<size_t> erased;
    size_t occupied=0;
    bool disabled=false;
    bool lock(short type, int start) const {
        struct flock fl{};
        fl.l_type=type;
        fl.l_start=start;
        fl.l_len=1;
        return fcntl(file.fd,F_SETLK,&fl)==0;
    }
    bool write_at(const void* data, size_t n, size_t offset) {
        return pwrite(file.fd,data,n,offset)==static_cast<ssize_t>(n);
    }
    bool persist(size_t i) {
        return write_at(&table[i],sizeof(Slot),sizeof(Header)+i*sizeof(Slot));
    }
    void disable() {
        reset();
        disabled=true;
        std::fprintf(stderr,"flashdu: directory cache unavailable, using SQLite reads\n");
    }
    bool attach(const Options& opt) {
        Stat db{}, st{};
        if (lstat(opt.db.c_str(),&db)) return false;
        auto path=opt.db+"-live";
        int flags=O_RDWR|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW;
        file.reset(open(path.c_str(),flags|O_CREAT|O_EXCL,0600));
        const bool created=file.fd>=0;
        if (file.fd<0 && errno==EEXIST) {
            file.reset(open(path.c_str(),flags));
            Header existing{};
            if (file.fd<0 || !live_api::private_file(file.fd,st)
                || pread(file.fd,&existing,sizeof existing,0)!=sizeof existing
                || (existing.magic!=live_api::Magic && existing.magic!=live_api::LegacyMagic)
                || existing.dev!=db.st_dev
                || existing.ino!=db.st_ino) return false;
        }
        if (file.fd<0 || opt.root.size()>=sizeof header.root) return false;
        header={};
        header.magic=live_api::Magic;
        header.dev=db.st_dev;
        header.ino=db.st_ino;
        header.pid=getpid();
        std::memcpy(header.root,opt.root.c_str(),opt.root.size()+1);
        // Mark a file that we created before trying for the update lock.
        // An overlapping reader can force a retry. Generation zero is invalid.
        return !created || write_at(&header,sizeof header,0);
    }
    void place(ID id,Directory& d) {
        if (id==1 || d.name.size()>=sizeof(Slot::name)) return;
        if (d.slot==SIZE_MAX) {
            auto i=live_api::hash(d.parent,d.name.data(),d.name.size()) & (table.size()-1);
            while (table[i].id>0) i=(i+1)&(table.size()-1);
            if (!table[i].id) ++occupied;
            d.slot=i;
            auto& s=table[i];
            s={};
            s.parent=d.parent;
            s.id=id;
            std::memcpy(s.name,d.name.data(),d.name.size());
        }
        auto u=d.total;
        table[d.slot].total={u.alloc,u.size,u.items};
    }
public:
    void reset() {
        file.reset();
        table.clear();
        occupied=0;
        erased.clear();
    }
    void reenable() { reset(); disabled=false; }
    void heartbeat() {
        if (file.fd>=0 && !live_api::pulse(file.fd)) disable();
    }
    void forget(Directory& d) {
        if (!table.empty() && d.slot!=SIZE_MAX) {
            table[d.slot].id=-1;
            erased.push_back(d.slot);
        }
        d.slot=SIZE_MAX;
    }
    // Byte zero's write lock is a liveness proof. Byte one serializes reads
    // and writes. Never wait behind a stalled reader. Closing the descriptor
    // immediately invalidates the fast path until a successful republish.
    void pause() {
        if (file.fd>=0 && !lock(F_WRLCK,1)) reset();
    }
    void sync(const Options& opt,std::unordered_map<ID,Directory>& dirs,
              const IdSet& dirty,ID generation) {
        if (disabled) return;
        if (file.fd<0) {
            if (!attach(opt)) { disable(); return; }
            if (!lock(F_WRLCK,1)) { reset(); return; }
        }
        size_t new_edges=0;
        for (auto id:dirty) if (dirs.at(id).slot==SIZE_MAX && id!=1) ++new_edges;
        if (table.empty() || (occupied+new_edges)*4>table.size()*3) {
            size_t capacity=16;
            while (capacity<dirs.size()*2) capacity*=2;
            table.assign(capacity,Slot{});
            occupied=0;
            for (auto& [id,d]:dirs) { d.slot=SIZE_MAX; place(id,d); }
            auto bytes=table.size()*sizeof(Slot);
            if (!write_at(table.data(),bytes,sizeof(Header)) || ftruncate(file.fd,sizeof(Header)+bytes)) {
                disable(); return;
            }
        } else {
            for (size_t slot:erased) if (!persist(slot)) { disable(); return; }
            for (ID id:dirty) {
                auto& d=dirs.at(id);
                place(id,d);
                if (d.slot!=SIZE_MAX && !persist(d.slot)) { disable(); return; }
            }
        }
        erased.clear();
        header.time=live_api::monotonic_sec();
        header.slots=table.size();
        header.generation=generation;
        auto u=dirs.at(1).total;
        header.total={u.alloc,u.size,u.items};
        if (!write_at(&header,sizeof header,0) || !live_api::pulse(file.fd) || !lock(F_WRLCK,0) || !lock(F_UNLCK,1)) disable();
    }
};
