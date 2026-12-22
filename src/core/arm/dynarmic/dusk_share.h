// SPDX-License-Identifier: GPL-3.0-or-later
// The Duskbloods Network Test stand-in Host (dusk_host.h): the store the consoles' Host modules
// share (EDEN_NX2_DUSK_SHARE).
//
// One stand-in Host module runs inside each console's emulator; together they act as ONE Host by
// locking, writing and looking at shared entries. Every such access goes through ShareStore, so
// the store can be something other than a shared Windows folder (BETA_SERVER_PLAN.md, step 1):
//  - entries: read whole, replace atomically (tmp + rename), write in place, remove, list a
//    folder, change stamp, age;
//  - queues: an append-only entry (relay/<from>-<to>.q) the writer keeps open for the match and
//    the reader looks at from an offset (only complete records are taken by the caller);
//  - locks: try to take one for up to a wait, breaking one older than a stale time;
//  - the clock every cross-console time comparison uses (NowMs).
// Entry names are the paths below the share folder with '/' between parts ("toall/<n>.msg",
// "first/<key>.lock", "pledge.state"), so the folder layout is the same as before.
//
// FolderShare is today's store, byte for byte: the same paths, the same text / binary file
// modes, tmp + rename, lock folders and their mtime stale rule. It is chosen for every value of
// EDEN_NX2_DUSK_SHARE that is a path (MakeShareStore).
//
// NetShare (net_share.h, BETA_SERVER_PLAN.md step 2b) is chosen for "net://<host>[:port][/room]":
// the store is a dusk-relay server. It is built only with DUSK_NETSHARE (CMake option, needs
// GameNetworkingSockets). A "net://" value that gives no NetShare (bad spec, or a build without
// it) gives UnreachableShare: every access fails, as with a share folder that cannot be reached;
// it never falls back to a local folder.
//
// This header has no emulator dependency, so a stand-alone test runs exactly this logic.

#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace Core::DuskHost {

// How an entry's bytes are kept: Binary as given; Text with the platform's line ends (Windows:
// "\n" is "\r\n" in the folder), as the text-mode streams always did.
enum class ShareMode { Binary, Text };

// When a replace gives up before the rename: Write = the tmp could not be written (open, write
// or close failed); Open = only when the tmp could not be opened; None = never (renamed anyway).
enum class ShareCheck { None, Open, Write };

struct ShareReplace {
    ShareMode mode{ShareMode::Binary};
    ShareCheck check{ShareCheck::Write};
    int tries{1};              // renames tried (a failed one waits retry_ms before the next)
    long long retry_ms{};      // 0 = no wait
    bool drop_tmp{};           // the tmp is removed when the rename failed
};

// The writer end of a queue, open for the match.
class ShareQueue {
public:
    virtual ~ShareQueue() = default;
    // Appends `bytes` and pushes them out; false when that failed (the queue is unusable then).
    virtual bool Append(std::string_view bytes) = 0;
};

class NetShare;

class ShareStore {
public:
    virtual ~ShareStore() = default;

    // The NetShare behind this store, or nullptr (a check without RTTI: gcc / clang builds use
    // -fno-rtti, where dynamic_cast is not allowed).
    virtual NetShare* AsNetShare() { return nullptr; }

    // ---- where it is (log text only) ----
    // The value EDEN_NX2_DUSK_SHARE named the store with.
    virtual const char* Where() const = 0;
    // How entry `name` is shown in the log (FolderShare: its full path).
    virtual std::string Describe(const std::string& name) const = 0;

    // ---- the clock: wall-clock ms every cross-console time comparison uses ----
    virtual long long NowMs() = 0;

    // ---- entries ----
    virtual bool Exists(const std::string& name) = 0;
    // The whole entry; nullopt = it cannot be opened (not there). Empty = there and empty.
    virtual std::optional<std::string> Read(const std::string& name, ShareMode mode) = 0;
    // Replaces the entry at once for every reader: writes `tmp` (an entry name too) then puts it
    // in place. True = done.
    virtual bool Replace(const std::string& name, std::string_view data, const std::string& tmp,
                         const ShareReplace& how = {}) = 0;
    // Writes the entry in place (truncates it; a reader may see it half written).
    virtual void Write(const std::string& name, std::string_view data, ShareMode mode) = 0;
    // True = it was there and is gone.
    virtual bool Remove(const std::string& name) = 0;
    // Makes the folder (and the ones above it); "" = the store itself.
    virtual void MakeFolder(const std::string& folder) = 0;
    // Names (last part only) of what is in the folder ("" = the store itself), entries and
    // folders alike, in the store's own order.
    virtual std::vector<std::string> List(const std::string& folder) = 0;
    // A stamp that changes when the entry is replaced or written; nullopt = no stamp (not
    // there). Only compared for equality.
    virtual std::optional<long long> Stamp(const std::string& name) = 0;
    // How long ago the entry was last replaced or written, on the store's own clock.
    virtual std::optional<std::chrono::nanoseconds> Age(const std::string& name) = 0;
    // The stamp value a failed look gives (not a real stamp).
    static constexpr long long NoStamp = std::numeric_limits<long long>::min();

