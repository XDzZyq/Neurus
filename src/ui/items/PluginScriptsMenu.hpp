#pragma once

#include "plugin/PluginCatalog.hpp"

#include <QMenu>

#include <cstdint>
#include <string>

namespace neurus
{

/** @brief Presents enabled script contributions without owning application state. */
class PluginScriptsMenu final : public QMenu
{
	Q_OBJECT
public:
	explicit PluginScriptsMenu(QWidget* parent = nullptr);
	void Refresh(const plugin::CatalogSnapshot* catalog);

signals:
	void actionRequested(const std::string& action, const std::string& nameSpace,
	                     const std::string& value, std::uint64_t generation);

private:
	void Populate();
	plugin::CatalogSnapshot m_catalog;
	bool m_hasCatalog = false;
};

} // namespace neurus
