#pragma once

#include "asset/data/shader/ShaderAst.hpp"
#include "editor/events/ShaderEvents.hpp"

#include <QWidget>

#include <string>
#include <vector>

class QComboBox;
class QLabel;
class QPushButton;
class QTreeWidget;

namespace neurus {

class CodeEditor;
class NodeEditor;
class ShaderExpressionModel;

/// A structure tree or expression canvas backed by a borrowed shader revision.
/// Inspector drafts stay local until Apply emits one Editor operation.
class ShaderAstEditor final : public QWidget
{
	Q_OBJECT

public:
	enum class View { Structure, Graph };
	explicit ShaderAstEditor(View view, QWidget* parent = nullptr);
	~ShaderAstEditor() override;
	void SetDocument(const ShaderAstDocument& document, const ShaderEditorTarget& target,
	                 ShaderType stage, int revision, bool readOnly, bool reset);
	void SetReadOnly(bool readOnly);
	void Retranslate();
	void Restyle();

signals:
	void editRequested(const editor::intent::EditEditorShaderAst& edit);

private:
	const ShaderAstNode* FindNode(const std::string& id) const;
	const ShaderAstNode* SelectedNode() const;
	void SelectNode(const std::string& id);
	void RebuildTree(bool reset);
	void RebuildGraph(bool resetLayout);
	void UpdateActions();
	void Submit(ShaderAstEditKind kind, const std::string& node, const std::string& source = {},
	            const std::string& sourceNode = {}, std::size_t input = 0);
	void AddNode();
	std::string AppendParent() const;

	View m_view;
	std::vector<ShaderAstNode> m_nodes;
	std::shared_ptr<const ShaderGraph> m_documentGraph;
	ShaderEditorTarget m_target;
	ShaderType m_stage = ShaderType::VERTEX;
	int m_revision = -1;
	bool m_readOnly = true;
	bool m_parseValid = false;
	std::string m_selected;
	QTreeWidget* m_tree = nullptr;
	NodeEditor* m_canvas = nullptr;
	ShaderExpressionModel* m_graph = nullptr;
	QComboBox* m_functions = nullptr;
	QLabel* m_functionLabel = nullptr;
	QLabel* m_hint = nullptr;
	QLabel* m_selectionLabel = nullptr;
	CodeEditor* m_source = nullptr;
	QPushButton* m_apply = nullptr;
	QPushButton* m_add = nullptr;
	QPushButton* m_remove = nullptr;
	QPushButton* m_fit = nullptr;
};

} // namespace neurus
