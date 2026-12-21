// Graph persistence (binary banks, JSON v3, legacy migration).
// CONTRACT STUB (lead): the graph-model specialist replaces this file.

#include "graph/graph_store.hpp"

namespace mask::graph {

bool SaveBankBinary(const wchar_t*, const GraphData&) noexcept { return false; }
bool LoadBankBinary(const wchar_t*, GraphData&) noexcept { return false; }
std::string SerializeGraphJson(const GraphData&, bool) { return "{}"; }
bool ParseGraphJson(std::string_view, GraphData&, std::string* error) {
    if (error != nullptr) {
        *error = "not implemented";
    }
    return false;
}
bool ExportGraphJsonFile(const wchar_t*, const GraphData&) noexcept { return false; }
bool ImportGraphJsonFile(const wchar_t*, GraphData&, bool& outHasCommands) noexcept {
    outHasCommands = false;
    return false;
}
GraphData ImportLegacyProfile(const mask::rules::RuleProfile&) { return GraphData{}; }
bool RunGraphStoreSelfTest() noexcept { return true; }

} // namespace mask::graph
