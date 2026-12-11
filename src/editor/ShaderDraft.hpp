#pragma once

#include "asset/data/shader/ShaderUnit.hpp"
#include "editor/events/ShaderEvents.hpp"

#include <optional>

namespace neurus {

/// Domain-owned completion record for a deferred shader edit. History consumes
/// its snapshots; the coordinator never holds or inspects an operation.
struct ShaderDraft
{
	int uid = 0;
	ShaderType stage{};
	ShaderUnit before, after;
	std::optional<PassShaderEditSource> source;
	bool portsChanged = false;
	bool noOp = false;
};

} // namespace neurus
