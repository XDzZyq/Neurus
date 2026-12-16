#pragma once

#include "menu/UIMenu.hpp"
#include "plugin/PluginCatalog.hpp"

namespace neurus
{

/** @brief Presents enabled script contributions without owning application state. */
class PluginScriptsMenu final : public UIMenu
{
	Q_OBJECT
public:
	explicit PluginScriptsMenu(QWidget* parent = nullptr);
	void Refresh(const UIContext& ctx) override;

private:
	void Populate();
	plugin::CatalogSnapshot m_catalog;
	bool m_hasCatalog = false;
};

} // namespace neurus
