#pragma once

#include "asset/AssetStore.hpp"

#include <cereal/cereal.hpp>
#include <cereal/types/map.hpp>
#include <cereal/types/vector.hpp>
#include <string>
#include <stdexcept>
#include <cstdint>
#include <vector>

namespace neurus {

class ResourceManager;

/// A valid local closure cannot yet be removed because another owner retains it.
/// The inverse may be retried after the owner releases its reference or export.
class LocalAssetRemovalBlocked final : public std::invalid_argument
{
public:
	using std::invalid_argument::invalid_argument;
};

namespace detail {
std::string EncodeReferenceBytes(const std::string& bytes);
std::string DecodeReferenceBytes(const std::string& encoded, std::uint64_t size);
}

struct ReferenceFile
{
	std::string path;
	std::string contents;
	template<class Archive> void save(Archive& ar) const
	{
		const std::uint64_t size = contents.size();
		const auto encoded = detail::EncodeReferenceBytes(contents);
		ar(CEREAL_NVP(path), CEREAL_NVP(size), CEREAL_NVP(encoded));
	}
	template<class Archive> void load(Archive& ar)
	{
		std::uint64_t size = 0;
		std::string encoded;
		ar(CEREAL_NVP(path), CEREAL_NVP(size), CEREAL_NVP(encoded));
		contents = detail::DecodeReferenceBytes(encoded, size);
	}
};

struct ReferenceRecord
{
	int uid = 0;
	std::string type;
	std::string name;
	std::string body;
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(uid), CEREAL_NVP(type), CEREAL_NVP(name), CEREAL_NVP(body));
	}
};

struct ReferenceArchive
{
	int rootUid = 0;
	std::vector<int> uids;
	std::vector<ReferenceRecord> records;
	std::vector<ReferenceFile> files;
	AssetDependencies dependencies;
	template<class Archive> void serialize(Archive& ar)
	{
		ar(CEREAL_NVP(rootUid), CEREAL_NVP(uids), CEREAL_NVP(records),
			CEREAL_NVP(files), CEREAL_NVP(dependencies));
	}
};

/// Capture an imported local closure, before marking the root as a reference.
ReferenceArchive CaptureReference(const ResourceManager& resources, int rootUid,
	const std::vector<int>& uids);
/// Capture a materialized external root and its destination-owned transient closure.
ReferenceArchive CaptureLocalization(const ResourceManager& resources, int rootUid);
/// Replay localization from owned bytes without consulting the provider. When
/// restoreDeferred is true, compensate a failed first demand with a deferred root.
void ApplyLocalization(ResourceManager& resources, const ReferenceArchive& archive,
	const std::string& qualifiedId, bool local, bool restoreDeferred);
/// Reconstruct the exact pooled identities and mark the root external atomically.
void RestoreReference(ResourceManager& resources, const ReferenceArchive& archive,
	const std::string& qualifiedId);
/// Restore captured local resources and files at their original UIDs, without external identity.
void RestoreLocalAsset(ResourceManager& resources, const ReferenceArchive& archive);
/// Remove an owned local closure, refusing to discard exported or otherwise retained members.
void RemoveLocalAsset(ResourceManager& resources, const ReferenceArchive& archive);
/// Remove the root and all registered transient dependencies.
void RemoveReference(ResourceManager& resources, int rootUid);

} // namespace neurus
