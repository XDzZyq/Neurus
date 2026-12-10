#pragma once

#include "plugin/PluginCatalog.hpp"
#include <QWidget>

class QTreeWidget;
class QPlainTextEdit;
class QPushButton;
class QLabel;

namespace neurus
{
/** Preferences page displaying immutable plugin state and emitting lifecycle requests. */
class PluginPreferences final : public QWidget
{
	Q_OBJECT
public:
	explicit PluginPreferences(QWidget* parent = nullptr);
	void Refresh(const plugin::CatalogSnapshot& catalog);
	void SetActivity(bool busy, const QString& report);
	void Retranslate();
signals:
	void actionRequested(const QString& action, const QString& nameSpace, const QString& path);
private:
	void UpdateSelection();
	void Request(const QString& action);
	const plugin::PluginDescriptor* Selected() const;
	plugin::CatalogSnapshot m_catalog;
	bool m_busy = false;
	QTreeWidget* m_plugins;
	QPlainTextEdit* m_details;
	QLabel* m_status;
	QPushButton* m_installZip;
	QPushButton* m_installFolder;
	QPushButton* m_enable;
	QPushButton* m_disable;
	QPushButton* m_update;
	QPushButton* m_uninstall;
	QPushButton* m_validate;
	QPushButton* m_config;
	QPushButton* m_sync;
};
}
