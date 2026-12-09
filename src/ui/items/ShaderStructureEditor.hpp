#pragma once

#include "editor/events/ShaderEvents.hpp"

#include <QWidget>

class QTreeView;
class QLabel;
class QPushButton;

namespace neurus {

class ShaderStructModel;
struct ShaderUnit;

/** @brief Semantic shader declarations; all mutations are submitted to Editor. */
class ShaderStructureEditor final : public QWidget
{
	Q_OBJECT
public:
	explicit ShaderStructureEditor(QWidget* parent = nullptr);
	void SetDocument(const ShaderUnit& unit, const ShaderEditorTarget& target,
	                 ShaderType stage, bool readOnly, bool reset);
	void ClearDocument();
	void SetReadOnly(bool readOnly);
	void Retranslate();
	void Restyle();

signals:
	void fieldEdited(const editor::intent::SetEditorShaderField& edit);
	void fieldAdded(const editor::intent::AddEditorShaderField& edit);
	void fieldRemoved(const editor::intent::RemoveEditorShaderField& edit);
	void functionRequested(const std::string& name);
	void declarationSelected(const std::string& identity);

private:
	void UpdateActions();
	ShaderStructModel* m_model = nullptr;
	QTreeView* m_tree = nullptr;
	QLabel* m_hint = nullptr;
	QPushButton* m_remove = nullptr;
	QPushButton* m_openGraph = nullptr;
	ShaderEditorTarget m_target;
	ShaderType m_stage = ShaderType::VERTEX;
	bool m_readOnly = true;
	bool m_valid = false;
};

} // namespace neurus
