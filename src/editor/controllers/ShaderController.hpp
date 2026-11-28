#pragma once

#include "editor/controllers/Controllers.hpp"

namespace neurus {

/// Stateless shader lifecycle handlers; mutable draft state belongs to Editor.
class ShaderController : public Controllers
{
public:
	void Init(ControllerContext& ctx) override;
};

} // namespace neurus
