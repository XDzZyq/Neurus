#pragma once

#include <cstdint>

namespace neurus {

/// Materialize the built-in graph displayed when the user requested an editable copy.
struct GraphDocumentCreateRequested
{
	std::uint64_t projectEpoch;
};

} // namespace neurus
