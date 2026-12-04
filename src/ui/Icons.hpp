#pragma once

#include <QColor>
#include <QIcon>
#include <string>

namespace neurus
{

/**
 * @brief Stateless factories for palette-aware SVG icons.
 *
 * Each QIcon owns its rendering engine. Engines tint against Qt's current
 * palette when painted and retain their last tinted pixmap. Existing icons
 * follow a theme switch without a process-wide registry or invalidation pass.
 */
class Icons
{
public:
	Icons() = delete;

	/// @brief Retained for existing startup callers; factories require no initialization.
	static void Initialize() {}

	/// @brief Creates an icon by resource name, for example scene:mesh.
	static QIcon GetIcon(const std::string& name);
	/// @brief Creates checked/unchecked SVGs, optionally tinted explicitly for a transition.
	static QIcon GetIconPair(const std::string& name_on, const std::string& name_off,
	                        const QColor& color = QColor());
	/// @brief Returns the type icon for a scene object GOType.
	static QIcon ObjectIcon(int goType);
};

} // namespace neurus
