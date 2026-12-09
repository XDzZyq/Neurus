#pragma once

namespace neurus {
class ShaderGraphData;

/// Assign initial coordinates once, after AST import has completed the graph.
void InitializeShaderGraphLayout(ShaderGraphData& graph);
} // namespace neurus
