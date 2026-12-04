#include "ui/utils/Theme.hpp"
#include "ui/utils/StyleSheet.hpp"

#include <QApplication>
#include <QStyleHints>

namespace neurus
{
namespace
{

ThemeColors colorsForScheme(bool dark)
{
	ThemeColors colors;
	colors.window = QColor(dark ? "#20252b" : "#f3f4f6");
	colors.base = QColor(dark ? "#171b20" : "#ffffff");
	colors.alternateBase = QColor(dark ? "#282f38" : "#e9edf2");
	colors.text = QColor(dark ? "#edf1f7" : "#20252b");
	colors.mutedText = QColor(dark ? "#b1bdcc" : "#56616d");
	colors.border = QColor(dark ? "#8493a5" : "#76818e");
	colors.active = QColor(dark ? "#ffbd78" : "#a34a00");
	colors.selected = QColor(dark ? "#8fc7ff" : "#245f9e");
	colors.highlightedText = QColor(dark ? "#161b22" : "#ffffff");
	colors.accentText = colors.highlightedText;
	colors.hover = QColor(dark ? "#35414f" : "#dce5ef");
	colors.error = QColor(dark ? "#ff9b9b" : "#a5222b");
	colors.warning = QColor(dark ? "#f3ca76" : "#805400");
	colors.info = QColor(dark ? "#9bc9ff" : "#245f9e");
	colors.success = QColor(dark ? "#94d5a3" : "#286639");
	colors.axisX = colors.error;
	colors.axisY = colors.success;
	colors.axisZ = colors.info;
	colors.syntaxKeyword = QColor(dark ? "#ffbd78" : "#8b3b00");
	colors.syntaxType = QColor(dark ? "#7ed9d0" : "#006b67");
	colors.syntaxPreprocessor = QColor(dark ? "#e4c684" : "#765000");
	colors.syntaxComment = QColor(dark ? "#a0bf9e" : "#3b6940");
	colors.syntaxString = QColor(dark ? "#9bc9ff" : "#005e91");
	colors.syntaxNumber = QColor(dark ? "#e6aff4" : "#853a87");
	colors.syntaxBuiltin = QColor(dark ? "#c5a6ff" : "#6836a0");
	colors.syntaxFunction = QColor(dark ? "#93cbed" : "#245b80");
	colors.nodeCanvas = colors.window;
	colors.nodeBackground = colors.base;
	colors.nodeHeader = colors.alternateBase;
	colors.nodeInk = colors.text;
	colors.nodeAccent = colors.active;
	colors.nodeGrid = QColor(dark ? "#414c59" : "#d0d7df");
	colors.nodeMuted = colors.mutedText;
	colors.nodeShadow = QColor(0, 0, 0, dark ? 80 : 30);
	colors.portImage = QColor(dark ? "#6bd4c6" : "#08776a");
	colors.portArray = colors.info;
	colors.portCube = colors.syntaxBuiltin;
	colors.portVector2 = colors.warning;
	colors.portVector3 = colors.active;
	colors.portVector4 = colors.error;
	colors.portScalar = colors.success;
	colors.portInteger = QColor(dark ? "#ef9dc5" : "#a23670");
	colors.portDepth = QColor(dark ? "#aabce8" : "#485f94");
	colors.portLogical = colors.mutedText;
	return colors;
}

} // namespace

ThemeColors ColorsFor(const QPalette& palette)
{
	return colorsForScheme(palette.color(QPalette::Window).lightnessF() < 0.5);
}

QPalette ThemePalette(bool dark)
{
	const auto colors = colorsForScheme(dark);
	QPalette palette;
	for (const auto group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled})
	{
		const QColor foreground = group == QPalette::Disabled ? colors.mutedText : colors.text;
		palette.setColor(group, QPalette::Window, colors.window);
		palette.setColor(group, QPalette::WindowText, foreground);
		palette.setColor(group, QPalette::Base, colors.base);
		palette.setColor(group, QPalette::AlternateBase, colors.alternateBase);
		palette.setColor(group, QPalette::Text, foreground);
		palette.setColor(group, QPalette::Button, colors.window);
		palette.setColor(group, QPalette::ButtonText, foreground);
		palette.setColor(group, QPalette::BrightText, colors.highlightedText);
		palette.setColor(group, QPalette::Highlight, colors.selected);
		palette.setColor(group, QPalette::HighlightedText, colors.highlightedText);
		palette.setColor(group, QPalette::ToolTipBase, colors.base);
		palette.setColor(group, QPalette::ToolTipText, colors.text);
		palette.setColor(group, QPalette::PlaceholderText, colors.mutedText);
		palette.setColor(group, QPalette::Link, colors.info);
		palette.setColor(group, QPalette::LinkVisited, colors.syntaxBuiltin);
		palette.setColor(group, QPalette::Light, colors.base);
		palette.setColor(group, QPalette::Midlight, colors.alternateBase);
		palette.setColor(group, QPalette::Mid, colors.border);
		palette.setColor(group, QPalette::Dark, colors.border);
		palette.setColor(group, QPalette::Shadow, colors.border);
		palette.setColor(group, QPalette::Accent, colors.active);
	}
	return palette;
}

Theme::Theme(QObject* parent)
	: QObject(parent)
{
	connect(QGuiApplication::styleHints(), &QStyleHints::colorSchemeChanged, this,
		[this](Qt::ColorScheme)
		{
			if (m_mode == QStringLiteral("auto") && !m_changingMode)
				Apply();
		});
	SetMode(QStringLiteral("auto"));
}

void Theme::SetMode(const QString& mode)
{
	const QString normalized = mode == QStringLiteral("light") || mode == QStringLiteral("dark")
		? mode : QStringLiteral("auto");
	if (m_mode == normalized && m_applied)
		return;
	m_mode = normalized;
	// Changing the OS override can refresh Qt's palette even if the effective
	// scheme stays the same. Reapply our complete palette after that refresh.
	m_applied = false;
	m_changingMode = true;
	auto* hints = QGuiApplication::styleHints();
	if (m_mode == QStringLiteral("auto"))
		hints->unsetColorScheme();
	else
		hints->setColorScheme(m_mode == QStringLiteral("dark")
			? Qt::ColorScheme::Dark : Qt::ColorScheme::Light);
	m_changingMode = false;
	Apply();
}

void Theme::SetReducedMotion(bool reduced)
{
	if (m_reducedMotion == reduced)
		return;
	m_reducedMotion = reduced;
	emit reducedMotionChanged(reduced);
}

void Theme::Apply()
{
	// Unknown OS schemes use light. Explicit modes do not depend on OS support.
	const bool dark = m_mode == QStringLiteral("dark")
		|| (m_mode == QStringLiteral("auto")
			&& QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark);
	if (m_applied && m_dark == dark)
		return;
	const QPalette palette = ThemePalette(dark);
	const QString sheet = LoadStyleSheet(QStringLiteral(":/theme/common.qss"), palette);
	QApplication::setPalette(palette);
	qApp->setStyleSheet(sheet);
	m_dark = dark;
	m_applied = true;
	emit themeChanged();
}

} // namespace neurus
