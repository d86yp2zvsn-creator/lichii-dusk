// A room's entries (the tree the server keeps authoritative and the client mirrors). The same
// apply rules run on both ends, so a client can answer "would this write succeed" from its
// mirror without a round trip, and a push applies exactly as it did on the server.
//
// Rules follow FolderShare: an entry needs its folder to exist; an entry cannot be written where
// a folder is; Remove takes an entry or an empty folder; MakeFolder makes the folders above too.
#pragma once

#include "dusk_wire.h"

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace DuskWire {

// Hard client-side ceilings: even a compromised server cannot raise room limits above these.
constexpr std::uint32_t kHardMaxEntry = 4u << 20;
constexpr std::uint32_t kHardMaxQueue = 64u << 20;
constexpr std::uint32_t kHardMaxNodes = 20000;
constexpr std::uint64_t kHardMaxRoomBytes = 256ull << 20;

struct Limits {
    std::uint32_t max_entry = 1u << 20;        // Set / BeginQueue data (state files: items 154 KB)
    std::uint32_t max_queue = 64u << 20;       // a queue grown by appends (relay .q over a match)
    std::uint32_t max_nodes = 20000;           // entries + folders per room
    std::uint64_t max_room_bytes = 256ull << 20;

    void ClampToClientCeiling() {
        max_entry = std::min(max_entry, kHardMaxEntry);
        max_queue = std::min(max_queue, kHardMaxQueue);
        max_nodes = std::min(max_nodes, kHardMaxNodes);
        max_room_bytes = std::min(max_room_bytes, kHardMaxRoomBytes);
    }
};

struct Node {
    bool folder = false;
    std::string data;
    std::uint64_t version = 0; // stamp: the server's room version of the last change
    std::uint64_t gen = 0;     // version of the last whole write (Set / BeginQueue); appends keep it
    std::int64_t ms = 0;       // server-clock ms of the last change (Age)
};

class Tree {
public:
    std::map<std::string, Node> nodes;
    std::uint64_t bytes = 0;

    const Node* Find(const std::string& name) const {
        const auto it = nodes.find(name);
        return it == nodes.end() ? nullptr : &it->second;
    }
    bool IsFolder(std::string_view name) const {
        if (name.empty()) return true;
        const auto it = nodes.find(std::string{name});
        return it != nodes.end() && it->second.folder;
    }
    bool HasChildren(const std::string& name) const {
        const std::string prefix = name + "/";
        const auto it = nodes.lower_bound(prefix);
        return it != nodes.end() && it->first.compare(0, prefix.size(), prefix) == 0;
    }
    // Last parts of what is directly in `folder`, in name order. Not a folder = nothing.
    std::vector<std::string> List(const std::string& folder) const {
        std::vector<std::string> out;
        if (!IsFolder(folder)) return out;
        const std::string prefix = folder.empty() ? std::string{} : folder + "/";
        for (auto it = nodes.lower_bound(prefix); it != nodes.end(); ++it) {
            if (it->first.compare(0, prefix.size(), prefix) != 0) break;
            const std::string_view rest = std::string_view{it->first}.substr(prefix.size());
            if (rest.find('/') == std::string_view::npos) out.emplace_back(rest);
        }
        return out;
    }

    // Applies one op (name already normalized). `changed` = something was changed.
    Code Apply(OpKind kind, const std::string& name, std::string_view data, std::uint64_t version,
               std::int64_t ms, const Limits& lim, bool* changed = nullptr) {
        if (changed) *changed = false;
        {
            std::string norm;
            if (!NormalizeName(name, norm, kind == OpKind::MakeFolder) || norm != name) {
                return Code::BadName;
            }
        }
        switch (kind) {
        case OpKind::Set:
        case OpKind::BeginQueue: {
            if (name.empty()) return Code::BadName;
            if (!IsFolder(ParentOf(name))) return Code::NoFolder;
            if (data.size() > lim.max_entry) return Code::TooBig;
            auto it = nodes.find(name);
            if (it != nodes.end() && it->second.folder) return Code::IsFolder;
            const std::uint64_t old = it == nodes.end() ? 0 : it->second.data.size();
            if (it == nodes.end() && nodes.size() >= lim.max_nodes) return Code::RoomFull;
            if (data.size() > lim.max_room_bytes || (bytes - old) > lim.max_room_bytes - data.size()) {
                return Code::RoomFull;
            }
            if (it == nodes.end()) it = nodes.emplace(name, Node{}).first;
            it->second.data.assign(data.data(), data.size());
            bytes = bytes - old + data.size();
            it->second.version = version;
            it->second.gen = version;
            it->second.ms = ms;
            if (changed) *changed = true;
            return Code::Ok;
        }
        case OpKind::Append: {
            auto it = nodes.find(name);
            if (it == nodes.end()) return Code::NotFound;
            if (it->second.folder) return Code::IsFolder;
            if (data.size() > lim.max_queue || it->second.data.size() > lim.max_queue - data.size()) {
                return Code::TooBig;
            }
            if (data.size() > lim.max_room_bytes || bytes > lim.max_room_bytes - data.size()) {
                return Code::RoomFull;
            }
            it->second.data.append(data.data(), data.size());
            bytes += data.size();
            it->second.version = version;
            it->second.ms = ms;
            if (changed) *changed = true;
            return Code::Ok;
        }
        case OpKind::Remove: {
            auto it = nodes.find(name);
            if (it == nodes.end()) return Code::NotFound;
            if (it->second.folder && HasChildren(name)) return Code::NotEmpty;
            bytes -= it->second.data.size();
            nodes.erase(it);
            if (changed) *changed = true;
            return Code::Ok;
        }
        case OpKind::MakeFolder: {
            std::size_t at = 0;
            while (at < name.size()) {
                std::size_t end = name.find('/', at);
                if (end == std::string::npos) end = name.size();
                const std::string part = name.substr(0, end);
                auto it = nodes.find(part);
                if (it == nodes.end()) {
                    if (nodes.size() >= lim.max_nodes) return Code::RoomFull;
                    Node n;
                    n.folder = true;
                    n.version = n.gen = version;
                    n.ms = ms;
                    nodes.emplace(part, std::move(n));
                    if (changed) *changed = true;
                } else if (!it->second.folder) {
                    return Code::FileInWay;
                }
                at = end + 1;
            }
            return Code::Ok;
        }
        }
        return Code::BadOp;
    }

    // Pre-allocation check for snapshot load (validates path, depth, node count, and byte ceilings).
    bool CanPut(std::string_view raw_name, std::size_t data_size, bool folder, const Limits& lim,
                std::string* norm_out = nullptr) const {
        std::string norm;
        if (!NormalizeName(raw_name, norm, false)) return false;
        if (folder && data_size != 0) return false;
        const std::size_t max_node = std::max<std::size_t>(lim.max_entry, lim.max_queue);
        if (data_size > max_node) return false;
        const auto it = nodes.find(norm);
        const std::uint64_t old = it == nodes.end() ? 0 : it->second.data.size();
        if (it == nodes.end() && nodes.size() >= lim.max_nodes) return false;
        if (data_size > lim.max_room_bytes || (bytes - old) > lim.max_room_bytes - data_size) return false;
        if (norm_out) *norm_out = std::move(norm);
        return true;
    }

    // Puts a whole node in place (snapshot load), enforcing client-side limits.
    bool Put(const std::string& name, Node n, const Limits& lim) {
        std::string norm;
        if (!CanPut(name, n.data.size(), n.folder, lim, &norm)) return false;
        auto it = nodes.find(norm);
        if (it != nodes.end()) bytes -= it->second.data.size();
        bytes += n.data.size();
        nodes[std::move(norm)] = std::move(n);
        return true;
    }
};

} // namespace DuskWire
