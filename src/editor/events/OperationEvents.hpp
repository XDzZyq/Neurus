#pragma once

#include <string>

namespace neurus {

namespace editor::event {

/// A synchronous request failed. An enclosing group retains its first error.
struct OperationRejected
{
	std::string error;
};

} // namespace editor::event

namespace editor::intent {

/** @brief Emitted when the user requests undo (Edit -> Undo / Ctrl+Z). */
struct Undo {};

/** @brief Emitted when the user requests redo (Edit -> Redo / Ctrl+Shift+Z). */
struct Redo {};

} // namespace editor::intent

} // namespace neurus
