// Graph persistence: JSON v3 ("mask.graph"), crash-safe binary banks, file import/export with
// the untrusted-command gate. Legacy rule-profile migration lives in graph_store_legacy.cpp and
// the self-test in graph_store_selftest.cpp.
//
// Binary bank layout (all integers little-endian):
//   offset 0  : 4 bytes  magic "MGB3"
//   offset 4  : uint32   container version (kBankBinaryVersion)
//   offset 8  : uint32   payload length in bytes
//   offset 12 : uint32   CRC-32 (IEEE 802.3, reflected 0xEDB88320) of the payload
//   offset 16 : payload  compact UTF-8 JSON, the same document SerializeGraphJson writes
// A bank whose header, length, CRC or JSON fails validation is treated as corrupt and the loader
// falls back to `<path>.bak`.

#include "graph/graph_store.hpp"

#include "graph/graph_document.hpp"
#include "graph/graph_json.hpp"
#include "graph/json_lite.hpp"
#include "graph/node_catalog.hpp"
#include "persist/profile_json_v3.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>

namespace mask::graph {
namespace {

constexpr char     kSchemaName[]       = "mask.graph";
constexpr uint32_t kBankBinaryVersion  = 3U;
constexpr size_t   kBankHeaderBytes    = 16U;
constexpr size_t   kMaxJsonBytes       = 8U * 1024U * 1024U;
constexpr size_t   kMaxLinksPerGraph   = kMaxNodesPerGraph * 8U;
constexpr uint8_t  kMagic[4]           = {'M', 'G', 'B', '3'};

constexpr std::array<uint32_t, 256> MakeCrcTable() noexcept {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256U; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1U) != 0U ? 0xEDB88320U ^ (c >> 1) : c >> 1;
        }
        t[i] = c;
    }
    return t;
}
constexpr std::array<uint32_t, 256> kCrcTable = MakeCrcTable();

uint32_t Crc32(const void* data, size_t len) noexcept {
    const auto* p = static_cast<const uint8_t*>(data);
    uint32_t c = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        c = kCrcTable[(c ^ p[i]) & 0xFFU] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFU;
}

void PutU32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xFFU));
    }
}

uint32_t GetU32(const std::string& s, size_t off) noexcept {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
        v |= static_cast<uint32_t>(static_cast<uint8_t>(s[off + static_cast<size_t>(i)])) << (8 * i);
    }
    return v;
}

/// Reads a whole file (at most `maxBytes`). False when missing, unreadable or too large.
bool ReadFileBytes(const wchar_t* path, size_t maxBytes, std::string& out) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) != FALSE && size.QuadPart >= 0 &&
              static_cast<unsigned long long>(size.QuadPart) <= maxBytes;
    if (ok) {
        out.assign(static_cast<size_t>(size.QuadPart), '\0');
        size_t done = 0;
        while (ok && done < out.size()) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1U << 20));
            DWORD got = 0;
            ok = ReadFile(h, out.data() + done, chunk, &got, nullptr) != FALSE && got > 0;
            done += got;
        }
    }
    CloseHandle(h);
    if (!ok) {
        out.clear();
    }
    return ok;
}

bool FileExists(const std::wstring& path) noexcept {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0U;
}

/// Crash-safe write: `<path>.tmp` + flush, then ReplaceFileW (keeping `<path>.bak` when
/// `keepBackup`) or MoveFileExW when no target exists yet.
bool AtomicWriteFile(const wchar_t* path, const std::string& bytes, bool keepBackup) {
    if (path == nullptr || *path == L'\0') {
        return false;
    }
    const std::wstring target(path);
    const std::wstring tmp = target + L".tmp";
    const std::wstring bak = target + L".bak";

    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    bool ok = true;
    size_t done = 0;
    while (ok && done < bytes.size()) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(bytes.size() - done, 1U << 20));
        DWORD wrote = 0;
        ok = WriteFile(h, bytes.data() + done, chunk, &wrote, nullptr) != FALSE && wrote == chunk;
        done += wrote;
    }
    ok = ok && FlushFileBuffers(h) != FALSE;
    CloseHandle(h);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        return false;
    }

    if (FileExists(target)) {
        if (keepBackup) {
            if (ReplaceFileW(target.c_str(), tmp.c_str(), bak.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr) != FALSE) {
                return true;
            }
            // ReplaceFileW can fail on some file systems / when the target is locked for
            // attribute merges: keep a manual backup and fall back to a replacing move.
            (void)CopyFileW(target.c_str(), bak.c_str(), FALSE);
        }
        if (MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            return true;
        }
    } else if (MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) != FALSE) {
        return true;
    }
    DeleteFileW(tmp.c_str());
    return false;
}

