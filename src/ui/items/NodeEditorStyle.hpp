#pragma once

class QWidget;
class QColor;
class QString;
namespace QtNodes { class BasicGraphicsScene; }

namespace neurus::node_editor_style {

/** Install painters that use the owning widget's QSS properties. */
void InstallPainters(QtNodes::BasicGraphicsScene& scene, const QWidget& theme);

/** Shared by sockets, wires and the in-progress connection preview. */
QColor DataTypeColor(const QWidget& theme, const QString& type);

} // namespace neurus::node_editor_style
