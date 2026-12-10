#include "items/PluginScriptsMenu.hpp"

#include <QAction>

namespace neurus
{

PluginScriptsMenu::PluginScriptsMenu(QWidget* parent) : QMenu(parent)
{
	setObjectName(QStringLiteral("pluginScriptsMenu"));
	connect(this, &QMenu::aboutToShow, this, &PluginScriptsMenu::Populate);
}

void PluginScriptsMenu::Refresh(const plugin::CatalogSnapshot* catalog)
{
	if (!catalog) return;
	if (!m_hasCatalog || m_catalog.generation != catalog->generation
	    || m_catalog.diagnostic != catalog->diagnostic)
	{
		m_catalog = *catalog;
		m_hasCatalog = true;
	}
}

void PluginScriptsMenu::Populate()
{
	clear();
	for (const auto& plugin : m_catalog.plugins)
	{
		if (!plugin.activeEnabled) continue;
		QMenu* group = nullptr;
		for (const auto& contribution : plugin.contributions)
		{
			if (contribution.kind != plugin::ContributionKind::Script) continue;
			if (!group) group = addMenu(QString::fromStdString(plugin.nameSpace));
			auto* action = group->addAction(QString::fromStdString(contribution.label));
			connect(action, &QAction::triggered, this,
				[this, nameSpace = plugin.nameSpace, id = contribution.id,
				 generation = m_catalog.generation]
				{
					emit actionRequested("invoke_script", nameSpace, id, generation);
				});
		}
	}
}

} // namespace neurus
