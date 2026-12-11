/**
 * @file ShaderEditorPanel.hpp
 * @brief Code, semantic declarations and computation graph views of one shader stage.
 */
#pragma once

#include "UIPanel.hpp"
#include "editor/events/SceneEvents.hpp"
#include "editor/events/ShaderEvents.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

class QButtonGroup;
class QLabel;
class QPushButton;
class QStackedWidget;
class QToolButton;
class QWidget;

namespace neurus { class CodeEditor; class ShaderStructureEditor; class ShaderComputationEditor; struct ShaderUnit; }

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
	void shaderGraphCreateRequested(const editor::intent::CreateEditorShaderGraph& e);
	void compileRequested(const editor::intent::CompileEditorShader& e);
	void codeEdited(const editor::intent::SetEditorShaderCode& e);
	void neuralCodeEdited(const editor::intent::SetNeuralCode& e);
	void neuralCompileRequested(const editor::intent::CompileNeuralCode& e);
	void graphEdited(const editor::intent::EditEditorShaderGraph& e);
	void structEdited(const editor::intent::SetEditorShaderField& e);
	void fieldAdded(const editor::intent::AddEditorShaderField& e);
	void fieldRemoved(const editor::intent::RemoveEditorShaderField& e);
	void editBegin(const editor::intent::BeginEditorShaderEdit& e);
	void editEnd(const editor::intent::EndEditorShaderEdit& e);

private:
	/** @brief Populates the struct tree model and code editor from a ShaderUnit. */
	void FinishCodeGesture();
	void BeginCodeGesture();
	void populateSections(const ShaderUnit* shaderUnit, bool objectChanged);
	void updateModePage();

	/** @brief Shows the "Create Shader" button for objects without a shader. */
	void setShowCreateButton(bool show);

	/** @brief Shows the "No object selected" message. */
	void setShowEmptyState(bool show);

	// --- Top toolbar ---
	QButtonGroup* m_modeGroup   = nullptr;
	QButtonGroup* m_stageGroup  = nullptr;
	std::array<QToolButton*, 3> m_modeButtons{};
	std::array<QToolButton*, 4> m_stageButtons{};
	QPushButton*  m_compileBtn   = nullptr;
	QPushButton*  m_saveBtn      = nullptr;

	// --- Content stack ---
	QStackedWidget* m_contentStack = nullptr;

	// --- Code Editor (Page 0) ---
	CodeEditor* m_codeEditor = nullptr;

	// --- Struct Editor (Page 1) ---
	ShaderStructureEditor* m_structureEditor = nullptr;

	// --- Expression Graph (Page 2) ---
	ShaderComputationEditor* m_graphEditor = nullptr;
	QWidget* m_createGraphPage = nullptr;
	QPushButton* m_createGraphBtn = nullptr;

	// --- Empty state / create button ---
	QLabel*      m_emptyLabel = nullptr;
	QPushButton* m_createBtn  = nullptr;
	QWidget*     m_blankSpace = nullptr;

	// --- State ---
	ShaderEditorTarget m_target;
	ShaderEditorTarget m_editTarget;
	ShaderType m_editStage = ShaderType::VERTEX;
	bool m_codeGesture = false;
	bool m_readOnly = true;
	bool m_hasGraph = false;
	bool m_neural = false;
	bool m_neuralCodeLoaded = false;
	std::uint64_t m_cachedNeuralRevision = 0;
	bool m_refreshStage = false;
	QLabel* m_diagnostics = nullptr;
	std::vector<ShaderType> m_displayedStages;
	int  m_cachedStageType      = 0;   // 0=VERTEX, 1=FRAGMENT
	int  m_cachedShaderVersion  = -1;  // ShaderUnit::m_version; -1 = no shader
	bool m_showingCreateButton  = false;
	bool m_showingEmptyState    = false;
};

} // namespace neurus
