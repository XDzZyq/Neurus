#pragma once

#include "editor/operations/Operation.hpp"

namespace neurus {

/// Graph edits are atomic when their enclosing request is rejected.
class GraphOperation : public Operation
{
public:
	FailurePolicy OnFailure() const override { return FailurePolicy::Rollback; }
};

} // namespace neurus
