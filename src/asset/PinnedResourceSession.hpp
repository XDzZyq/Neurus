#pragma once

#include "asset/data/AssetPath.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <typeindex>
#include <vector>

namespace neurus {

class ResourceManager;
struct ResourceImportSource;

/// Immutable catalog metadata; no plugin implementation types cross into Asset.
struct PinnedResourceDocument
{
	std::string revision;
	AssetPath path;
	std::shared_ptr<const nlohmann::ordered_json> snapshot;
};

struct PinnedResourceExport
{
	std::string qualifiedId;
	std::string type;
	int uid = 0;
	std::string revision;
};

class ExternalResolutionError : public std::runtime_error
{
public:
	using std::runtime_error::runtime_error;
};

/// One pinned catalog view; each source document has its own UID namespace.
class PinnedResourceSession : public std::enable_shared_from_this<PinnedResourceSession>
{
public:
	struct Root { std::shared_ptr<ResourceManager> resources; int uid; std::string type; };
	PinnedResourceSession(std::vector<PinnedResourceDocument> documents,
	                      std::vector<PinnedResourceExport> exports);
	Root Open(const std::string& qualifiedId, const std::string& expectedType);
	/// Validate one staged library through ordinary project components without
	/// constructing live resources or changing the lazy runtime catalog.
	void ValidateDocument(const std::string& revision);
	/// Attach this pinned session to an ordinary project's deferred external UIDs.
	/// The caller retains the session for as long as the resource pool can resolve.
	void Bind(ResourceManager& resources);
	/// Follow a typed external alias without materializing it in the consumer.
	ResourceImportSource Canonical(const ResourceManager& source, int uid);

private:
	struct State;
	std::shared_ptr<State> m_state;
	std::shared_ptr<ResourceManager> DocumentPool(const std::string& revision);
	std::shared_ptr<class UID> Resolve(int uid, std::type_index type, const std::string& qualifiedId);
};

} // namespace neurus
