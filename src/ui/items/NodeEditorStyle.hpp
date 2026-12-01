#pragma once

#include <QtNodes/internal/Definitions.hpp>

class QWidget;
class QColor;
class QString;
namespace QtNodes { class BasicGraphicsScene; }

namespace neurus::node_editor_style {

/** Optional QIcon supplied by a canvas model for the card's header. */
inline constexpr auto HEADER_ICON_ROLE = static_cast<QtNodes::NodeRole>(0x100);

/** Install painters that use the owning widget's QSS properties. */
void InstallPainters(QtNodes::BasicGraphicsScene& scene, const QWidget& theme);

/** Shared by sockets, wires and the in-progress connection preview. */
QColor DataTypeColor(const QWidget& theme, const QString& type);

} // namespace neurus::node_editor_style