bool DecodeBank(const std::string& file, GraphData& out) {
    if (file.size() < kBankHeaderBytes || std::memcmp(file.data(), kMagic, 4) != 0) {
        return false;
    }
    const uint32_t version = GetU32(file, 4);
    const uint32_t len = GetU32(file, 8);
    const uint32_t crc = GetU32(file, 12);
    if (version == 0U || version > kBankBinaryVersion || len != file.size() - kBankHeaderBytes || len > kMaxJsonBytes) {
        return false;
    }
    const char* payload = file.data() + kBankHeaderBytes;
    if (Crc32(payload, len) != crc) {
        return false;
    }
    return ParseGraphJson(std::string_view(payload, len), out, nullptr);
}

bool LoadBankFile(const std::wstring& path, GraphData& out) {
    std::string file;
    if (!ReadFileBytes(path.c_str(), kMaxJsonBytes + kBankHeaderBytes, file)) {
        return false;
    }
    return DecodeBank(file, out);
}

void MarkCommandsUntrusted(GraphData& data, bool& outHasCommands) noexcept {
    outHasCommands = false;
    for (GraphNode& n : data.nodes) {
        if ((Describe(n.kind).flags & kNodeRunsCommand) != 0U) {
            n.untrusted = true;
            outHasCommands = true;
        }
    }
}

} // namespace

// =====================================================================================
//  JSON
// =====================================================================================

std::string SerializeGraphJson(const GraphData& data, bool pretty) {
    json::Value root = json::Value::Object();
    root.Add("schema", json::Value::Str(kSchemaName));
    root.Add("version", json::Value::Num(kGraphSchemaVersion));
    root.Add("bank", BankToJson(data.bank));
    root.Add("view", ViewToJson(data.view));
    json::Value nodes = json::Value::Array();
    nodes.arr.reserve(data.nodes.size());
    for (const GraphNode& n : data.nodes) {
        nodes.Push(NodeToJson(n));
    }
    root.Add("nodes", std::move(nodes));
    json::Value links = json::Value::Array();
    links.arr.reserve(data.links.size());
    for (const GraphLink& l : data.links) {
        links.Push(LinkToJson(l));
    }
    root.Add("links", std::move(links));
    // Id counters keep "ids are never reused" across save/load (optional on read).
    root.Add("nextNodeId", json::Value::Num(data.nextNodeId));
    root.Add("nextLinkId", json::Value::Num(data.nextLinkId));
    return json::Write(root, pretty);
}

