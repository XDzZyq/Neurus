#pragma once

#include "asset/data/RenderGraphData.hpp"

#include <cereal/types/base_class.hpp>
#include <cereal/types/string.hpp>
#include <cereal/types/vector.hpp>
#include <utility>

#include "asset/data/render_graph/DataKinds.hpp"
#include "asset/data/render_graph/PassKinds.hpp"

namespace neurus {

/// Standalone, pooled node definition. Connectivity and presentation belong to a graph.
class RenderGraphNodeData : public UID
{
public:
	std::string name;
	std::variant<PassNode, DataNode> payload;
	std::vector<CPUPort> inputs;
	std::vector<CPUPort> outputs;
	/// Non-serialized exclusive graph membership; a standalone node has none.
	std::weak_ptr<const int> graphOwner;

	RenderGraphNodeData() = default;
	explicit RenderGraphNodeData(std::string label) : name(std::move(label)) {}
	const std::string& GetName() const { return name; }
	void SetName(std::string label) { name = std::move(label); }
	RenderGraphNodeData(const RenderGraphNodeData&) = delete;
	RenderGraphNodeData& operator=(const RenderGraphNodeData&) = delete;

	PassNode* Pass() { return std::get_if<PassNode>(&payload); }
	const PassNode* Pass() const { return std::get_if<PassNode>(&payload); }
	DataNode* Data() { return std::get_if<DataNode>(&payload); }
	const DataNode* Data() const { return std::get_if<DataNode>(&payload); }
	const std::string& Kind() const { return std::visit([](const auto& part) -> const std::string& { return part.kind; }, payload); }

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::base_class<UID>(this), CEREAL_NVP(name));
		std::string pass, data;
		if constexpr (Archive::is_saving::value)
		{
			if (const auto* value = Pass()) pass = value->kind;
			else data = Data()->kind;
		}
		if constexpr (Archive::is_loading::value)
		{
			archive::Optional(ar, cereal::make_nvp("pass", pass), cereal::make_nvp("data", data));
			if (pass.empty() == data.empty()) throw cereal::Exception("Node requires exactly one pass or data kind");
			if (!data.empty() && !FindDataKind(data)) throw cereal::Exception("Unknown node data kind: " + data);
			if (FindDataKind(pass)) throw cereal::Exception("Data kind requires data payload");
			payload = data.empty() ? std::variant<PassNode, DataNode>{PassNode{pass, {}}}
			                       : std::variant<PassNode, DataNode>{DataNode{data}};
		}
		else if (!data.empty()) ar(cereal::make_nvp("data", data));
		else ar(cereal::make_nvp("pass", pass));
		if (auto* value = Pass())
		{
			if constexpr (Archive::is_loading::value)
			{
				int shaderUid = 0;
				if (archive::OptionalField(ar, cereal::make_nvp("shader", shaderUid)))
				{
					if (shaderUid <= 0) throw cereal::Exception("Invalid node shader UID");
					const auto* input = dynamic_cast<const ResourceInputArchive*>(&ar);
					if (!input) throw cereal::Exception("Node shader requires a resource pool");
					value->shader = input->Pool().Get<const ShaderData>(shaderUid);
					if (value->shader && !input->MetadataOnly() && !value->shader->IsValid()
					    && pass != "CustomComputePass" && pass != "NeuralPass") value->shader.reset();
					if ((pass == "CustomComputePass" || pass == "NeuralPass") && !value->shader)
						throw cereal::Exception("Authored pass node references missing shader UID " + std::to_string(shaderUid));
				}
			}
			else archive::OptionalRef(ar, "shader", value->shader);
		}
		ar(CEREAL_NVP(inputs), CEREAL_NVP(outputs));
		if constexpr (Archive::is_loading::value)
		{
			for (auto& port : inputs) port.direction = PortDirection::Input;
			for (auto& port : outputs) port.direction = PortDirection::Output;
		}
	}
};

} // namespace neurus
