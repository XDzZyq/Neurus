#pragma once

#include "editor/controllers/Controllers.hpp"
#include "asset/data/shader/ShaderStage.hpp"

#include <optional>
#include <string>

namespace neurus {

/// Edits pooled shaders; typing gesture state is private to event handlers.
class ShaderController : public Controllers
{
public:
	void Init(ControllerContext& ctx) override;

private:
	struct Gesture
	{
		int shaderUid;
		ShaderType stage;
		std::string before;
	};
	std::optional<Gesture> m_gesture;
	bool IsEditing(int shaderUid, ShaderType stage) const;
	void FinishEditing(const ControllerContext& ctx);
};

} // namespace neurus
