#pragma once

#include "asset/components/ExportComponent.hpp"
#include "asset/ShaderExportArchive.hpp"
#include "asset/ReferenceArchive.hpp"

#include <string>
#include <vector>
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

struct AppendAsset
{
	std::string qualifiedId;
	std::uint64_t catalogGeneration = 0;
	int* createdUid = nullptr;
	std::string* error = nullptr;
	std::string* createdType = nullptr;
};

struct ReferenceAsset
{
	std::string qualifiedId;
	int* createdUid = nullptr;
	std::string* error = nullptr;
	/// A caller returning a typed proxy must request that type before registration.
	std::string expectedType;
	std::string* createdType = nullptr;
};
struct MakeLocal { int uid = 0; std::string* error = nullptr; };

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

struct ReferenceMembershipSetRequested
{
	bool present;
	std::string qualifiedId;
	ReferenceArchive archive;
};

struct LocalAssetMembershipSetRequested
{
	bool present;
	ReferenceArchive archive;
};

struct ExternalIdentitySetRequested
{
	int uid;
	std::string qualifiedId;
	ReferenceArchive archive;
	bool local = false;
	bool restoreDeferred = false;
};

} // namespace neurus::editor::event
