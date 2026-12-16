#pragma once

#include <QMenu>

#include <utility>
#include <vector>

class QAction;

namespace neurus
{
struct UIContext;

/** @brief Refreshable, translatable menu backed by a frame-scoped UIContext. */
class UIMenu : public QMenu
{
	Q_OBJECT
public:
	explicit UIMenu(const char* titleKey, QWidget* parent = nullptr);
	~UIMenu() override = default;
	virtual void Refresh(const UIContext& ctx);
	virtual void Retranslate();
	QAction* AddTranslatedAction(const char* key);

private:
	const char* m_titleKey;
	std::vector<std::pair<QAction*, const char*>> m_actions;
};
} // namespace neurus