    // ---- queues (append-only entries) ----
    // Begins the queue anew with `head` (what was there goes); nullptr = it cannot be written.
    virtual std::unique_ptr<ShareQueue> QueueBegin(const std::string& name,
                                                   std::string_view head) = 0;
    // Its size now; nullopt = not there.
    virtual std::optional<std::uint64_t> QueueSize(const std::string& name) = 0;
    // One look at the queue: its first head_len bytes go to `from`, which says where to read
    // from (nullopt = stop); then every byte from there to the end goes to `tail`. False = the
    // head could not be read (too short / not there): `tail` is empty.
    virtual bool QueueLook(
        const std::string& name, std::size_t head_len,
        const std::function<std::optional<std::uint64_t>(std::string_view head)>& from,
        std::string& tail) = 0;

    // ---- locks ----
    // Tries to take lock `name` for up to wait_ms; one held for over stale_ms is broken (its
    // holder died). True = taken (Unlock it).
    virtual bool Lock(const std::string& name, long long wait_ms, long long stale_ms) = 0;
    virtual void Unlock(const std::string& name) = 0;

    // ---- helpers ----
    static std::string Join(const std::string& folder, const std::string& leaf) {
        return folder.empty() ? leaf : folder + "/" + leaf;
    }
    static long long SystemMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    }
};

// ---- today's store: a folder (an SMB share between PCs, a plain folder on one PC) ----
class FolderShare final : public ShareStore {
public:
    static std::filesystem::path FromUtf8(std::string_view s) {
        const std::u8string u8(reinterpret_cast<const char8_t*>(s.data()), s.size());
        return std::filesystem::path{u8};
    }
    static std::string ToUtf8(const std::filesystem::path& p) {
        const std::u8string u8 = p.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }

    explicit FolderShare(std::string root_) : root_text{std::move(root_)}, root{FromUtf8(root_text)} {}

    const char* Where() const override {
        return root_text.c_str();
    }
    std::string Describe(const std::string& name) const override {
        return ToUtf8(Path(name));
    }
    long long NowMs() override {
        return SystemMs();
    }

