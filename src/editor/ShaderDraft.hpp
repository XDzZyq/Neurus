#pragma once

#include "asset/data/shader/ShaderUnit.hpp"
#include "editor/events/ShaderEvents.hpp"

#include <memory>
#include <string>

namespace neurus {

/// History owns only the stage transition, never a pending compiler request.
struct ShaderStageTransition
{
	int uid = 0;
	ShaderType stage{};
	ShaderUnit before, after;
	bool portsChanged = false;
	bool noOp = false;
};

/// The transaction completes the final transition in place. Earlier transitions
/// keep the CPU sockets that subsequent topology operations addressed.
struct ShaderDraft
{
	PassShaderEditSource source;
	std::shared_ptr<ShaderStageTransition> transition;
	std::string origin;
	bool mergeable = true;
};

} // namespace neurus
