#pragma once

#include "ui/panels/UIPanel.hpp"
#include "editor/events/GraphEvents.hpp"

#include <optional>

class QLabel;
class QPushButton;

namespace neurus {

class NodeEditor;
class RenderGraphCanvasModel;
struct RenderGraphView;

/** Presents the authored scene render graph and its document creation action. */
class ShaderGraphEditor final : public UIPanel
{
	Q_OBJECT
public:
	static constexpr PanelType kType = PanelType::NodeEditor;
	explicit ShaderGraphEditor(QWidget* parent = nullptr);
	void Refresh(const UIContext& context) override;
	void Retranslate() override;

signals:
	void createRequested(const neurus::GraphDocumentCreateRequested& request);
	void nodeMoveRequested(const neurus::RenderGraphNodeMoveRequested& request);
	void connectionRequested(const neurus::GraphDocumentConnectionRequested& request);
	void aliasRequested(const neurus::GraphDocumentAliasRequested& request);
	void selectionRequested(const neurus::GraphDocumentSelectionRequested& request);

private:
	GraphDocumentTarget DocumentTarget() const;
	std::optional<std::uint64_t> m_projectEpoch;
	std::optional<int> m_graphUid;
	std::uint64_t m_revision = 0;
	bool m_retranslate = false;
	RenderGraphCanvasModel* m_model;
	NodeEditor* m_canvas;
	QPushButton* m_create;
	QLabel* m_diagnostics;
};

} // namespace neurus
