#include "ui/panels/PluginPreferences.hpp"
#include "ui/utils/I18n.hpp"

#include <QDesktopServices>
#include <QFileDialog>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>

namespace neurus
{
PluginPreferences::PluginPreferences(QWidget* parent) : QWidget(parent)
{
	setObjectName("preferencesPlugins");
	auto* layout = new QVBoxLayout(this);
	m_plugins = new QTreeWidget(this);
	m_plugins->setObjectName("pluginList");
	m_plugins->setRootIsDecorated(false);
	m_plugins->setColumnCount(4);
	m_plugins->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
	layout->addWidget(m_plugins, 2);
	auto* actions = new QGridLayout;
	layout->addLayout(actions);
	int index = 0;
	for (auto** button : {&m_installZip, &m_installFolder, &m_enable, &m_disable,
	                     &m_update, &m_uninstall, &m_validate, &m_config, &m_sync})
	{
		*button = new QPushButton(this);
		(*button)->setAutoDefault(false);
		actions->addWidget(*button, index / 3, index % 3);
		++index;
	}
	m_enable->setObjectName("pluginEnable");
	m_disable->setObjectName("pluginDisable");
	m_status = new QLabel(this);
	m_status->setWordWrap(true);
	layout->addWidget(m_status);
	m_details = new QPlainTextEdit(this);
	m_details->setReadOnly(true);
	m_details->setObjectName("pluginDetails");
	layout->addWidget(m_details, 1);
	connect(m_plugins, &QTreeWidget::itemSelectionChanged, this, [this] {
		UpdateSelection();
		if (const auto* selected = Selected())
		{
			auto& i18n = I18n::instance();
			m_details->setPlainText(QString::fromStdString(selected->nameSpace + " " + selected->version + "\n")
				+ i18n.translate("Current session") + ": "
				+ i18n.translate(selected->activeEnabled ? "Enabled" : "Disabled") + "\n"
				+ i18n.translate("Requested state") + ": "
				+ i18n.translate(selected->desiredEnabled ? "Enabled" : "Disabled") + "\n"
				+ QString::fromStdString(selected->diagnostic));
		}
	});
	connect(m_installZip, &QPushButton::clicked, this, [this] { Request("install_zip"); });
	connect(m_installFolder, &QPushButton::clicked, this, [this] { Request("install_folder"); });
	connect(m_enable, &QPushButton::clicked, this, [this] { Request("enable"); });
	connect(m_disable, &QPushButton::clicked, this, [this] { Request("disable"); });
	auto* updateMenu = new QMenu(m_update);
	updateMenu->addAction(QString(), this, [this] { Request("update_zip"); });
	updateMenu->addAction(QString(), this, [this] { Request("update_folder"); });
	m_update->setMenu(updateMenu);
	connect(m_uninstall, &QPushButton::clicked, this, [this] { Request("uninstall"); });
	connect(m_validate, &QPushButton::clicked, this, [this] { Request("validate"); });
	connect(m_sync, &QPushButton::clicked, this, [this] { Request("sync"); });
	connect(m_config, &QPushButton::clicked, this, [this] {
		if (const auto* selected = Selected())
			QDesktopServices::openUrl(QUrl::fromLocalFile(QString::fromStdString(selected->configPath.generic_string())));
	});
	Retranslate();
	UpdateSelection();
}

const plugin::PluginDescriptor* PluginPreferences::Selected() const
{
	const auto* item = m_plugins->currentItem();
	if (!item) return nullptr;
	const auto name = item->data(0, Qt::UserRole).toString().toStdString();
	for (const auto& plugin : m_catalog.plugins) if (plugin.nameSpace == name) return &plugin;
	return nullptr;
}

void PluginPreferences::Refresh(const plugin::CatalogSnapshot& catalog)
{
	const auto* selected = Selected();
	const std::string selectedName = selected ? selected->nameSpace : std::string{};
	m_catalog = catalog;
	if (!m_busy) m_status->setText(QString::fromStdString(catalog.diagnostic));
	QSignalBlocker blocker(m_plugins);
	m_plugins->clear();
	auto& i18n = I18n::instance();
	for (const auto& plugin : m_catalog.plugins)
	{
		QString state = plugin.activeEnabled ? i18n.translate("Enabled") : i18n.translate("Disabled");
		if (plugin.pendingRestart) state = i18n.translate("Restart required");
		if (!plugin.diagnostic.empty()) state = i18n.translate("Unavailable");
		auto* item = new QTreeWidgetItem(m_plugins, {QString::fromStdString(plugin.displayName),
			QString::fromStdString(plugin.version), state, QString::fromStdString(plugin.nameSpace)});
		item->setData(0, Qt::UserRole, QString::fromStdString(plugin.nameSpace));
		if (plugin.nameSpace == selectedName) m_plugins->setCurrentItem(item);
	}
	UpdateSelection();
}

void PluginPreferences::SetActivity(bool busy, const QString& report)
{
	m_busy = busy;
	m_status->setText(busy ? I18n::instance().translate("Plugin operation in progress...")
	                      : QString::fromStdString(m_catalog.diagnostic));
	if (!report.isEmpty()) m_details->setPlainText(report);
	for (auto* button : {m_installZip, m_installFolder, m_sync}) button->setEnabled(!busy);
	UpdateSelection();
}

void PluginPreferences::UpdateSelection()
{
	const auto* selected = Selected();
	for (auto* button : {m_enable, m_disable, m_update, m_uninstall, m_validate, m_config})
		button->setEnabled(!m_busy && selected);
	if (!selected) return;
	m_enable->setEnabled(!m_busy && !selected->desiredEnabled);
	m_disable->setEnabled(!m_busy && selected->desiredEnabled);
}

void PluginPreferences::Request(const QString& action)
{
	if (m_busy) return;
	const auto* selected = Selected();
	QString name = selected ? QString::fromStdString(selected->nameSpace) : QString{};
	QString path;
	QString operation = action;
	if (action == "install_zip" || action == "update_zip")
		path = QFileDialog::getOpenFileName(this, I18n::instance().translate("Plugin package"), {}, "ZIP (*.zip)");
	else if (action == "install_folder" || action == "update_folder")
		path = QFileDialog::getExistingDirectory(this, I18n::instance().translate("Plugin folder"));
	if (action.startsWith("install_") || action.startsWith("update_"))
	{
		if (path.isEmpty()) return;
		if (action.startsWith("install_")) operation = "install";
		else operation = "update";
	}
	if (action == "validate" && selected) path = QString::fromStdString(selected->packageRoot.generic_string());
	emit actionRequested(operation, name, path);
}

void PluginPreferences::Retranslate()
{
	auto& i18n = I18n::instance();
	m_plugins->setHeaderLabels({i18n.translate("Name"), i18n.translate("Version"),
		i18n.translate("Status"), i18n.translate("Namespace")});
	m_installZip->setText(i18n.translate("Install ZIP..."));
	m_installFolder->setText(i18n.translate("Install Folder..."));
	m_enable->setText(i18n.translate("Enable"));
	m_disable->setText(i18n.translate("Disable"));
	m_update->setText(i18n.translate("Update..."));
	m_update->menu()->actions()[0]->setText(i18n.translate("Plugin package"));
	m_update->menu()->actions()[1]->setText(i18n.translate("Plugin folder"));
	m_uninstall->setText(i18n.translate("Uninstall"));
	m_validate->setText(i18n.translate("Validate"));
	m_config->setText(i18n.translate("Open Configuration"));
	m_sync->setText(i18n.translate("Sync Dependencies"));
}
}
