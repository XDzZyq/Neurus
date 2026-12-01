#pragma once

#include "asset/data/shader/ShaderStage.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace neurus {

struct ShaderUnit;

/// UI-to-Editor identity for stale-request checks and creation routing; never passed to controllers.
struct ShaderEditorTarget
{
	std::uint64_t projectEpoch = 0;
	int objectUid = 0;
	int graphUid = 0;
	std::string node;
	int shaderUid = 0; // Zero previews the owner's built-in shader.
	bool operator==(const ShaderEditorTarget&) const = default;
};

struct ShaderEditorStageView
{
	ShaderType stage;
	const ShaderUnit* unit = nullptr;
};

/// Borrowed for one main-thread refresh. Editor decides which owner and shader are active.
struct ShaderEditorView
{
	ShaderEditorTarget target;
	std::string label;
	std::vector<ShaderEditorStageView> stages;
	bool readOnly = true;
	bool canCreate = false;
	std::string error;
};

} // namespace neurus
