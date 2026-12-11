#pragma once

#include "menu/UIMenu.hpp"

#include <QStringList>

namespace neurus
{
/** @brief Read-only undo or redo history entries, populated when opened. */
class HistoryMenu final : public UIMenu
{
	Q_OBJECT
public:
	enum class Direction { Undo, Redo };
	explicit HistoryMenu(Direction direction, QWidget* shortcutTarget, QWidget* parent = nullptr);
	void Refresh(const UIContext& ctx) override;

private:
	void Populate();
	Direction m_direction;
	QStringList m_labels;
};
} // namespace neurus
