#pragma once

#include "asset/components/ExportComponent.hpp"
#include "asset/ShaderExportArchive.hpp"

#include <string>
#include <optional>
#include <cstddef>
#include <cstdint>

namespace neurus::editor::intent {

struct AppendShaderExport
{
	std::string qualifiedId;
	std::uint64_t catalogGeneration = 0;
	int* createdUid = nullptr;
	std::string* error = nullptr;
};

struct MarkExport { int uid; std::string id; std::string* error = nullptr; };
struct UnmarkExport { std::string id; std::string* error = nullptr; };
struct RetargetExport { std::string id; int uid; std::string* error = nullptr; };

} // namespace neurus::editor::intent

namespace neurus::editor::event {

struct ExportEntrySetRequested
{
	std::size_t index = 0;
	std::optional<project::ExportEntry> before, after;
};

/// Replays membership of an Editor-owned imported shader without consulting its provider.
struct ShaderExportMembershipSetRequested
{
	int uid;
	bool present;
	std::string type;
	std::string name;
	ShaderExportArchive archive;
};

} // namespace neurus::editor::event