bool ParseGraphJson(std::string_view text, GraphData& out, std::string* error) {
    const auto fail = [error](const char* why) {
        if (error != nullptr) {
            *error = why;
        }
        return false;
    };
    try {
        json::ParseLimits limits{};
        limits.maxBytes = kMaxJsonBytes;
        limits.maxDepth = 64;
        json::Value root;
        std::string perr;
        if (!json::Parse(text, root, &perr, limits)) {
            if (error != nullptr) {
                *error = "invalid JSON: " + perr;
            }
            return false;
        }
        if (!root.IsObj()) {
            return fail("not a JSON object");
        }
        const json::Value* schema = root.Find("schema");
        if (schema == nullptr || !schema->IsStr() || schema->str != kSchemaName) {
            return fail("not a Mask graph file");
        }
        const json::Value* version = root.Find("version");
        const double ver = version != nullptr ? version->AsNum(-1.0) : static_cast<double>(kGraphSchemaVersion);
        if (!(ver >= 1.0 && ver <= static_cast<double>(kGraphSchemaVersion))) {
            return fail("unsupported graph version");
        }
        const json::Value* nodes = root.Find("nodes");
        if (nodes == nullptr || !nodes->IsArr()) {
            return fail("missing nodes");
        }

        GraphData g{};
        if (const json::Value* bank = root.Find("bank")) {
            BankFromJson(*bank, g.bank);
        }
        if (const json::Value* view = root.Find("view")) {
            ViewFromJson(*view, g.view);
        }
        g.nodes.reserve(std::min(nodes->arr.size(), kMaxNodesPerGraph));
        for (const json::Value& v : nodes->arr) {
            if (g.nodes.size() >= kMaxNodesPerGraph) {
                break;
            }
            GraphNode n{};
            if (NodeFromJson(v, n) && n.id != kInvalidNode) {
                g.nodes.push_back(std::move(n));
            }
        }
        if (const json::Value* links = root.Find("links"); links != nullptr && links->IsArr()) {
            for (const json::Value& v : links->arr) {
                if (g.links.size() >= kMaxLinksPerGraph) {
                    break;
                }
                GraphLink l{};
                if (LinkFromJson(v, l) && l.id != kInvalidLink) {
                    g.links.push_back(std::move(l));
                }
            }
        }
        const double nn = root.NumOr("nextNodeId", 1.0);
        const double nl = root.NumOr("nextLinkId", 1.0);
        g.nextNodeId = (nn >= 1.0 && nn < 2147483647.0) ? static_cast<NodeId>(nn) : 1U;
        g.nextLinkId = (nl >= 1.0 && nl < 2147483647.0) ? static_cast<LinkId>(nl) : 1U;
        SanitizeGraph(g);
        out = std::move(g);
        return true;
    } catch (...) {
        return fail("out of memory");
    }
}

// =====================================================================================
//  Binary banks
// =====================================================================================

bool SaveBankBinary(const wchar_t* path, const GraphData& data) noexcept {
    try {
        const std::string payload = SerializeGraphJson(data, false);
        if (payload.size() > kMaxJsonBytes) {
            return false;
        }
        std::string file;
        file.reserve(kBankHeaderBytes + payload.size());
        file.append(reinterpret_cast<const char*>(kMagic), 4);
        PutU32(file, kBankBinaryVersion);
        PutU32(file, static_cast<uint32_t>(payload.size()));
        PutU32(file, Crc32(payload.data(), payload.size()));
        file += payload;
        return AtomicWriteFile(path, file, true);
    } catch (...) {
        return false;
    }
}

bool LoadBankBinary(const wchar_t* path, GraphData& out) noexcept {
    if (path == nullptr || *path == L'\0') {
        return false;
    }
    try {
        const std::wstring primary(path);
        GraphData g{};
        if (LoadBankFile(primary, g) || LoadBankFile(primary + L".bak", g)) {
            out = std::move(g);
            return true;
        }
    } catch (...) {
    }
    return false;
}

// =====================================================================================
//  Import / export files
// =====================================================================================

bool ExportGraphJsonFile(const wchar_t* path, const GraphData& data) noexcept {
    try {
        // Pretty UTF-8, no BOM. No .bak next to user-chosen export files.
        return AtomicWriteFile(path, SerializeGraphJson(data, true), false);
    } catch (...) {
        return false;
    }
}

bool ImportGraphJsonFile(const wchar_t* path, GraphData& out, bool& outHasCommands) noexcept {
    outHasCommands = false;
    if (path == nullptr || *path == L'\0') {
        return false;
    }
    try {
        std::string text;
        if (!ReadFileBytes(path, kMaxJsonBytes, text)) {
            return false;
        }
        GraphData g{};
        if (!ParseGraphJson(text, g, nullptr)) {
            // Older Mask exports (rule-profile JSON): migrate them through the legacy importer.
            mask::rules::RuleProfile profile{};
            bool legacyCommands = false;
            if (!mask::profile_json_v3::DeserializeProfileFromJson(text, profile, legacyCommands)) {
                return false;
            }
            g = ImportLegacyProfile(profile);
        }
        // Trust gate: everything that can launch programs or run commands from an external
        // file must be approved by the user before it runs.
        MarkCommandsUntrusted(g, outHasCommands);
        out = std::move(g);
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace mask::graph
