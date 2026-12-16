#include "panels/PluginPreferences.hpp"
#include "items/PluginRow.hpp"
#include "ui/Icons.hpp"
#include "ui/UIContext.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "core/Log.hpp"

#include <QDesktopServices>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QScrollArea>
#include <QUrl>
#include <QVBoxLayout>

namespace neurus
{
PluginPreferences::PluginPreferences(QWidget* parent) : QWidget(parent)
{
	setObjectName("preferencesPlugins");
	auto* layout = new QVBoxLayout(this);
	layout->setContentsMargins(UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN,
		UiMetrics::PANEL_MARGIN, UiMetrics::PANEL_MARGIN);
	auto* actions = new QHBoxLayout;
	m_installZip = new QPushButton(this);
	m_installZip->setObjectName(QStringLiteral("pluginInstallZip"));
	m_installZip->setIcon(Icons::GetIcon("general:download"));
	m_installFolder = new QPushButton(this);
	m_installFolder->setObjectName(QStringLiteral("pluginInstallFolder"));
	m_validateAll = new QPushButton(this);
	m_validateAll->setObjectName(QStringLiteral("pluginValidateAll"));
	m_syncAll = new QPushButton(this);
	m_syncAll->setObjectName(QStringLiteral("pluginSyncAll"));
	for (auto* button : {m_installZip, m_installFolder, m_validateAll, m_syncAll})
	{
		button->setAutoDefault(false);
		button->setMinimumWidth(140);
	}
	actions->addWidget(m_installZip);
	actions->addWidget(m_installFolder);
	actions->addStretch(1);
	actions->addWidget(m_validateAll);
	actions->addWidget(m_syncAll);
	m_status = new QLabel(this);
	m_status->setObjectName(QStringLiteral("pluginStatus"));
	m_status->setProperty("themeRole", "muted");
	layout->addWidget(m_status);
	auto* headings = new QWidget(this);
	auto* headingLayout = new QHBoxLayout(headings);
	headingLayout->setContentsMargins(6, 0, 6, 0);
	headingLayout->setSpacing(8);
	m_headingName = new QLabel(headings);
	m_headingProvider = new QLabel(headings);
	m_headingVersion = new QLabel(headings);
	m_headingName->setFixedWidth(125);
	m_headingProvider->setFixedWidth(85);
	m_headingVersion->setFixedWidth(70);
	for (QLabel* label : {m_headingName, m_headingProvider, m_headingVersion})
	{
		label->setProperty("themeRole", "muted");
		headingLayout->addWidget(label);
	}
	headingLayout->addStretch(1);
	headingLayout->addSpacing(34);
	headingLayout->addSpacing(34);
	headingLayout->addSpacing(44);
	headingLayout->addSpacing(34);
	layout->addWidget(headings);
	m_scrollArea = new QScrollArea(this);
	m_scrollArea->setObjectName(QStringLiteral("pluginList"));
	m_scrollArea->setWidgetResizable(true);
	m_scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
	m_container = new QWidget;
	m_container->setBackgroundRole(QPalette::Base);
	m_container->setAutoFillBackground(true);
	m_listLayout = new QVBoxLayout(m_container);
	m_listLayout->setContentsMargins(0, 0, 0, 0);
	m_listLayout->setSpacing(0);
	m_listLayout->setAlignment(Qt::AlignTop);
	m_empty = new QLabel(m_container);
	m_empty->setAlignment(Qt::AlignCenter);
	m_empty->setProperty("themeRole", "muted");
	m_listLayout->addWidget(m_empty);
	m_scrollArea->setWidget(m_container);
	layout->addWidget(m_scrollArea, 1);
	layout->addLayout(actions);
	connect(m_installZip, &QPushButton::clicked, this, [this] { Request("install_zip"); });
	connect(m_installFolder, &QPushButton::clicked, this, [this] { Request("install_folder"); });
	connect(m_validateAll, &QPushButton::clicked, this, [this] { Request("validate_all"); });
	connect(m_syncAll, &QPushButton::clicked, this, [this] { Request("sync"); });
	Retranslate();
}

const plugin::PluginDescriptor* PluginPreferences::Find(const std::string& nameSpace) const
{
	for (const auto& plugin : m_catalog.plugins)
		if (plugin.nameSpace == nameSpace) return &plugin;
	return nullptr;
}

void PluginPreferences::EnsureRowPool(std::size_t needed)
{
	while (m_rowPool.size() < needed)
	{
		auto* row = new PluginRow(m_container);
		connect(row, &PluginRow::actionRequested, this, &PluginPreferences::ForwardRowAction);
		m_listLayout->addWidget(row);
		m_rowPool.push_back(row);
	}
	for (std::size_t i = needed; i < m_rowPool.size(); ++i)
		m_rowPool[i]->hide();
}

void PluginPreferences::Refresh(const UIContext& ctx)
{
	const bool catalogChanged = ctx.plugins && (!m_hasCatalog ||
		ctx.plugins->generation != m_catalog.generation || ctx.plugins->diagnostic != m_catalog.diagnostic);
	if (catalogChanged) { m_catalog = *ctx.plugins; m_hasCatalog = true; }
	if (m_busy != ctx.pluginBusy || catalogChanged)
	{
		m_busy = ctx.pluginBusy;
		m_status->setText(m_busy ? I18n::instance().translate("Plugin operation in progress...") : QString());
		m_status->setVisible(m_busy);
		for (auto* button : {m_installZip, m_installFolder, m_validateAll, m_syncAll})
			button->setEnabled(!m_busy);
		EnsureRowPool(m_catalog.plugins.size());
		for (std::size_t i = 0; i < m_catalog.plugins.size(); ++i)
		{
			m_rowPool[i]->Bind(m_catalog.plugins[i], m_busy);
			m_rowPool[i]->show();
		}
		m_empty->setVisible(m_catalog.plugins.empty());
	}
}

void PluginPreferences::ForwardRowAction(const std::string& action,
	                                     const std::string& nameSpace)
{
	if (action == "config")
	{
		if (const auto* descriptor = Find(nameSpace))
		{
			const QUrl url = QUrl::fromLocalFile(QString::fromStdString(descriptor->configPath.generic_string()));
			if (!QDesktopServices::openUrl(url))
				NEURUS_ERR("[Plugins] Could not open configuration for " << nameSpace);
		}
		return;
	}
	Request(action, nameSpace);
}

void PluginPreferences::Request(const std::string& action, const std::string& nameSpace)
{
	if (m_busy) return;
	QString path;
	std::string operation = action;
	if (action == "install_zip")
		path = QFileDialog::getOpenFileName(this, I18n::instance().translate("Plugin package"), {}, "ZIP (*.zip)");
	else if (action == "install_folder")
		path = QFileDialog::getExistingDirectory(this, I18n::instance().translate("Plugin folder"));
	if (action.starts_with("install_"))
	{
		if (path.isEmpty()) return;
		operation = "install";
	}
	emit actionRequested(operation, nameSpace, path.toStdString(), 0);
}

void PluginPreferences::Retranslate()
{
	auto& i18n = I18n::instance();
	m_headingName->setText(i18n.translate("Name"));
	m_headingProvider->setText(i18n.translate("Provider"));
	m_headingVersion->setText(i18n.translate("Version"));
	m_installZip->setText(i18n.translate("Install ZIP..."));
	m_installFolder->setText(i18n.translate("Install Folder..."));
	m_validateAll->setText(i18n.translate("Validate All"));
	m_syncAll->setText(i18n.translate("Sync All"));
	m_empty->setText(i18n.translate("No plugins installed"));
	for (auto* row : m_rowPool) row->Retranslate();
}
}
