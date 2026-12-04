#include "ui/utils/Theme.hpp"
#include "ui/utils/StyleSheet.hpp"

#include <QApplication>
#include <QStyleHints>
#include <QStyle>

#include <cmath>

namespace neurus
{
namespace
{

QColor blend(const QColor& background, const QColor& foreground, double amount)
{
	return QColor::fromRgbF(
		background.redF() * (1.0 - amount) + foreground.redF() * amount,
		background.greenF() * (1.0 - amount) + foreground.greenF() * amount,
		background.blueF() * (1.0 - amount) + foreground.blueF() * amount);
}

QColor contrastText(const QColor& background)
{
	const auto linear = [](double channel) {
		return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
	};
	const double luminance = 0.2126 * linear(background.redF())
		+ 0.7152 * linear(background.greenF()) + 0.0722 * linear(background.blueF());
	return QColor(luminance > 0.179 ? Qt::black : Qt::white);
}

void deriveChromeColors(ThemeColors& colors)
{
	colors.highlightedText = contrastText(colors.selected);
	colors.accentText = contrastText(colors.active);
	colors.hover = blend(colors.alternateBase, colors.selected, 0.12);
	colors.separator = blend(colors.window, colors.text, 0.16);
	colors.nodeCanvas = colors.window;
	colors.nodeBackground = colors.base;
	colors.nodeHeader = colors.alternateBase;
	colors.nodeInk = colors.text;
	colors.nodeAccent = colors.active;
	colors.nodeGrid = blend(colors.window, colors.text, 0.13);
	colors.nodeMuted = colors.mutedText;
	colors.portLogical = colors.mutedText;
}

struct ColorRole
{
	const char* key;
	QColor ThemeColors::*member;
};

constexpr ColorRole COLOR_ROLES[] = {
	{"window", &ThemeColors::window}, {"base", &ThemeColors::base},
	{"alternateBase", &ThemeColors::alternateBase}, {"text", &ThemeColors::text},
	{"mutedText", &ThemeColors::mutedText}, {"border", &ThemeColors::border},
	{"active", &ThemeColors::active}, {"selected", &ThemeColors::selected}
};

ThemeColors colorsForScheme(bool dark)
{
	ThemeColors colors;
	colors.window = QColor(dark ? "#20252b" : "#f3f4f6");
	colors.base = QColor(dark ? "#171b20" : "#ffffff");
	colors.alternateBase = QColor(dark ? "#282f38" : "#e9edf2");
	colors.text = QColor(dark ? "#edf1f7" : "#20252b");
	colors.mutedText = QColor(dark ? "#b1bdcc" : "#56616d");
	colors.border = QColor(dark ? "#8493a5" : "#76818e");
	// Match the scene outline's orange, darkened for readable text on light surfaces.
	colors.active = QColor(dark ? "#ff8c00" : "#a35500");
	colors.selected = colors.active;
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
	colors.nodeShadow = QColor(0, 0, 0, dark ? 80 : 30);
	colors.portImage = QColor(dark ? "#6bd4c6" : "#08776a");
	colors.portArray = colors.info;
	colors.portCube = colors.syntaxBuiltin;
	colors.portVector2 = colors.warning;
	colors.portVector3 = QColor(dark ? "#ffbd78" : "#a34a00");
	colors.portVector4 = colors.error;
	colors.portScalar = colors.success;
	colors.portInteger = QColor(dark ? "#ef9dc5" : "#a23670");
	colors.portDepth = QColor(dark ? "#aabce8" : "#485f94");
	deriveChromeColors(colors);
	return colors;
}

} // namespace

ThemeColors ColorsFor(const QPalette& palette)
{
	auto colors = colorsForScheme(palette.color(QPalette::Base).lightnessF() < 0.5);
	colors.window = palette.color(QPalette::Window);
	colors.base = palette.color(QPalette::Base);
	colors.alternateBase = palette.color(QPalette::AlternateBase);
	colors.text = palette.color(QPalette::Text);
	colors.mutedText = palette.color(QPalette::PlaceholderText);
	colors.border = palette.color(QPalette::Mid);
	colors.active = palette.color(QPalette::Accent);
	colors.selected = palette.color(QPalette::Highlight);
	deriveChromeColors(colors);
	return colors;
}

QPalette ThemePalette(bool dark, const QMap<QString, QString>& overrides)
{
	auto colors = colorsForScheme(dark);
	for (const auto& role : COLOR_ROLES)
	{
		const QString value = overrides.value(QString::fromLatin1(role.key));
		const QColor color(value);
		if (value.size() == 7 && value.startsWith(QLatin1Char('#')) && color.isValid())
			colors.*(role.member) = color;
	}
	deriveChromeColors(colors);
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
		palette.setColor(group, QPalette::BrightText, colors.accentText);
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
		palette.setColor(group, QPalette::Dark, colors.separator);
		palette.setColor(group, QPalette::Shadow, colors.separator);
		palette.setColor(group, QPalette::Accent, colors.active);
	}
	return palette;
}

Theme::Theme(QObject* parent)
	: QObject(parent)
{
	// Fusion gives palette-driven controls the same geometry and glyphs on each OS.
	if (qApp->style()->objectName() != QStringLiteral("fusion"))
		QApplication::setStyle(QStringLiteral("Fusion"));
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

const QMap<QString, QString>& Theme::StyleColors(const QString& scheme) const
{
	return scheme == QStringLiteral("dark") ? m_darkColors : m_lightColors;
}

void Theme::SetStyleColors(const QString& scheme, const QMap<QString, QString>& colors)
{
	if (scheme != QStringLiteral("light") && scheme != QStringLiteral("dark"))
		return;
	QMap<QString, QString> valid;
	for (const auto& role : COLOR_ROLES)
	{
		const QString key = QString::fromLatin1(role.key);
		const QString value = colors.value(key);
		const QColor color(value);
		if (value.size() == 7 && value.startsWith(QLatin1Char('#')) && color.isValid())
			valid.insert(key, color.name());
	}
	auto& target = scheme == QStringLiteral("dark") ? m_darkColors : m_lightColors;
	if (target == valid)
		return;
	target = valid;
	if ((scheme == QStringLiteral("dark")) == m_dark)
	{
		m_applied = false;
		Apply();
	}
}

void Theme::Apply()
{
	// Unknown OS schemes use light. Explicit modes do not depend on OS support.
	const bool dark = m_mode == QStringLiteral("dark")
		|| (m_mode == QStringLiteral("auto")
			&& QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark);
	if (m_applied && m_dark == dark)
		return;
	const QPalette palette = ThemePalette(dark, dark ? m_darkColors : m_lightColors);
	const QString sheet = LoadStyleSheet(QStringLiteral(":/theme/common.qss"), palette);
	QApplication::setPalette(palette);
	qApp->setStyleSheet(sheet);
	m_dark = dark;
	m_applied = true;
	emit themeChanged();
}

} // namespace neurus
