/**
 * @file CPUGraphValidation.hpp
 * @brief Validates the CPU render graph document against the shaders it names.
 *
 * Validation is collected, never thrown: the editor shows every problem and the
 * renderer keeps drawing the previous graph. A problem always names the node and,
 * when it has one, the port.
 */

#pragma once

#include "asset/data/RenderGraphData.hpp"
#include "asset/data/render_graph/PortSource.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace neurus {

class IPassShaderCatalog;
class ShaderStruct;

/// Checks descriptor bindings in an edited built-in stage without compiling it.
std::string BuiltInStageBindingProblem(const ShaderStruct& expected, const ShaderStruct& selected);

/**
 * @brief Throws if the selected shader cannot satisfy the pass's contract.
 *
 * Checks the built-in port roles, descriptor and push-constant interface, and
 * the compiled vertex/fragment interface. A shader may rename its ports as long
 * as every role keeps its direction, type, binding and location.
 */
void ValidatePassShader(std::string_view passKind, const ShaderData& shader, const IPassShaderCatalog& catalog);

/**
 * @brief One named problem in the document.
 */
struct CPUGraphDiagnostic
{
	std::string node;
	std::string port;
	std::string message;

	bool operator==(const CPUGraphDiagnostic&) const = default;
};

/// Checks one proposed link without compiling shaders or inspecting unrelated graph edits.
std::vector<std::string> CPUEdgeProblems(const RenderGraphData::SocketOutT& output,
                                         const RenderGraphData::SocketInT& input, const IPortSource& ports);

/// Checks one proposed public scene output assignment.
std::vector<std::string> CPUSceneOutputProblems(const CPUPort& producer, std::string_view target);

/**
 * @brief Collects every problem in @p graph.
 *
 * Checks duplicate node names, unknown pass kinds, missing or inconsistent output
 * tags, sockets the pass no longer declares, unconnected inputs that are not
 * declared external, and cycles.
 *
 * @param graph  Document to check; it is not modified.
 * @param ports  Pass-kind port source.
 * @return One entry per problem; empty when the document is valid.
 */
std::vector<CPUGraphDiagnostic> ValidateCPUGraph(const RenderGraphData& graph,
                                                 const IPortSource& ports,
                                                 const std::function<CPUPorts(const CPUNode&)>& shaderPorts = {});

/// Checks the document topology and each assigned shader against its pass.
std::vector<CPUGraphDiagnostic> ValidateCPUGraph(const RenderGraphData& graph, const IPassShaderCatalog& catalog);

} // namespace neurus
