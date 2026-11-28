#pragma once

#include "editor/ShaderEditorView.hpp"

namespace neurus {

struct ControllerContext;
class ShaderData;

/// Resolves the captured owner, including its built-in shader when shaderUid is zero.
const ShaderData* ResolveShaderTarget(const ControllerContext& ctx, const ShaderEditorTarget& target);

/// Resolves the current selection into stages borrowed for this main-thread refresh.
ShaderEditorView ResolveActiveShaderTarget(const ControllerContext& ctx, std::uint64_t projectEpoch);

} // namespace neurus
