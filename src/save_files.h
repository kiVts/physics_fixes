#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

// [serialize] fast_saves=0: the game writes its saves itself, all of it: every file is written, copied and deleted by the game where and when it does
// that without us. 1: everything that makes saves quicker (here, in save_addons.cpp and in serialize.cpp) is on, unless its own setting says otherwise.
// It is what those settings are when they aren't in the settings file. Vehicles still being loaded are left out of a save either way (save_arriving.h).
inline int fast_saves(const wchar_t* ini) { return GetPrivateProfileIntW(L"serialize", L"fast_saves", 0, ini) != 0; }

void save_files_begin(uint64_t game); // game thread, right before the game's save
void save_files_end(uint64_t game);   // and right after it
bool save_files_spawn(bool on); // game thread: inside a vehicle's spawn (or not); returns what it was
bool save_files_packs();        // the game's "pack and write" is hooked: spawn_text() is called before a vehicle is packed

// The bytes of a spawned vehicle's packed copy, which the game is about to read back (path as the game has it): true and once.
bool new_file(const char* path, size_t n, std::vector<uint8_t>& bytes);
void new_files_off(); // one of them wasn't what the file says
void new_files_reader(); // new_file() is asked when the game reads a file (serialize.cpp): without it nothing is kept

namespace save_files {

struct Str { // the game's string and byte buffer: data, bytes used, bytes there
    const uint8_t* ptr;
    uint32_t size, cap;
};
static_assert(sizeof(Str) == 16);
constexpr size_t kMutexOwner = 0x48, kMutexCount = 0x4c, kCondition = 0x50, kServed = 0x98, kNext = 0x9c, kFilesSize = 0xa0;

struct Queue { // the game's own lock functions, as its file writer calls them
    int(__cdecl* lock)(void*) = nullptr;
    int(__cdecl* unlock)(void*) = nullptr;
    int(__cdecl* wait)(void* condition, void* mutex) = nullptr;
    int(__cdecl* wake)(void* condition) = nullptr;
    explicit operator bool() const { return lock && unlock && wait && wake; }
};

template <size_t N> const uint8_t* find_one(const uint8_t* from, const uint8_t* end, const uint16_t (&pat)[N])
{
    const uint8_t* at = nullptr;
    for (const uint8_t* p = from; p + N <= end; p++) {
        size_t i = 0;
        while (i < N && (pat[i] > 0xff || p[i] == pat[i])) i++;
        if (i < N) continue;
        if (at) return nullptr; // twice: not clear which
        at = p;
    }
    return at;
}
inline const uint8_t* call_target(const uint8_t* e8)
{
    int32_t rel;
    memcpy(&rel, e8 + 1, 4);
    return e8 + 5 + rel;
}

// The lock functions, read from the file writer's own code: the way in (number taken, wait for it) and the way out.
inline Queue read_queue(const uint8_t* fn, const uint8_t* end)
{
    constexpr uint16_t W = 0x100;
    static const uint16_t in[] = {0xE8, W, W, W, W, 0x85, 0xC0, 0x0F, 0x85, W, W, W, W, 0xC6, 0x45, W, 0x01, 0x8B, 0x9F, 0x9C, 0, 0, 0, 0x8D, 0x43,
                                  0x01, 0x89, 0x87, 0x9C, 0, 0, 0, 0x3B, 0x9F, 0x98, 0, 0, 0, 0x74};
    static const uint16_t waiting[] = {0x48, 0x8B, 0xD7, 0x48, 0x8D, 0x4F, 0x50, 0xE8, W, W, W, W, 0x3B, 0x9F, 0x98, 0, 0, 0, 0x75, W,
                                       0x48, 0x8B, 0xCF, 0xE8};
    static const uint16_t out[] = {0x48, 0x8B, 0xCF, 0xE8, W, W, W, W, 0x85, 0xC0, 0x75, W, 0xC6, 0x45, W, 0x01, 0xFF, 0x87, 0x98, 0, 0, 0,
                                   0x48, 0x8D, 0x4F, 0x50, 0xE8, W, W, W, W, 0x90, 0x48, 0x8B, 0xCF, 0xE8};
    const uint8_t *a = find_one(fn, end, in), *b = find_one(fn, end, waiting), *c = find_one(fn, end, out);
    if (!a || !b || !c || b < a || b > a + 0x60 || c < b || c + 40 > end) return {};
    const uint8_t *lock = call_target(a), *wait = call_target(b + 7), *unlock = call_target(b + 23), *wake = call_target(c + 26);
    if (call_target(c + 3) != lock || call_target(c + 35) != unlock) return {};
    Queue q;
    q.lock = reinterpret_cast<int(__cdecl*)(void*)>(reinterpret_cast<uintptr_t>(lock));
    q.unlock = reinterpret_cast<int(__cdecl*)(void*)>(reinterpret_cast<uintptr_t>(unlock));
    q.wait = reinterpret_cast<int(__cdecl*)(void*, void*)>(reinterpret_cast<uintptr_t>(wait));
    q.wake = reinterpret_cast<int(__cdecl*)(void*)>(reinterpret_cast<uintptr_t>(wake));
    return q;
}

inline bool known_mutex(const uint8_t* unlock)
{
    static const uint8_t code[] = {0x48, 0x83, 0xEC, 0x28, 0x83, 0x69, 0x4C, 0x01, 0x75, 0x15, 0x83, 0x49, 0x48, 0xFF, 0x48,
                                   0x83, 0xC1, 0x08, 0x48, 0x8B, 0x01, 0x48, 0x8B, 0x40, 0x18, 0xFF, 0x15};
    return memcmp(unlock, code, sizeof code) == 0;
}

// Same kind and same code pointers as the real one; free, nobody waiting, no numbers given out.
inline void make_stand_in(uint8_t* out, const uint8_t* files)
{
    memset(out, 0, kFilesSize);
    memcpy(out, files, 0x10); // kind, and the lock object's functions
    memset(out + kMutexOwner, 0xff, 4);
    memcpy(out + kCondition, files + kCondition, 8);
}

inline uint32_t& number(void* files, size_t at) { return *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(files) + at); }

