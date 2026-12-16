#include "menu/UIMenu.hpp"

#include "ui/utils/I18n.hpp"

#include <QAction>

namespace neurus
{
UIMenu::UIMenu(const char* titleKey, QWidget* parent)
	: QMenu(parent), m_titleKey(titleKey)
{
	Retranslate();
}

void UIMenu::Retranslate()
{
	auto& i18n = I18n::instance();
	setTitle(i18n.translate(m_titleKey));
	for (const auto& [action, key] : m_actions)
		action->setText(i18n.translate(key));
}

void UIMenu::Refresh(const UIContext&) {}

QAction* UIMenu::AddTranslatedAction(const char* key)
{
	auto* action = addAction(I18n::instance().translate(key));
	m_actions.emplace_back(action, key);
	return action;
}
} // namespace neurus
