#include "ui/Icons.hpp"
#include "ui/utils/StyleSheet.hpp"
#include "ui/utils/Theme.hpp"

#include <gtest/gtest.h>
#include <QtTest/QSignalSpy>
#include <QApplication>
#include <QImage>
#include <QStyleHints>
#include <QWidget>

#include <algorithm>
#include <cmath>

using namespace neurus;

namespace
{

class ApplicationAppearanceGuard
{
public:
	ApplicationAppearanceGuard()
		: m_palette(QApplication::palette()), m_sheet(qApp->styleSheet()),
		  m_scheme(QGuiApplication::styleHints()->colorScheme()) {}

	~ApplicationAppearanceGuard()
	{
		QGuiApplication::styleHints()->setColorScheme(m_scheme);
		QApplication::setPalette(m_palette);
		qApp->setStyleSheet(m_sheet);
	}

private:
	QPalette m_palette;
	QString m_sheet;
	Qt::ColorScheme m_scheme;
};

double luminance(const QColor& color)
{
	const auto linear = [](double channel)
	{
		return channel <= 0.04045 ? channel / 12.92 : std::pow((channel + 0.055) / 1.055, 2.4);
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

void expectVisibleIcon(const QImage& image, const QColor& expected)
{
	ASSERT_FALSE(image.isNull());
	bool found = false;
	for (int y = 0; y < image.height(); ++y)
	{
		for (int x = 0; x < image.width(); ++x)
		{
			const QColor pixel = image.pixelColor(x, y);
			if (pixel.alpha() < 250)
				continue;
			EXPECT_NEAR(pixel.red(), expected.red(), 1);
			EXPECT_NEAR(pixel.green(), expected.green(), 1);
			EXPECT_NEAR(pixel.blue(), expected.blue(), 1);
			found = true;
		}
	}
	EXPECT_TRUE(found);
}

} // namespace

TEST(ThemeTest, TextSyntaxAndInteractiveChromeMeetContrastTargets)
{
	for (const bool dark : {false, true})
	{
		SCOPED_TRACE(dark ? "dark" : "light");
		const auto colors = ColorsFor(ThemePalette(dark));
		for (const auto background : {colors.window, colors.base, colors.alternateBase})
		{
			for (const auto foreground : {colors.text, colors.mutedText, colors.error,
				colors.warning, colors.info, colors.success, colors.active, colors.selected})
				EXPECT_GE(contrast(foreground, background), 4.5)
					<< foreground.name().toStdString() << " on " << background.name().toStdString();
			EXPECT_GE(contrast(colors.border, background), 3.0);
		}
		EXPECT_GE(contrast(colors.highlightedText, colors.selected), 4.5);
		EXPECT_GE(contrast(colors.accentText, colors.active), 4.5);
		for (const auto syntax : {colors.syntaxKeyword, colors.syntaxType, colors.syntaxPreprocessor,
			colors.syntaxComment, colors.syntaxString, colors.syntaxNumber,
			colors.syntaxBuiltin, colors.syntaxFunction})
			EXPECT_GE(contrast(syntax, colors.base), 4.5) << syntax.name().toStdString();
		for (const auto port : {colors.portImage, colors.portArray, colors.portCube,
			colors.portVector2, colors.portVector3, colors.portVector4, colors.portScalar,
			colors.portInteger, colors.portDepth, colors.portLogical})
			EXPECT_GE(contrast(port, colors.nodeBackground), 3.0) << port.name().toStdString();
	}
}

TEST(ThemeTest, ExplicitModesRestyleExistingWidgetsAndSkipRepeatedChanges)
{
	const ApplicationAppearanceGuard restore;
	QWidget existing;
	// Real docks have been polished before a user switches themes. Qt defers
	// propagation to an unpolished, never-shown widget until its polish event.
	existing.ensurePolished();
	Theme theme;
	theme.SetMode(QStringLiteral("light"));
	QApplication::processEvents();
	ASSERT_EQ(existing.palette().color(QPalette::Window), ThemePalette(false).color(QPalette::Window));
	QSignalSpy changes(&theme, &Theme::themeChanged);
	theme.SetMode(QStringLiteral("dark"));
	QApplication::processEvents();
	EXPECT_EQ(changes.count(), 1);
	EXPECT_EQ(QApplication::palette().color(QPalette::Window), ThemePalette(true).color(QPalette::Window));
	EXPECT_EQ(existing.palette().color(QPalette::Window), ThemePalette(true).color(QPalette::Window));
	theme.SetMode(QStringLiteral("dark"));
	EXPECT_EQ(changes.count(), 1);
	theme.SetMode(QStringLiteral("light"));
	QApplication::processEvents();
	EXPECT_EQ(changes.count(), 2);
	EXPECT_EQ(existing.palette().color(QPalette::Window), ThemePalette(false).color(QPalette::Window));
	theme.SetMode(QStringLiteral("auto"));
	QApplication::processEvents();
	EXPECT_EQ(theme.Mode(), QStringLiteral("auto"));
	EXPECT_EQ(QApplication::palette().color(QPalette::Window),
		ThemePalette(QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark)
			.color(QPalette::Window));
}

TEST(ThemeTest, ReducedMotionDefaultsToDisabledAnimationsAndOnlySignalsChanges)
{
	const ApplicationAppearanceGuard restore;
	Theme theme;
	EXPECT_TRUE(theme.ReducedMotion());
	QSignalSpy changes(&theme, &Theme::reducedMotionChanged);
	theme.SetReducedMotion(false);
	EXPECT_FALSE(theme.ReducedMotion());
	theme.SetReducedMotion(false);
	EXPECT_EQ(changes.count(), 1);
	theme.SetReducedMotion(true);
	EXPECT_EQ(changes.count(), 2);
	EXPECT_LE(UiMetrics::ANIMATION_MS, 150);
}

TEST(ThemeTest, AutomaticModeReactsToQtColorSchemeNotifications)
{
	const ApplicationAppearanceGuard restore;
	Theme theme;
	auto* hints = QGuiApplication::styleHints();
	for (const auto scheme : {Qt::ColorScheme::Dark, Qt::ColorScheme::Light})
	{
		// Exercise the same Qt notification used for an external OS change.
		hints->setColorScheme(scheme);
		QApplication::processEvents();
		EXPECT_EQ(theme.Mode(), QStringLiteral("auto"));
		EXPECT_EQ(QApplication::palette().color(QPalette::Window),
		          ThemePalette(scheme == Qt::ColorScheme::Dark).color(QPalette::Window));
	}
}

TEST(ThemeTest, ExistingIconsFollowThePaletteWithoutRecreation)
{
	const ApplicationAppearanceGuard restore;
	const QIcon icon = Icons::GetIcon("scene:mesh");
	ASSERT_FALSE(icon.isNull());
	for (const bool dark : {false, true, false})
	{
		const QPalette palette = ThemePalette(dark);
		QApplication::setPalette(palette);
		expectVisibleIcon(icon.pixmap(QSize(24, 24)).toImage(), palette.color(QPalette::Text));
		expectVisibleIcon(icon.pixmap(QSize(24, 24), QIcon::Disabled).toImage(),
			palette.color(QPalette::Disabled, QPalette::Text));
		const QPixmap highDpi = icon.pixmap(QSize(24, 24), 2.0);
		EXPECT_EQ(highDpi.size(), QSize(48, 48));
		EXPECT_DOUBLE_EQ(highDpi.devicePixelRatio(), 2.0);
	}
}

TEST(ThemeTest, EmbeddedStyleSheetsResolveTheirSemanticTokens)
{
	for (const bool dark : {false, true})
	{
		for (const auto* resource : {":/theme/common.qss", ":/qml/outliner.qss",
			":/qml/logpanel.qss", ":/qml/shader_editor.qss"})
		{
			const QString sheet = LoadStyleSheet(QString::fromLatin1(resource), ThemePalette(dark));
			EXPECT_FALSE(sheet.isEmpty());
			EXPECT_FALSE(sheet.contains(QLatin1Char('@'))) << resource;
		}
	}
}
