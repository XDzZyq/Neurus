/**
 * @file ShaderEditorPanel.hpp
 * @brief Shader Editor dock panel -- Struct mode + Code mode.
 *
 * Provides a tree-based Struct Editor for editing mesh and render-graph GLSL shaders.
 * A QStackedWidget switches between Code Editor and Struct Editor views.
 */
#pragma once

#include "UIPanel.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ShaderEvents.hpp"

#include <string>

class QComboBox;
class QLabel;
class QModelIndex;
class QPushButton;
class QStackedWidget;
class QTreeView;
class QWidget;

namespace neurus { class CodeEditor; class ObjectID; class ShaderFieldDelegate; class ShaderStructModel; struct ShaderUnit; }

namespace neurus
{

class ShaderEditorPanel : public UIPanel
{
	Q_OBJECT

public:
	static constexpr PanelType kType = PanelType::ShaderEditor;

	explicit ShaderEditorPanel(QWidget* parent = nullptr);
	~ShaderEditorPanel() override;

	ShaderEditorPanel(const ShaderEditorPanel&) = delete;
	ShaderEditorPanel& operator=(const ShaderEditorPanel&) = delete;

	void Refresh(const UIContext& ctx) override;

	/** @brief Re-applies toolbar labels / buttons in the active language. */
	void Retranslate() override;
	void Restyle() override;

signals:
	void shaderCreateRequested(const editor::intent::CreateEditorShader& e);
	void compileRequested(const editor::intent::CompileEditorShader& e);
	void codeEdited(const editor::intent::SetEditorShaderCode& e);
	void structEdited(const editor::intent::SetEditorShaderField& e);
	void fieldAdded(const editor::intent::AddEditorShaderField& e);
	void editBegin(const editor::intent::BeginEditorShaderEdit& e);
	void editEnd(const editor::intent::EndEditorShaderEdit& e);

private:
	/** @brief Populates the struct tree model and code editor from a ShaderUnit. */
	void FinishCodeGesture();
	void BeginCodeGesture();
	void populateSections(const ShaderUnit* shaderUnit, bool objectChanged);

	/** @brief Emits fieldAdded for the section/struct-def row whose "+" was clicked. */
	void handleAddClick(const QModelIndex& index);

	/** @brief Shows the "Create Shader" button for objects without a shader. */
	void setShowCreateButton(bool show);

	/** @brief Shows the "No object selected" message. */
	void setShowEmptyState(bool show);

	// --- Top toolbar ---
	QLabel*       m_modeLabel    = nullptr;  // "Mode:"
	QComboBox*    m_modeCombo    = nullptr;  // "Code" | "Structure"
	QLabel*       m_stageLabel   = nullptr;  // "Stage:"
	QComboBox*    m_stageCombo   = nullptr;  // VERTEX | FRAGMENT
	QPushButton*  m_compileBtn   = nullptr;
	QPushButton*  m_saveBtn      = nullptr;

	// --- Content stack ---
	QStackedWidget* m_contentStack = nullptr;

	// --- Code Editor (Page 0) ---
	CodeEditor* m_codeEditor = nullptr;

	// --- Struct Editor (Page 1) ---
	QTreeView* m_treeView = nullptr;
	ShaderStructModel* m_model = nullptr;
	ShaderFieldDelegate* m_delegate = nullptr;
	QPushButton* m_removeBtn = nullptr;

	// --- Empty state / create button ---
	QLabel*      m_emptyLabel = nullptr;
	QPushButton* m_createBtn  = nullptr;

	// --- State ---
	ShaderEditorTarget m_target;
	ShaderEditorTarget m_editTarget;
	ShaderType m_editStage = ShaderType::VERTEX;
	bool m_codeGesture = false;
	bool m_readOnly = true;
	bool m_refreshStage = false;
	QLabel* m_targetLabel = nullptr;
	QLabel* m_diagnostics = nullptr;
	int  m_cachedStageType      = 0;   // 0=VERTEX, 1=FRAGMENT
	int  m_cachedShaderVersion  = -1;  // ShaderUnit::m_version; -1 = no shader
	bool m_showingCreateButton  = false;
	bool m_showingEmptyState    = false;
};

} // namespace neurus