inline uint32_t take_number(const Queue& q, void* files)
{
    q.lock(files);
    const uint32_t n = number(files, kNext)++;
    q.unlock(files);
    return n;
}
inline void wait_for(const Queue& q, void* files, uint32_t n)
{
    q.lock(files);
    while (*const_cast<volatile uint32_t*>(&number(files, kServed)) != n) q.wait(static_cast<uint8_t*>(files) + kCondition, files);
    q.unlock(files);
}
inline void done_with(const Queue& q, void* files)
{
    q.lock(files);
    number(files, kServed)++;
    q.wake(static_cast<uint8_t*>(files) + kCondition);
    q.unlock(files);
}

struct Write {
    void* files;
    uint32_t number;
    std::string path;
    std::vector<uint8_t> bytes;
    bool pack = false; // through the game's "pack and write"
    bool gone = false; // the file is deleted instead
    uint64_t kept = 0; // its number in NewFiles
};

// Packed files between the moment a spawn left them to the writer thread and the moment the game reads them back. The writer's thread gives the
// bytes, or says there will be none; the reader waits for one of the two (the game's own read would wait for the file in its turn). Whoever
// writes a path again gets a new number: bytes of an older one are not taken.
class NewFiles {
public:
    static constexpr uint64_t kOld = 5000;                // ms: what nobody read by then isn't waited for any more
    static constexpr size_t kMost = size_t(64) << 20;     // all bytes kept
    uint64_t expect(const std::string& path, uint64_t now)
    {
        AcquireSRWLockExclusive(&lock_);
        uint64_t number = 0;
        try {
            for (auto it = files_.begin(); it != files_.end();) it = now - it->second.since > kOld ? drop(it) : std::next(it);
            File& f = files_[path];
            bytes_ -= f.bytes.size();
            f = File{++numbers_, now, false, {}};
            number = numbers_;
        } catch (...) {
        }
        count_.store(files_.size());
        ReleaseSRWLockExclusive(&lock_);
        return number;
    }
    void give(const std::string& path, uint64_t number, const uint8_t* p, size_t n)
    {
        AcquireSRWLockExclusive(&lock_);
        if (const auto it = files_.find(path); it != files_.end() && it->second.number == number && !it->second.there) {
            try {
                if (!p || !n || bytes_ + n > kMost) drop(it);
                else {
                    it->second.bytes.assign(p, p + n);
                    it->second.there = true;
                    bytes_ += n;
                }
            } catch (...) {
                drop(it);
            }
        }
        count_.store(files_.size());
        ReleaseSRWLockExclusive(&lock_);
        WakeAllConditionVariable(&come_);
    }
    void old_ones(uint64_t now) // what nobody read in time goes
    {
        AcquireSRWLockExclusive(&lock_);
        for (auto it = files_.begin(); it != files_.end();) it = now > it->second.since + kOld ? drop(it) : std::next(it);
        count_.store(files_.size());
        ReleaseSRWLockExclusive(&lock_);
        WakeAllConditionVariable(&come_);
    }
    void none(const std::string& path, uint64_t number) // the writer is through with it
    {
        AcquireSRWLockExclusive(&lock_);
        if (const auto it = files_.find(path); it != files_.end() && it->second.number == number && !it->second.there) drop(it);
        count_.store(files_.size());
        ReleaseSRWLockExclusive(&lock_);
        WakeAllConditionVariable(&come_);
    }
    void forget(const std::string& path)
    {
        AcquireSRWLockExclusive(&lock_);
        if (const auto it = files_.find(path); it != files_.end()) drop(it);
        count_.store(files_.size());
        ReleaseSRWLockExclusive(&lock_);
        WakeAllConditionVariable(&come_);
    }
    void clear()
    {
        AcquireSRWLockExclusive(&lock_);
        files_.clear();
        bytes_ = 0;
        count_.store(0);
        ReleaseSRWLockExclusive(&lock_);
        WakeAllConditionVariable(&come_);
    }
    bool take(const std::string& path, uint64_t now, std::vector<uint8_t>& bytes)
    {
        bool got = false;
        AcquireSRWLockExclusive(&lock_);
        for (;;) {
            const auto it = files_.find(path);
            if (it == files_.end()) break;
            if (now - it->second.since > kOld) {
                drop(it);
                break;
            }
            if (it->second.there) {
                bytes_ -= it->second.bytes.size();
                bytes = std::move(it->second.bytes);
                files_.erase(it);
                got = true;
                break;
            }
            if (!SleepConditionVariableSRW(&come_, &lock_, 2000, 0)) break; // the game's own read then waits for the file
        }
        count_.store(files_.size());
        ReleaseSRWLockExclusive(&lock_);
        handed_ += got;
        return got;
    }
    bool empty() const { return count_.load(std::memory_order_acquire) == 0; }
    uint32_t handed_out() const { return handed_.load(); }

private:
    struct File {
        uint64_t number = 0, since = 0;
        bool there = false;
        std::vector<uint8_t> bytes;
    };
    using Files = std::unordered_map<std::string, File>;
    Files::iterator drop(Files::iterator it)
    {
        bytes_ -= it->second.bytes.size();
        return files_.erase(it);
    }
    SRWLOCK lock_ = SRWLOCK_INIT;
    CONDITION_VARIABLE come_ = CONDITION_VARIABLE_INIT;
    Files files_;
    size_t bytes_ = 0;
    uint64_t numbers_ = 0;
    std::atomic<size_t> count_{0};
    std::atomic<uint32_t> handed_{0};
};

