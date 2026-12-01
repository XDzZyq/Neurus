#pragma once

#include <string>

namespace neurus {

namespace editor::intent {

/** @brief Emitted when a new project is requested (Ctrl+N). */
struct NewProject {};

/** @brief Emitted when an existing project file should be opened (Ctrl+O). */
struct OpenProject { std::string path; };

/** @brief Emitted when the current project should be saved (Ctrl+S). */
struct SaveProject {};

/** @brief Emitted when the current project should be saved to a new path (Ctrl+Shift+S). */
struct SaveProjectAs { std::string path; };

} // namespace editor::intent

} // namespace neurus
