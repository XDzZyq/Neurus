#include "editor/RenderManager.hpp"
#include "editor/contexts/RenderGraphView.hpp"

#include "shader/BuiltInRenderData.hpp"
#include "shader/NeuralShader.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/render_graph/CPUGraphValidation.hpp"
#include "asset/data/render_graph/PortSource.hpp"
#include "core/Log.hpp"
#include "asset/ResourceManager.hpp"
#include "scene/Mesh.hpp"
#include "render_api/RenderRequestSink.hpp"
#include "render_api/RenderRequests.hpp"

#include <algorithm>
#include <exception>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace neurus {

RenderManager::RenderManager(ResourceManager& resources, render::RenderRequestSink* sink,
                             std::shared_ptr<const BuiltInRenderData> renderDefaults)
	: m_resources(resources)
	, m_sink(sink)
	, m_renderDefaults(renderDefaults ? std::move(renderDefaults) : std::make_shared<const BuiltInRenderData>())
{
}
RenderManager::~RenderManager() = default;

RenderConfig& RenderManager::EditConfig()
{
	if (!m_config)
		m_config = std::make_shared<RenderConfig>();
	return *m_config;
}

const RenderGraphData& RenderManager::Graph() const
{
	return m_graph ? *m_graph : *m_renderDefaults->Graph();
}

RenderGraphView RenderManager::GraphView(std::uint64_t projectEpoch) const
{
	return {m_graph.get(), projectEpoch, m_graphRevision, m_renderDefaults.get(), m_graphEditError, m_graphLayoutOnly};
}

void RenderManager::InvalidateGraphView()
{
	m_graphLayoutOnly = false;
	m_graphEditError.clear();
	++m_graphRevision;
}

void RenderManager::InvalidateGraphLayout()
{
	m_graphLayoutOnly = m_graphEditError.empty();
	m_graphEditError.clear();
	++m_graphRevision;
}

void RenderManager::SetGraphEditError(std::string message)
{
	if (message.empty() && m_graphEditError.empty())
		return;
	m_graphLayoutOnly = false;
	m_graphEditError = std::move(message);
	++m_graphRevision;
}

void RenderManager::ResetConfig()
{
	m_config.reset();
}

void RenderManager::ResetGraph(bool publish)
{
	InvalidateGraphView();
	m_graph.reset();
	m_problems.clear();
	if (publish)
		Publish();
}

std::vector<CPUGraphDiagnostic> RenderManager::Diagnostics() const
{
	const auto& graph = Graph();
	const bool hasUncompiled = std::ranges::any_of(graph.nodes, [](const auto& node) {
		return node->data.shader && !node->data.shader->IsValid();
	});
	if (!hasUncompiled)
		return ValidateCPUGraph(graph, *m_renderDefaults);

	// Restoring an absent artifact selects the same built-in fallback as publication.
	auto effective = graph.Clone();
	for (const auto& node : effective->nodes)
		if (node->data.pass != "CustomComputePass" && node->data.pass != "NeuralPass"
		    && node->data.shader && !node->data.shader->IsValid())
		{
			node->data.shader.reset();
			if (const auto* ports = m_renderDefaults->Ports().FindPassPorts(node->data.pass))
				ReconcilePassPorts(*effective, *node, *ports);
		}
	return ValidateCPUGraph(*effective, *m_renderDefaults);
}

std::shared_ptr<RenderGraphData> RenderManager::CreateGraph(bool publish)
{
	if (!m_graph)
	{
		auto graph = m_renderDefaults->Graph()->Clone();
		auto pooled = std::shared_ptr<RenderGraphData>(std::move(graph));
		m_resources.Register(pooled);
		m_graph = pooled;
		InvalidateGraphView();
		m_problems.clear();
		if (publish)
			Publish();
	}
	return m_graph.shared();
}

bool RenderManager::SetGraph(std::unique_ptr<RenderGraphData> graph)
{
	InvalidateGraphView();
	if (!graph)
	{
		ResetGraph();
		return true;
	}
	m_problems.clear();
	for (const auto& diagnostic : ValidateCPUGraph(*graph, *m_renderDefaults))
		m_problems.push_back(diagnostic.node + (diagnostic.port.empty() ? "" : "." + diagnostic.port)
		                      + ": " + diagnostic.message);
	if (!m_problems.empty())
	{
		for (const auto& problem : m_problems)
			NEURUS_LOG("[RenderManager] Rejected graph edit: " << problem);
		return false;
	}
	if (m_graph)
		m_graph->SwapContents(*graph);
	else
	{
		auto pooled = std::shared_ptr<RenderGraphData>(std::move(graph));
		m_resources.Register(pooled);
		m_graph = std::move(pooled);
	}
	Publish();
	return true;
}

