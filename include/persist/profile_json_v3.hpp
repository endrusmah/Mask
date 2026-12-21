#pragma once

// Zero-dependency UTF-8 JSON serializer & parser for Mask Schema v3:
// - Full RuleWorkspace persistence (`workspace.v3.json`) with atomic `.tmp -> ReplaceFileW -> .bak`
// - Single-profile export/import (also upgrades imported v1/v2 JSON profiles)
// - Single-rule "Copy as JSON" export/import
// - Automatic `untrustedImport = true` tagging on imported LaunchProgram/RunCommand actions
// - Self-tests for Schema v3 JSON and legacy v1/v2/v3 binary -> v3 migration.

#include "engine/rule_model.hpp"

#include <string>

namespace mask::profile_json_v3 {

inline constexpr uint32_t kProfileJsonV3SchemaVersion = mask::rules::kRuleSchemaVersion;

// =====================================================================================
//  Workspace JSON (workspace.v3.json)
// =====================================================================================

[[nodiscard]] bool SerializeWorkspaceToJson(
    const mask::rules::RuleWorkspace& workspace,
    std::string& outUtf8Json
) noexcept;

[[nodiscard]] bool DeserializeWorkspaceFromJson(
    const std::string& utf8Json,
    mask::rules::RuleWorkspace& outWorkspace
) noexcept;

[[nodiscard]] bool SaveWorkspaceToJsonFile(
    const wchar_t* path,
    const mask::rules::RuleWorkspace& workspace
) noexcept;

[[nodiscard]] bool LoadWorkspaceFromJsonFile(
    const wchar_t* path,
    mask::rules::RuleWorkspace& outWorkspace
) noexcept;

// =====================================================================================
//  Single-Profile Export / Import
// =====================================================================================

[[nodiscard]] bool SerializeProfileToJson(
    const mask::rules::RuleProfile& profile,
    std::string& outUtf8Json
) noexcept;

[[nodiscard]] bool DeserializeProfileFromJson(
    const std::string& utf8Json,
    mask::rules::RuleProfile& outProfile,
    bool& outHasImportedCommands
) noexcept;

[[nodiscard]] bool ExportProfileToJsonFile(
    const wchar_t* path,
    const mask::rules::RuleProfile& profile
) noexcept;

[[nodiscard]] bool ImportProfileFromJsonFile(
    const wchar_t* path,
    mask::rules::RuleProfile& outProfile,
    bool& outHasImportedCommands
) noexcept;

// =====================================================================================
//  Single-Rule Copy / Paste as JSON
// =====================================================================================

[[nodiscard]] bool SerializeRuleToJson(
    const mask::rules::RuleChain& rule,
    std::string& outUtf8Json
) noexcept;

[[nodiscard]] bool DeserializeRuleFromJson(
    const std::string& utf8Json,
    mask::rules::RuleChain& outRule,
    bool& outHasImportedCommands
) noexcept;

// =====================================================================================
//  Self-Tests
// =====================================================================================

[[nodiscard]] bool RunProfileJsonV3SelfTest() noexcept;
[[nodiscard]] bool RunLegacyMigrationSelfTest() noexcept;

} // namespace mask::profile_json_v3
