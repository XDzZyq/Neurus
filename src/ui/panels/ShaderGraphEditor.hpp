#pragma once
#include "plugin/PluginCatalog.hpp"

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
	void Restyle() override;

signals:
	void createRequested(const neurus::editor::intent::CreateGraphDocument& request);
	void nodeAddRequested(const neurus::editor::intent::AddGraphDocumentNode& request);
	void templateAddRequested(const neurus::editor::intent::AddGraphDocumentTemplate& request);
	void templateApplyRequested(const neurus::editor::intent::ApplyGraphDocumentTemplate& request);
	void nodeMoveRequested(const neurus::editor::intent::MoveGraphDocumentNode& request);
	void nodeResizeRequested(const neurus::editor::intent::ResizeGraphDocumentNode& request);
	void connectionRequested(const neurus::editor::intent::SetGraphDocumentConnection& request);
	void aliasRequested(const neurus::editor::intent::SetGraphDocumentAlias& request);
	void selectionRequested(const neurus::editor::intent::SelectGraphDocumentNode& request);

private:
	void ShowAddMenu();
	GraphDocumentTarget DocumentTarget() const;
	std::optional<std::uint64_t> m_projectEpoch;
	std::optional<int> m_graphUid;
	std::uint64_t m_revision = 0;
	plugin::CatalogSnapshot m_plugins;
	bool m_retranslate = false;
	RenderGraphCanvasModel* m_model;
	NodeEditor* m_canvas;
	QPushButton* m_create;
	QLabel* m_diagnostics;
};

} // namespace neurus