void RenderManager::RegisterShader(const std::shared_ptr<ShaderData>& shader)
{
	const int uid = m_resources.Register(shader);
	shader->SetName(m_resources.SetName(uid, shader->GetName()));
}

void RenderManager::DiscardCreation(int uid)
{
	if (m_resources.Get<RenderGraphData>(uid))
	{
		m_resources.Remove(uid);
		return;
	}
	// Only live objects could have acquired this new shader during the failed edit.
	for (const int id : m_resources.RegisteredIds())
	{
		const auto object = m_resources.GetLive(id);
		if (const auto graph = std::dynamic_pointer_cast<RenderGraphData>(object))
		{
			for (const auto& node : graph->nodes)
				if (node->data.shader && node->data.shader.id() == uid)
					return;
		}
		else if (const auto mesh = std::dynamic_pointer_cast<Mesh>(object))
		{
			if (mesh->o_shader && mesh->o_shader.id() == uid)
				return;
		}
	}
	m_resources.Remove(uid);
}

void RenderManager::UploadShader(const ShaderData& shader)
{
	if (m_sink && shader.IsValid() && shader.GetType() != ShaderType::NEURAL)
		m_sink->Post(render::MakeUploadShaderRequest(shader));
}

void RenderManager::Publish()
{
	InvalidateGraphView();
	if (!m_sink)
		return;

	// No authored graph selects the renderer's built-in topology.
	if (!m_graph)
	{
		m_sink->Post(render::CompileRenderGraphRequest{});
		return;
	}

	auto graph = m_graph->Clone();
	const auto& ports = m_renderDefaults->Ports();
	m_problems.clear();
	const auto report = [this](std::string problem) {
		NEURUS_LOG("[RenderManager] " << problem);
		m_problems.push_back(std::move(problem));
	};

	for (const auto& node : graph->nodes)
	{
		if (node->data.shader)
		{
			try
			{
				ValidatePassShader(node->data.pass, *node->data.shader, *m_renderDefaults);
				continue;
			}
			catch (const std::exception& error)
			{
				if (node->data.pass == "CustomComputePass" || node->data.pass == "NeuralPass")
				{
					report(node->name + ": " + error.what());
					// A failed custom effect must keep the last published graph,
					// not silently replace the effect with the identity recipe.
					return;
				}
				report(node->name + " uses its built-in shader: " + error.what());
				node->data.shader.reset();
			}
		}
		else if (node->data.pass == "NeuralPass")
		{
			report(node->name + ": NeuralPass requires a NeuralShader");
			return;
		}

		// Saved sockets may use custom shader names. Match built-in sockets
		// by their binding or location so the clone keeps its connections.
		if (const auto* builtin = ports.FindPassPorts(node->data.pass))
		{
			try
			{
				ReconcilePassPorts(*graph, *node, *builtin);
			}
			catch (const std::invalid_argument&)
			{
				// The validation below reports sockets that have no compatible role.
			}
		}
	}

	const auto errors = ValidateCPUGraph(*graph, ports);
	for (const auto& error : errors)
	{
		const std::string problem =
			error.node + (error.port.empty() ? "" : "." + error.port) + ": " + error.message;
		NEURUS_ERR("[RenderManager] Rejected graph publication: " << problem);
		m_problems.push_back(problem);
	}
	if (!errors.empty())
	{
		// Keep the previous graph drawing: a null-graph request would fall back
		// to the built-in default instead.
		return;
	}

	std::unordered_set<int> uploaded;
	std::unordered_map<std::string, render::PublishedNeuralShader> neuralShaders;
	for (const auto& node : graph->nodes)
	{
		if (node->data.pass == "NeuralPass")
		{
			const auto* shader = dynamic_cast<const NeuralShader*>(node->data.shader.get());
			if (!shader || !shader->IsValid())
			{
				report(node->name + ": NeuralPass requires compiled Python source");
				return;
			}
			neuralShaders.emplace(node->name, render::PublishedNeuralShader{
				shader->GetObjectID(), shader->GetVersion(), shader->GetCompiledCode()});
			continue;
		}
		if (const auto& shader = node->data.shader;
		    shader && uploaded.insert(shader->GetObjectID()).second)
			m_sink->Post(render::MakeUploadShaderRequest(*shader));
	}
	// The request strips the clone's shader references and carries their
	// {uid, version} values; the render thread never reads pooled ShaderData.
	m_sink->Post(render::MakeCompileRenderGraphRequest(*graph, std::move(neuralShaders)));
}

bool RenderManager::ReferencesShader(const int uid) const
{
	if (!m_graph)
		return false;
	for (const auto& node : m_graph->nodes)
	{
		if (node->data.shader && node->data.shader.id() == uid)
			return true;
	}
	return false;
}

} // namespace neurus
