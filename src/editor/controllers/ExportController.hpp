#pragma once

#include "editor/controllers/Controllers.hpp"

namespace neurus {

/// Applies one export entry transition per edit through the operation sink.
class ExportController : public Controllers
{
public:
	void Init(ControllerContext& ctx) override;
};

} // namespace neurus