// A file the game deletes for a vehicle or a group of vehicles that leaves the world, in the working folder (working, or working_server
// on a dedicated server), and only that kind.
inline bool leaves_the_world(const std::string& path)
{
    size_t at = 0;
    for (const char* top : {"working/", "working_server/"})
        if (path.compare(0, strlen(top), top) == 0) at = strlen(top);
    if (!at || path.find("..") != std::string::npos) return false;
    for (const char* folder : {"vehicles/", "vehicle_groups/"})
        if (path.compare(at, strlen(folder), folder) == 0) return path.size() > at + strlen(folder) && path.find('/', at + strlen(folder)) == std::string::npos;
    return false;
}

// The files of vehicles that left the world while a save is still being copied. The save's list names these vehicles, so their files stay until
// the copy is made. They are deleted earlier when the same number is about to be written again, or the working folder is about to become another.
// Only a vehicle that is gone for good (the game deletes its own file, packed or not, and then its state). The state alone is that of one that stays
// in the world and starts anew (put back to where it was spawned, or never loaded since): the game reads any state it finds when the vehicle comes
// near again, so that one goes at once.
class Held {
public:
    struct File {
        void* files;
        std::string path;
        DWORD by = GetCurrentThreadId(); // the thread that wanted it deleted
    };
    static constexpr uint64_t kMost = 120000; // ms: a copy that never comes (a very large world on a slow disk takes its time)
    void begin(uint64_t now) // a save's copy is coming
    {
        AcquireSRWLockExclusive(&lock_);
        until_ = now + kMost;
        ReleaseSRWLockExclusive(&lock_);
    }
    bool keep(void* files, const std::string& path, uint64_t now) // false: no copy is coming, it is deleted in its turn
    {
        AcquireSRWLockExclusive(&lock_);
        bool kept = until_ && now <= until_;
        if (kept) {
            try {
                if (const std::string number = state_of(path); !number.empty())
                    kept = std::any_of(list_.rbegin(), list_.rend(), [&](const File& f) { return f.path.compare(0, number.size(), number) == 0; });
            } catch (...) {
                kept = false;
            }
        }
        if (kept) {
            try {
                list_.push_back({files, path});
            } catch (...) {
                kept = false;
            }
        }
        count_.store(list_.size());
        ReleaseSRWLockExclusive(&lock_);
        return kept;
    }
    std::vector<File> all(bool copied) // to be deleted now, in the order they came. copied: nothing is held from here on
    {
        std::vector<File> r;
        AcquireSRWLockExclusive(&lock_);
        r.swap(list_);
        if (copied) until_ = 0;
        count_.store(0);
        ReleaseSRWLockExclusive(&lock_);
        return r;
    }
    std::vector<File> of(const std::string& path) // those of the same vehicle or group
    {
        std::vector<File> r;
        const std::string number = number_of(path);
        if (number.empty()) return r;
        AcquireSRWLockExclusive(&lock_);
        try {
            for (const File& f : list_)
                if (number_of(f.path) == number) r.push_back(f);
            if (!r.empty()) std::erase_if(list_, [&](const File& f) { return number_of(f.path) == number; });
        } catch (...) { // no memory: they stay held
            r.clear();
        }
        count_.store(list_.size());
        ReleaseSRWLockExclusive(&lock_);
        return r;
    }
    // This one file, packed or not, is written again by the thread that wanted it deleted. (The save thread writes a destroyed vehicle's from its own,
    // older list: that is for the copy, and the file goes after it as it would have.)
    std::vector<File> same(const std::string& path)
    {
        std::vector<File> r;
        AcquireSRWLockExclusive(&lock_);
        try {
            const std::string packed = path + ".bin";
            const auto is = [&, by = GetCurrentThreadId()](const File& f) { return f.by == by && (f.path == path || f.path == packed); };
            for (const File& f : list_)
                if (is(f)) r.push_back(f);
            if (!r.empty()) std::erase_if(list_, is);
        } catch (...) { // no memory: they stay held
            r.clear();
        }
        count_.store(list_.size());
        ReleaseSRWLockExclusive(&lock_);
        return r;
    }
    bool empty() const { return count_.load(std::memory_order_acquire) == 0; }
    // "working/vehicles/78_state.xml.bin" -> "working/vehicles/78"
    static std::string number_of(const std::string& path)
    {
        const size_t name = path.rfind('/') + 1; // (0: no folder)
        size_t end = name;
        while (end < path.size() && path[end] >= '0' && path[end] <= '9') end++;
        return end == name ? std::string() : path.substr(0, end);
    }
    // "working/vehicles/78_state.xml" -> "working/vehicles/78.", what the vehicle's own file begins with; empty: not a state
    static std::string state_of(const std::string& path)
    {
        const std::string number = number_of(path);
        return !number.empty() && path.compare(number.size(), 7, "_state.") == 0 ? number + "." : std::string();
    }

private:
    SRWLOCK lock_ = SRWLOCK_INIT;
    std::vector<File> list_;
    uint64_t until_ = 0; // 0: no save is being copied
    std::atomic<size_t> count_{0};
};

