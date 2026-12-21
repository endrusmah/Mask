#pragma once

// Persistence for node graphs.
//
// - Binary banks: `bank_01.bin` .. `bank_03.bin` in the data folder, written crash-safe
//   (write `<path>.tmp`, flush, ReplaceFileW into `<path>` keeping `<path>.bak`). Loading falls
//   back to `.bak` when the primary is missing or corrupt.
// - JSON (`profile_json` schema v3, UTF-8): full graph export/import for sharing.
// - Import trust gate: any Launch App / Run Command node read from an external file is marked
//   `untrusted`; the app must show the MessageBoxW confirmation + hazard badge before it runs.
// - Legacy migration: converts the previous rule-chain workspace (workspace.v3.json /
//   RuleProfile) into graphs so existing users keep their setups.

#include "graph/graph_types.hpp"
#include "engine/rule_model.hpp"

#include <string>
#include <string_view>

namespace mask::graph {

[[nodiscard]] bool SaveBankBinary(const wchar_t* path, const GraphData& data) noexcept;
[[nodiscard]] bool LoadBankBinary(const wchar_t* path, GraphData& out) noexcept;

[[nodiscard]] std::string SerializeGraphJson(const GraphData& data, bool pretty = true);
/// Parses and sanitizes. On failure returns false and leaves `out` untouched; `error` gets a
/// short reason when non-null.
[[nodiscard]] bool ParseGraphJson(std::string_view json, GraphData& out, std::string* error = nullptr);

[[nodiscard]] bool ExportGraphJsonFile(const wchar_t* path, const GraphData& data) noexcept;
/// Reads a JSON file. Every command node is marked untrusted; `outHasCommands` reports whether
/// any exist so the caller can run the trust gate.
[[nodiscard]] bool ImportGraphJsonFile(const wchar_t* path, GraphData& out, bool& outHasCommands) noexcept;

/// Converts a legacy rule profile (trigger -> conditions -> action list per rule) into a graph:
/// one flow per rule laid out top to bottom. Unsupported legacy features become a diagnostic
/// comment in the node name rather than being dropped silently.
[[nodiscard]] GraphData ImportLegacyProfile(const mask::rules::RuleProfile& profile);

[[nodiscard]] bool RunGraphStoreSelfTest() noexcept;

} // namespace mask::graph
