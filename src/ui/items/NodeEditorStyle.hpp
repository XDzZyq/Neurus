#pragma once

class QWidget;
namespace QtNodes { class BasicGraphicsScene; }

namespace neurus::node_editor_style {

/** Install painters that use the owning widget's QSS properties. */
void InstallPainters(QtNodes::BasicGraphicsScene& scene, const QWidget& theme);

} // namespace neurus::node_editor_style
