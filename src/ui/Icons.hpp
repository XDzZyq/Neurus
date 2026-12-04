#pragma once

#include <QIcon>
#include <string>

namespace neurus
{

/**
 * @brief Stateless factories for palette-aware SVG icons.
 *
 * Each QIcon owns its rendering engine. Engines tint against Qt's current
 * palette when painted, so existing icons follow a theme switch without a
 * process-wide registry, cache, or invalidation pass.
 */
class Icons
{
public:
	Icons() = delete;

	/// @brief Retained for existing startup callers; factories require no initialization.
	static void Initialize() {}

	/// @brief Creates an icon by resource name, for example scene:mesh.
	static QIcon GetIcon(const std::string& name);
	/// @brief Creates an icon with separate checked and unchecked SVGs.
	static QIcon GetIconPair(const std::string& name_on, const std::string& name_off);
	/// @brief Returns the type icon for a scene object GOType.
	static QIcon ObjectIcon(int goType);
};

} // namespace neurus