    bool Exists(const std::string& name) override {
        std::error_code ec;
        return std::filesystem::exists(Path(name), ec);
    }
    std::optional<std::string> Read(const std::string& name, ShareMode mode) override {
        std::ifstream in{Path(name), Open(mode)};
        if (!in) {
            return std::nullopt;
        }
        std::stringstream text;
        text << in.rdbuf();
        return text.str();
    }
    bool Replace(const std::string& name, std::string_view data, const std::string& tmp,
                 const ShareReplace& how = {}) override {
        namespace fs = std::filesystem;
        const fs::path tmp_path = Path(tmp);
        {
            std::ofstream out{tmp_path, std::ios::trunc | Open(how.mode)};
            if (how.check == ShareCheck::Open && !out) {
                return false;
            }
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
            out.close();
            if (how.check == ShareCheck::Write && out.fail()) {
                return false;
            }
        }
        const fs::path path = Path(name);
        std::error_code ec;
        for (int attempt = 0; attempt < how.tries; ++attempt) {
            ec.clear();
            fs::rename(tmp_path, path, ec);
            if (!ec) {
                break;
            }
            if (how.retry_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(how.retry_ms));
            }
        }
        if (ec && how.drop_tmp) {
            std::error_code ec2;
            fs::remove(tmp_path, ec2);
        }
        return !ec;
    }
    void Write(const std::string& name, std::string_view data, ShareMode mode) override {
        std::ofstream out{Path(name), std::ios::trunc | Open(mode)};
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    bool Remove(const std::string& name) override {
        std::error_code ec;
        return std::filesystem::remove(Path(name), ec);
    }
    void MakeFolder(const std::string& folder) override {
        std::error_code ec;
        std::filesystem::create_directories(Path(folder), ec);
    }
    std::vector<std::string> List(const std::string& folder) override {
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator{Path(folder), ec}) {
            names.push_back(ToUtf8(entry.path().filename()));
        }
        return names;
    }
    std::optional<long long> Stamp(const std::string& name) override {
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(Path(name), ec);
        if (ec) {
            return std::nullopt;
        }
        return static_cast<long long>(stamp.time_since_epoch().count());
    }
    std::optional<std::chrono::nanoseconds> Age(const std::string& name) override {
        std::error_code ec;
        const auto stamp = std::filesystem::last_write_time(Path(name), ec);
        if (ec) {
            return std::nullopt;
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::filesystem::file_time_type::clock::now() - stamp);
    }

    std::unique_ptr<ShareQueue> QueueBegin(const std::string& name,
                                           std::string_view head) override {
        std::ofstream out{Path(name), std::ios::binary | std::ios::trunc};
        out.write(head.data(), static_cast<std::streamsize>(head.size()));
        out.flush();
        if (!out) {
            return nullptr;
        }
        return std::make_unique<FileQueue>(std::move(out));
    }
    std::optional<std::uint64_t> QueueSize(const std::string& name) override {
        std::error_code ec;
        const std::uint64_t length = std::filesystem::file_size(Path(name), ec);
        if (ec) {
            return std::nullopt;
        }
        return length;
    }
    bool QueueLook(const std::string& name, std::size_t head_len,
                   const std::function<std::optional<std::uint64_t>(std::string_view head)>& from,
                   std::string& tail) override {
        tail.clear();
        std::ifstream in{Path(name), std::ios::binary};
        std::string head(head_len, '\0');
        if (!in.read(head.data(), static_cast<std::streamsize>(head_len))) {
            return false;
        }
        const std::optional<std::uint64_t> offset = from(head);
        if (!offset) {
            return true;
        }
        in.seekg(static_cast<std::streamoff>(*offset));
        std::stringstream rest;
        if (in) {
            rest << in.rdbuf();
        }
        tail = rest.str();
        return true;
    }

    // A lock is a folder (creating it = taking it); one whose mtime is older than stale_ms was
    // left by a console that died while holding it.
    bool Lock(const std::string& name, long long wait_ms, long long stale_ms) override {
        namespace fs = std::filesystem;
        const fs::path dir = Path(name);
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::milliseconds{wait_ms};
        while (true) {
            std::error_code ec;
            if (fs::create_directory(dir, ec) && !ec) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= give_up) {
                return false;
            }
            const auto stamp = fs::last_write_time(dir, ec);
            if (!ec &&
                fs::file_time_type::clock::now() - stamp > std::chrono::milliseconds{stale_ms}) {
                fs::remove(dir, ec);
                continue;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
    void Unlock(const std::string& name) override {
        std::error_code ec;
        std::filesystem::remove(Path(name), ec);
    }

    // The full path of entry `name` (each '/' part appended in turn, as the callers did).
    std::filesystem::path Path(const std::string& name) const {
        std::filesystem::path p = root;
        std::size_t at = 0;
        while (at < name.size()) {
            std::size_t end = name.find('/', at);
            if (end == std::string::npos) {
                end = name.size();
            }
            if (end > at) {
                p /= FromUtf8(std::string_view{name}.substr(at, end - at));
            }
            at = end + 1;
        }
        return p;
    }

private:
    class FileQueue final : public ShareQueue {
    public:
        explicit FileQueue(std::ofstream out_) : out{std::move(out_)} {}
        bool Append(std::string_view bytes) override {
            out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
            out.flush();
            return static_cast<bool>(out);
        }

    private:
        std::ofstream out;
    };

    static std::ios::openmode Open(ShareMode mode) {
        return mode == ShareMode::Binary ? std::ios::binary : std::ios::openmode{};
    }

    std::string root_text;
    std::filesystem::path root;
};

// ---- a "net://" store that could not be made: every access fails ----
// As a share folder that cannot be reached: nothing is there, nothing can be written, no lock
// is taken. The clock is this PC's. Where() is the spec, so the Host's logs name it.
class UnreachableShare final : public ShareStore {
public:
    explicit UnreachableShare(std::string spec_) : spec{std::move(spec_)} {}

    const char* Where() const override {
        return spec.c_str();
    }
    std::string Describe(const std::string& name) const override {
        return spec + "/" + name;
    }
    long long NowMs() override {
        return SystemMs();
    }
    bool Exists(const std::string&) override {
        return false;
    }
    std::optional<std::string> Read(const std::string&, ShareMode) override {
        return std::nullopt;
    }
    bool Replace(const std::string&, std::string_view, const std::string&,
                 const ShareReplace&) override {
        return false;
    }
    void Write(const std::string&, std::string_view, ShareMode) override {}
    bool Remove(const std::string&) override {
        return false;
    }
    void MakeFolder(const std::string&) override {}
    std::vector<std::string> List(const std::string&) override {
        return {};
    }
    std::optional<long long> Stamp(const std::string&) override {
        return std::nullopt;
    }
    std::optional<std::chrono::nanoseconds> Age(const std::string&) override {
        return std::nullopt;
    }
    std::unique_ptr<ShareQueue> QueueBegin(const std::string&, std::string_view) override {
        return nullptr;
    }
    std::optional<std::uint64_t> QueueSize(const std::string&) override {
        return std::nullopt;
    }
    bool QueueLook(const std::string&, std::size_t,
                   const std::function<std::optional<std::uint64_t>(std::string_view head)>&,
                   std::string& tail) override {
        tail.clear();
        return false;
    }
    bool Lock(const std::string&, long long, long long) override {
        return false;
    }
    void Unlock(const std::string&) override {}

private:
    std::string spec;
};

// ---- log lines of the store itself ----
// The Host points these at its log (dusk_host.cpp); unset, the lines go to stderr.
// ShareLogHook: MakeShareStore's own lines. ShareNetLogHook: NetShare's (link, sync, refusals).
using ShareLogFn = std::function<void(const std::string&)>;
inline ShareLogFn& ShareLogHook() {
    static ShareLogFn fn;
    return fn;
}
inline ShareLogFn& ShareNetLogHook() {
    static ShareLogFn fn;
    return fn;
}
inline void ShareLogLine(const std::string& line) {
    if (const ShareLogFn& fn = ShareLogHook()) {
        fn(line);
    } else {
        std::fprintf(stderr, "[DuskShare] %s\n", line.c_str());
    }
}

#ifdef DUSK_NETSHARE
// net_share.cpp (built with the CMake option DUSK_NETSHARE): the store for "net://...";
// nullptr (logged) for a bad spec. SetNetShareLog: where its log lines go.
std::unique_ptr<ShareStore> MakeNetShare(const char* spec);
void SetNetShareLog(std::function<void(const std::string&)> fn);
#endif

// The store EDEN_NX2_DUSK_SHARE names; nullptr without one (each console on its own).
//  - "net://<host>[:port][/room]": NetShare (a dusk-relay server); when that cannot be made (bad
//    spec, or this build has no NetShare): UnreachableShare (logged), never a local folder.
//  - anything else: a folder path, FolderShare, exactly as before.
inline std::unique_ptr<ShareStore> MakeShareStore(const char* spec) {
    if (spec == nullptr || spec[0] == '\0') {
        return nullptr;
    }
    if (std::strncmp(spec, "net://", 6) == 0) {
#ifdef DUSK_NETSHARE
        if (const ShareLogFn& net_log = ShareNetLogHook()) {
            SetNetShareLog(net_log);
        }
        if (std::unique_ptr<ShareStore> net = MakeNetShare(spec)) {
            return net;
        }
        ShareLogLine(std::string{"EDEN_NX2_DUSK_SHARE="} + spec +
                     ": no NetShare could be made from it (see the line above); EVERY SHARE "
                     "ACCESS FAILS (no local folder is used)");
#else
        ShareLogLine(std::string{"EDEN_NX2_DUSK_SHARE="} + spec +
                     ": this emulator is not built with NetShare (CMake option DUSK_NETSHARE); "
                     "EVERY SHARE ACCESS FAILS (no local folder is used)");
#endif
        return std::make_unique<UnreachableShare>(spec);
    }
    return std::make_unique<FolderShare>(spec);
}

// The stand-alone server (src/dusk_server) runs several matches in one process: while a
// ShareScope lives on a thread, the store of that match is THE store there. The emulator
// never makes one (Current() is always nullptr there: everything as before).
class ShareScope {
public:
    explicit ShareScope(ShareStore* store) : before{Slot()} {
        Slot() = store;
    }
    ~ShareScope() {
        Slot() = before;
    }
    ShareScope(const ShareScope&) = delete;
    ShareScope& operator=(const ShareScope&) = delete;
    static ShareStore* Current() {
        return Slot();
    }

private:
    static ShareStore*& Slot() {
        thread_local ShareStore* slot = nullptr;
        return slot;
    }
    ShareStore* before;
};

// The one store of this emulator (made from EDEN_NX2_DUSK_SHARE at the first use).
inline ShareStore* TheShare() {
    if (ShareStore* const scoped = ShareScope::Current()) {
        return scoped;
    }
    static const std::unique_ptr<ShareStore> store = MakeShareStore(std::getenv("EDEN_NX2_DUSK_SHARE"));
    return store.get();
}

// The clock every cross-console time comparison uses: the store's; without a store, this PC's
// wall clock.
inline long long ShareNowMs() {
    if (ShareStore* const store = TheShare()) {
        return store->NowMs();
    }
    return ShareStore::SystemMs();
}

} // namespace Core::DuskHost
