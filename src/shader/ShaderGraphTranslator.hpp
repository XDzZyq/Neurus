#pragma once

#include "asset/data/shader/ShaderAST.hpp"
#include "asset/data/shader/ShaderGraphData.hpp"

namespace neurus {

struct ShaderGraphTranslationResult
{
	std::shared_ptr<ShaderGraphData> graph;
	std::vector<std::string> diagnostics;
};

struct ShaderASTTranslationResult
{
	ShaderAST ast;
	std::vector<std::string> diagnostics;
	bool Ok() const { return diagnostics.empty() && ast.error.empty() && !ast.tree.empty(); }
};

/// CPU semantic analysis and both directional graph morphisms. Owns no document state.
class ShaderGraphTranslator
{
public:
	static ShaderGraphTranslationResult ToGraph(const ShaderAST& ast, ShaderType stage);
	static ShaderASTTranslationResult ToAST(const ShaderGraphData& graph);
	static std::vector<std::string> Validate(const ShaderGraphData& graph);
	static bool CanConnect(const ShaderGraphData& graph, const std::string& source,
	                      std::size_t output, const std::string& target, std::size_t input,
	                      std::string* error = nullptr);
	static bool Connect(ShaderGraphData& graph, const std::string& source, std::size_t output,
	                    const std::string& target, std::size_t input, std::string* error = nullptr);
	static std::string AddNode(ShaderGraphData& graph, ShaderNodeKind kind, const std::string& function,
	                           const std::string& operation = {}, const std::string& type = "float",
	                           const std::string& region = {});
	static std::string AddLoopZone(ShaderGraphData& graph, const std::string& function,
	                               const std::string& parentRegion, float x, float y,
	                               bool withDefaults = true);
	static void RemoveLoopZone(ShaderGraphData& graph, const std::string& loopId);
	static std::string AddLoopSlot(ShaderGraphData& graph, const std::string& loopId,
	                               const std::string& name, const std::string& type);
	static void RemoveLoopSlot(ShaderGraphData& graph, const std::string& loopId,
	                           const std::string& slotId);
	static bool SetParameter(ShaderGraphData& graph, const std::string& node,
	                         const std::string& parameter, const std::string& value,
	                         std::string* error = nullptr);
	/// Reconciles declaration changes while retaining authored computation and layout identities.
	static void UpdateInterface(ShaderGraphData& graph, const ShaderAST& ast,
		const std::map<std::string, std::string>& symbolRenames = {},
		const std::map<std::string, std::string>& memberRenames = {});
};

} // namespace neurus
