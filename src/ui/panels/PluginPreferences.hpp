#pragma once

#include "plugin/PluginCatalog.hpp"

#include <QWidget>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class QLabel;
class QPushButton;
class QScrollArea;
class QVBoxLayout;

namespace neurus
{
class PluginRow;
struct UIContext;

/** @brief Preferences page with pooled plugin rows and generic lifecycle requests. */
class PluginPreferences final : public QWidget
{
	Q_OBJECT
public:
	explicit PluginPreferences(QWidget* parent = nullptr);
	/** @brief Consumes the same per-frame context as the dock panels. */
	void Refresh(const UIContext& ctx);
	void Retranslate();
signals:
	void actionRequested(const std::string& action, const std::string& nameSpace,
	                     const std::string& value, std::uint64_t generation);
private:
	void EnsureRowPool(std::size_t needed);
	void Request(const std::string& action, const std::string& nameSpace = {});
	void ForwardRowAction(const std::string& action, const std::string& nameSpace);
	const plugin::PluginDescriptor* Find(const std::string& nameSpace) const;
	plugin::CatalogSnapshot m_catalog;
	bool m_hasCatalog = false;
	bool m_busy = false;
	QScrollArea* m_scrollArea = nullptr;
	QWidget* m_container = nullptr;
	QVBoxLayout* m_listLayout = nullptr;
	std::vector<PluginRow*> m_rowPool;
	QLabel* m_empty = nullptr;
	QLabel* m_headingName = nullptr;
	QLabel* m_headingProvider = nullptr;
	QLabel* m_headingVersion = nullptr;
	QLabel* m_status = nullptr;
	QPushButton* m_installZip = nullptr;
	QPushButton* m_installFolder = nullptr;
	QPushButton* m_validateAll = nullptr;
	QPushButton* m_syncAll = nullptr;
};
}
