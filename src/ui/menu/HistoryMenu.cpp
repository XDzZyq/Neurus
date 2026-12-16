#include "menu/HistoryMenu.hpp"

#include "ui/UIContext.hpp"
#include "ui/events/UIEvents.hpp"
#include "ui/utils/I18n.hpp"
#include "editor/operations/HistoryView.hpp"

#include <QAction>
#include <QKeySequence>

namespace neurus
{
HistoryMenu::HistoryMenu(Direction direction, QWidget* shortcutTarget, QWidget* parent)
	: UIMenu(direction == Direction::Undo ? N_("&Undo") : N_("&Redo"), parent), m_direction(direction)
{
	// The shortcut belongs to the window, so it works while the menu is closed.
	auto* shortcut = new QAction(shortcutTarget);
	if (direction == Direction::Undo)
	{
		shortcut->setShortcut(QKeySequence::Undo);
		connect(shortcut, &QAction::triggered, [] { UIEvents::instance().requestUndo(); });
	}
	else
	{
		shortcut->setShortcuts({QKeySequence::Redo, QKeySequence("Ctrl+Shift+Z")});
		connect(shortcut, &QAction::triggered, [] { UIEvents::instance().requestRedo(); });
	}
	shortcutTarget->addAction(shortcut);
	connect(this, &QMenu::aboutToShow, this, &HistoryMenu::Populate);
}

void HistoryMenu::Refresh(const UIContext& ctx)
{
	if (!ctx.history) return;
	m_labels.clear();
	const auto& labels = m_direction == Direction::Undo ? ctx.history->undo : ctx.history->redo;
	for (const auto& label : labels)
		m_labels.push_back(QString::fromStdString(label));
	menuAction()->setEnabled(!m_labels.isEmpty());
}

void HistoryMenu::Populate()
{
	clear();
	if (m_direction == Direction::Undo)
	{
		for (auto it = m_labels.crbegin(); it != m_labels.crend(); ++it)
		{
			auto* item = addAction(*it);
			item->setEnabled(false);
		}
	}
	else
	{
		for (const auto& label : m_labels)
		{
			auto* item = addAction(label);
			item->setEnabled(false);
		}
	}
}
} // namespace neurus
