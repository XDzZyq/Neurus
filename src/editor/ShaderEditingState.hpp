#pragma once

#include "editor/ShaderEditorView.hpp"
#include "asset/data/shader/ShaderUnit.hpp"

#include <map>
#include <optional>

namespace neurus {

class ShaderData;
struct ControllerContext;

/// Passive Editor-owned buffers; ShaderController owns their event-driven mutations.
struct ShaderEditingState
{
	using Key = std::pair<int, ShaderType>;
	struct Draft { ShaderUnit unit; int compiledVersion = -1; };
	struct Gesture { Key key; std::string before; };
	std::map<Key, Draft> drafts;
	std::optional<Gesture> gesture;
	int revision = 0;
	std::vector<std::pair<ShaderEditorTarget, std::string>> errors;
};

ShaderUnit& GetShaderEditorDraft(ShaderEditingState& state, const ShaderData& shader, ShaderType stage);
std::string GetShaderEditorError(const ShaderEditingState& state, const ShaderEditorTarget& target);
void SetShaderEditorError(ShaderEditingState& state, const ShaderEditorTarget& target, std::string error);
void FinishShaderEditing(const ControllerContext& ctx);

} // namespace neurus
