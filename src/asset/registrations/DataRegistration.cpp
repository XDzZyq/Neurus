/**
 * @file DataRegistration.cpp
 * @brief Cereal polymorphic registration for pooled data resources.
 *
 * Registers mesh, image and render graph resources as polymorphic leaves of the UID base so
 * the resource pool can serialize them by type name.
 */

#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>
#include <vector>
#include <string>
#include "asset/ResourceType.hpp"

#include "asset/data/ImageData.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "core/UID.hpp"

namespace {
using Json = nlohmann::ordered_json;

std::vector<int> GraphMembers(const Json& data)
{
	std::vector<int> references;
	for (const auto& node : data.at("topology").at("nodes"))
		references.push_back(node.at("uid").get<int>());
	return references;
}

std::vector<int> NodeShader(const Json& data)
{
	if (!data.contains("shader")) return {};
	return {data.at("shader").get<int>()};
}

neurus::ResourceTypeRegistration::AssetFields DataPath(const Json& data)
{
	const auto& path = data.at("m_path");
	return path.is_string() && !path.get_ref<const std::string&>().empty()
		? neurus::ResourceTypeRegistration::AssetFields{{"m_path", path.get<std::string>()}}
		: neurus::ResourceTypeRegistration::AssetFields{};
}
} // namespace

// --- Derived data-resource registration ---
NEURUS_REGISTER_RESOURCE_TYPE(MeshData, 0, {}, {}, "m_name", {}, DataPath,
	[](const neurus::UID& uid) {
		return neurus::ResourceTypeRegistration::AssetSources{
			{"m_path", static_cast<const neurus::MeshData&>(uid).SourcePath()}};
	})
NEURUS_REGISTER_RESOURCE_TYPE(ImageData, 0, {}, {}, "m_name", {}, DataPath,
	[](const neurus::UID& uid) {
		return neurus::ResourceTypeRegistration::AssetSources{
			{"m_path", static_cast<const neurus::ImageData&>(uid).SourcePath()}};
	})
NEURUS_REGISTER_RESOURCE_TYPE(RenderGraphData, 0, {}, {}, "m_name", GraphMembers)
NEURUS_REGISTER_RESOURCE_TYPE(RenderGraphNodeData, 0, {}, {}, "name", NodeShader)

// --- Polymorphic relations (UID base -> data resource leaves) ---
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::MeshData)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::ImageData)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::RenderGraphData)
CEREAL_REGISTER_POLYMORPHIC_RELATION(neurus::UID, neurus::RenderGraphNodeData)

CEREAL_REGISTER_DYNAMIC_INIT(neurus_data_types)
