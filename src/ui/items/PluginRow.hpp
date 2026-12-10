#pragma once

#include "plugin/PluginCatalog.hpp"

#include <QWidget>

#include <string>

class QLabel;
class QAbstractButton;
class QPaintEvent;
class QToolButton;

namespace neurus
{

/** @brief Reusable installed-plugin row; signals use its current binding. */
class PluginRow final : public QWidget
{
	Q_OBJECT
public:
	explicit PluginRow(QWidget* parent = nullptr);
	void Bind(const plugin::PluginDescriptor& descriptor, bool busy);
	void Retranslate();
	const std::string& NameSpace() const { return m_nameSpace; }

signals:
	void actionRequested(const std::string& action, const std::string& nameSpace);

protected:
	void paintEvent(QPaintEvent* event) override;

private:
	void UpdateStateTooltip();
	std::string m_nameSpace;
	std::string m_displayName;
	std::string m_version;
	std::string m_diagnostic;
	bool m_desiredEnabled = false;
	bool m_activeEnabled = false;
	bool m_pendingRestart = false;
	bool m_busy = false;
	QLabel* m_name = nullptr;
	QLabel* m_namespace = nullptr;
	QLabel* m_versionLabel = nullptr;
	QToolButton* m_update = nullptr;
	QToolButton* m_settings = nullptr;
	QAbstractButton* m_switch = nullptr;
	QToolButton* m_uninstall = nullptr;
};

} // namespace neurus
