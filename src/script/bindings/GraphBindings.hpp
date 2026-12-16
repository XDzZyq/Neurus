#pragma once

#include <optional>

#include <pybind11/pybind11.h>

namespace neurus::script {

struct ScriptView;

// Internal bridge for graph-owned proxy types; validation stays with their definitions.
std::optional<int> GraphExportUid(pybind11::handle resource, const ScriptView* view);

} // namespace neurus::script
