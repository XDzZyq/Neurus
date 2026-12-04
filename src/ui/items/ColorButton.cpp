/**
 * @file ColorButton.cpp
 * @brief ColorButton implementation.
 */

#include "items/ColorButton.hpp"
#include "ui/utils/Theme.hpp"

#include <QColorDialog>
#include <QDialog>
#include <QEvent>
#include <QPainter>
#include <QStyle>
#include <QStyleOptionFocusRect>

#include <algorithm>
#include <cmath>

namespace neurus
{
namespace
{

double luminance(const QColor& color)
{
	const auto linear = [](double value) {
		return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
	};
	return 0.2126 * linear(color.redF()) + 0.7152 * linear(color.greenF())
		+ 0.0722 * linear(color.blueF());
}

double contrast(const QColor& first, const QColor& second)
{
	const double a = luminance(first);
	const double b = luminance(second);
	return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

} // namespace

ColorButton::ColorButton(bool withAlpha, QWidget* parent)
	: QPushButton(parent)
	, m_color(ColorsFor(ThemePalette(false)).base)
	, m_withAlpha(withAlpha)
{
	setFlat(true);
	setAutoFillBackground(true);
	setFixedHeight(20);
	setMinimumWidth(48);
	setCursor(Qt::PointingHandCursor);
	UpdateSwatch();

	QObject::connect(this, &QPushButton::clicked, this, &ColorButton::PickColor);
}

void ColorButton::setColor(const QColor& c)
{
	if (c == m_color)
		return;
	m_color = c;
	UpdateSwatch();
}

void ColorButton::UpdateSwatch()
{
	const QColor opaque(m_color.red(), m_color.green(), m_color.blue());
	setToolTip(m_withAlpha ? m_color.name(QColor::HexArgb) : opaque.name());
	update();
}

void ColorButton::changeEvent(QEvent* event)
{
	QPushButton::changeEvent(event);
	if (event->type() == QEvent::PaletteChange)
		update();
}

void ColorButton::paintEvent(QPaintEvent*)
{
	QPainter painter(this);
	const auto colors = ColorsFor(palette());
	const QColor opaque(m_color.red(), m_color.green(), m_color.blue());
	// The outer border contrasts with the panel; the inner edge contrasts with
	// the swatch even when its color nearly matches the current theme.
	painter.fillRect(rect(), colors.border);
	const auto darkEdge = ColorsFor(ThemePalette(false)).text;
	const auto lightEdge = ColorsFor(ThemePalette(true)).text;
	painter.fillRect(rect().adjusted(1, 1, -1, -1),
		contrast(opaque, darkEdge) > contrast(opaque, lightEdge) ? darkEdge : lightEdge);
	painter.fillRect(rect().adjusted(2, 2, -2, -2), opaque);
	if (hasFocus())
	{
		QStyleOptionFocusRect option;
		option.initFrom(this);
		option.rect = rect().adjusted(3, 3, -3, -3);
		option.backgroundColor = opaque;
		style()->drawPrimitive(QStyle::PE_FrameFocusRect, &option, &painter, this);
	}
}

void ColorButton::PickColor()
{
	// One reusable dialog, shown with open() - window-modal and asynchronous -
	// instead of the static QColorDialog::getColor(), whose exec() spins a
	// nested modal event loop that re-enters the app's per-frame render timer.
	if (!m_dialog)
	{
		m_dialog = new QColorDialog(m_color, this);
		m_dialog->setOption(QColorDialog::ShowAlphaChannel, m_withAlpha);
		QObject::connect(m_dialog, &QColorDialog::colorSelected,
		                 this, &ColorButton::OnColorSelected);
	}

	m_dialog->setCurrentColor(m_color);
	// QColorDialog declares its own open(receiver, member) overloads, which
	// hide QDialog::open(); name the base explicitly.
	static_cast<QDialog*>(m_dialog)->open();
	m_dialog->raise();
	m_dialog->activateWindow();
}

void ColorButton::OnColorSelected(const QColor& c)
{
	if (!c.isValid() || c == m_color)
		return;  // cancelled, or the user re-picked the same color

	m_color = c;
	UpdateSwatch();
	emit colorChanged(m_color);
}

} // namespace neurus
