/**
 * @file RenderRequests.cpp
 * @brief Snapshot helpers for the render-request value types.
 */

#include "render_api/RenderRequests.hpp"

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/ShaderData.hpp"

namespace neurus::render {

UploadShaderRequest MakeUploadShaderRequest(const ShaderData& shader)
{
	UploadShaderRequest request;
	request.shaderId = shader.GetObjectID();
	request.version = shader.GetVersion();
	request.primaryType = shader.GetType();
	for (const auto type : {ShaderType::VERTEX, ShaderType::FRAGMENT,
	                        ShaderType::COMPUTE, ShaderType::GEOMETRY})
	{
		if (const auto* stage = shader.FindStage(type))
		{
			ShaderStageUpload upload;
			upload.spv = stage->spv;
			upload.parsed.uniform_list = stage->parsed.uniform_list;
			upload.parsed.ubuffer_list = stage->parsed.ubuffer_list;
			upload.parsed.SB_list = stage->parsed.SB_list;
			upload.parsed.push_constants = stage->parsed.push_constants;
			upload.parsed.local_size_x = stage->parsed.local_size_x;
			upload.parsed.local_size_y = stage->parsed.local_size_y;
			upload.parsed.local_size_z = stage->parsed.local_size_z;
			request.stages.emplace(type, std::move(upload));
		}
	}
	return request;
}

CompileRenderGraphRequest MakeCompileRenderGraphRequest(
	const RenderGraphData& graph,
	std::unordered_map<std::string, PublishedNeuralShader> neuralShaders)
{
	CompileRenderGraphRequest request;
	request.neuralShaders = std::move(neuralShaders);
	// Hash the original document: the clone below loses the shader references,
	// and the topology hash must still follow an edited shader selection.
	request.hash = graph.Hash();

	auto clone = graph.Clone();
	for (const auto& node : clone->nodes)
	{
		if (auto* pass = node->data.Pass(); pass && pass->shader)
		{
			if (node->data.Kind() != "NeuralPass")
			{
				request.shaders[node->name] = PublishedShader{
					pass->shader.id(), pass->shader->GetVersion(),
				};
			}
			pass->shader.reset();
		}
		// Clone() also owns a standalone definition for each projection. Rebuild
		// it even when the projection had no shader: the old definition may have
		// retained a reference from an earlier edit.
		clone->SnapshotNode(*node);
	}
	request.graph = std::shared_ptr<const RenderGraphData>(std::move(clone));
	return request;
}

EnsurePipelineRequest MakeEnsurePipelineRequest(const ShaderData& shader)
{
	// Id and version must come from the same Shader, the same reasoning as
	// GeometryPass::EnsureMeshPipeline: keying the mesh's id with a shader's
	// version cannot discriminate a mesh relinked between two shaders that
	// happen to share a version.
	EnsurePipelineRequest request;
	request.shaderId = shader.GetObjectID();
	request.version  = shader.GetVersion();


	return request;
}

LightSnapshot MakeLightSnapshot(const Light& light)
{
	LightSnapshot snapshot;
	snapshot.objectId = light.GetObjectID();
	snapshot.type = light.light_type;
	snapshot.position = light.GetPosition();
	snapshot.direction = light.GetDirection();
	snapshot.color = light.light_color;
	snapshot.power = light.light_power;
	snapshot.radius = light.light_radius;
	snapshot.spotCutoff = light.spot_cutoff;
	snapshot.spotOuterCutoff = light.spot_outer_cutoff;
	snapshot.areaRatio = light.area_ratio;
	const glm::mat4 model = light.GetModelMatrix();
	snapshot.areaRight = glm::vec3(model[0]) * light.area_ratio;
	snapshot.areaUp = -glm::vec3(model[2]);
	snapshot.useShadow = light.use_shadow;
	snapshot.visibleInViewport = light.is_viewport;
	snapshot.rendered = light.is_rendered;
	return snapshot;
}

UpdateLightingRequest MakeUpdateLightingRequest(
	const std::unordered_map<int, ResourceRef<Light>>& lights)
{
	UpdateLightingRequest request;
	for (const auto& [uid, light] : lights)
	{
		if (light && light->is_viewport && light->is_rendered)
			request.lights.emplace(uid, MakeLightSnapshot(*light));
	}
	return request;
}

} // namespace neurus::render