// What the code after a finished save uses: where the save job, the wish for a second copy (an addon's server.save) and that
// copy's name are kept, and the place it copies from.
struct AfterSave {
    uint32_t job = 0, wish = 0, name = 0; // in the game object; in the world; in the world (Str)
    const uint8_t* copied = nullptr;      // the copy call's return address
    explicit operator bool() const { return job && wish && name && copied; }
};

// One call of the folder copy: is it the one after a finished save? `lo`: nothing before it is read.
inline AfterSave after_save_at(const uint8_t* site, const uint8_t* lo)
{
    if (site - lo < 0x1000) return {};
    constexpr uint16_t W = 0x100;
    static const uint16_t wish[] = {0x80, 0xB8, W, W, W, W, 0x00, 0x0F, 0x84, W, W, W, W, 0xC6, 0x80, W, W, W, W, 0x00};
    static const uint16_t name[] = {0x83, 0xB8, W, W, W, W, 0x00, 0x0F, 0x84};
    static const uint16_t text[] = {0x48, 0x8B, 0x93, W, W, W, W};
    static const uint16_t job[] = {0x49, 0x8B, 0x84, 0x24, W, W, W, W};
    auto at = [](const uint8_t* p) {
        uint32_t v;
        memcpy(&v, p, 4);
        return v;
    };
    // the last "wish" before the call; the one size test of a string and the use of its text between the two
    const uint8_t* w = nullptr;
    for (const uint8_t* p = site - 0x600; p < site; p++)
        if (const uint8_t* m = find_one(p, p + std::size(wish), wish); m && at(m + 2) == at(m + 15)) w = m;
    if (!w) return {};
    const uint8_t *n = find_one(w, site, name), *t = find_one(w, site, text);
    if (!n || !t || at(n + 2) != at(t + 3) + 8) return {};
    const uint8_t* j = nullptr;
    for (const uint8_t* p = site - 0x1000; p < w; p++) {
        const uint8_t* m = find_one(p, p + std::size(job), job);
        if (!m) continue;
        for (const uint8_t* k = m + 8; k < m + 24; k++)
            if (k[0] == 0x80 && k[1] == 0xB8 && at(k + 2) == 0x168 && k[6] == 0) {
                if (j && at(j + 4) != at(m + 4)) return {};
                j = m;
            }
    }
    if (!j) return {};
    AfterSave r;
    r.job = at(j + 4);
    r.wish = at(w + 2);
    r.name = at(t + 3);
    r.copied = site + 5;
    if (r.job > 0x10000 || r.wish > 0x400000 || r.name > 0x400000) return {};
    return r;
}

inline AfterSave read_after_save(const uint8_t* lo, const uint8_t* hi, const uint8_t* copy_folder, const void** task)
{
    static const uint8_t stored[] = {0x41, 0x88, 0x86, 0x68, 0x01, 0x00, 0x00};
    AfterSave found;
    int sites = 0, tasks = 0;
    *task = nullptr;
    for (const uint8_t* p = lo; p + 5 + sizeof stored <= hi; p++) {
        if (*p != 0xE8 || call_target(p) != copy_folder) continue;
        if (memcmp(p + 5, stored, sizeof stored) == 0) *task = p + 5, tasks++;
        else if (const AfterSave a = after_save_at(p, lo)) found = a, sites++;
    }
    if (sites == 1 && tasks == 1) return found;
    *task = nullptr;
    return {};
}

} // namespace save_files

const save_files::Str* spawn_text(const save_files::Str* text); // serialize.cpp
