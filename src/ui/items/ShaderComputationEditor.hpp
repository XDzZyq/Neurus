#pragma once

#include "asset/data/shader/ShaderGraphData.hpp"
#include "editor/events/ShaderEvents.hpp"

#include <QWidget>

#include <vector>

class QComboBox;
class QLabel;
class QPushButton;
class QGraphicsItem;

namespace neurus {

class NodeEditor;
class ShaderComputationModel;
struct ShaderUnit;

/** @brief Typed computation editing; the UI never mutates the AST or graph snapshot. */
class ShaderComputationEditor final : public QWidget
{
	Q_OBJECT
public:
	explicit ShaderComputationEditor(QWidget* parent = nullptr);
	~ShaderComputationEditor() override;
	void SetDocument(const ShaderUnit& unit, const ShaderEditorTarget& target,
	                 ShaderType stage, int revision, bool readOnly, bool reset);
	void ClearDocument();
	void SetReadOnly(bool readOnly);
	void SelectFunction(const std::string& name);
	void SelectDeclaration(const std::string& identity);
	void Retranslate();
	void Restyle();
signals:
	void editRequested(const editor::intent::EditEditorShaderGraph& edit);
private:
	const ShaderGraphData::NodeType* SelectedNode() const;
	const ShaderGraphFunction* SelectedFunction() const;
	void SelectNode(const std::string& id);
	void RebuildGraph(bool resetLayout);
	void UpdateActions();
	void PopulateValue();
	void Submit(ShaderGraphEdit edit);
	void AddNode();
	void ShowAddMenu();
	void RebuildLoopZones();
	void AddLoopSlot();
	void RemoveLoopSlot();
	const ShaderGraphLoop* SelectedLoop() const;
	std::shared_ptr<const ShaderGraphData> m_document;
	ShaderEditorTarget m_target;
	ShaderType m_stage = ShaderType::VERTEX;
	int m_revision = -1;
	bool m_readOnly = true;
	bool m_updating = false;
	std::string m_selected;
	std::string m_error;
	NodeEditor* m_canvas = nullptr;
	ShaderComputationModel* m_graph = nullptr;
	QComboBox* m_functions = nullptr;
	QComboBox* m_parameter = nullptr;
	QComboBox* m_value = nullptr;
	QLabel* m_functionLabel = nullptr;
	QLabel* m_hint = nullptr;
	QLabel* m_selectionLabel = nullptr;
	QPushButton* m_apply = nullptr;
	QPushButton* m_add = nullptr;
	QPushButton* m_remove = nullptr;
	QPushButton* m_fit = nullptr;
	QPushButton* m_addSlot = nullptr;
	QPushButton* m_removeSlot = nullptr;
	QPushButton* m_removeZone = nullptr;
	std::vector<QGraphicsItem*> m_loopZones;
};

} // namespace neurus
