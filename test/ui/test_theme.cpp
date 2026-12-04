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
		const QPixmap normal = icon.pixmap(QSize(24, 24));
		expectVisibleIcon(normal.toImage(), palette.color(QPalette::Text));
		EXPECT_EQ(icon.pixmap(QSize(24, 24)).cacheKey(), normal.cacheKey());
		expectVisibleIcon(icon.pixmap(QSize(24, 24), QIcon::Disabled).toImage(),
			palette.color(QPalette::Disabled, QPalette::Text));
		const QPixmap highDpi = icon.pixmap(QSize(24, 24), 2.0);
		EXPECT_EQ(highDpi.size(), QSize(48, 48));
		EXPECT_DOUBLE_EQ(highDpi.devicePixelRatio(), 2.0);
	}
}

TEST(ThemeTest, ExplicitIconTintKeepsToggleStatesAndDpiWithoutRepaintingCachedPixels)
{
	const ApplicationAppearanceGuard restore;
	QApplication::setPalette(ThemePalette(true));
	const QColor tint("#8199b7");
	const QIcon icon = Icons::GetIconPair("editor:preview_visible", "editor:preview_invisible", tint);
	QImage previous;
	for (const auto state : {QIcon::On, QIcon::Off})
	{
		const QPixmap pixels = icon.pixmap(QSize(20, 20), 1.5, QIcon::Normal, state);
		EXPECT_EQ(pixels.size(), QSize(30, 30));
		EXPECT_DOUBLE_EQ(pixels.devicePixelRatio(), 1.5);
		expectVisibleIcon(pixels.toImage(), tint);
		EXPECT_EQ(icon.pixmap(QSize(20, 20), 1.5, QIcon::Normal, state).cacheKey(), pixels.cacheKey());
		if (!previous.isNull())
			EXPECT_NE(pixels.toImage(), previous);
		previous = pixels.toImage();
	}
	expectVisibleIcon(icon.pixmap(QSize(20, 20), QIcon::Disabled).toImage(),
		QApplication::palette().color(QPalette::Disabled, QPalette::Text));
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

TEST(ThemeTest, ActiveStyleEditsReachExistingWidgetsIconsAndSemanticChrome)
{
	const ApplicationAppearanceGuard restore;
	Theme theme;
	theme.SetMode(QStringLiteral("light"));
	QWidget existing;
	existing.ensurePolished();
	const QIcon icon = Icons::GetIcon("scene:mesh");
	const QMap<QString, QString> overrides{
		{QStringLiteral("window"), QStringLiteral("#e3edf2")},
		{QStringLiteral("base"), QStringLiteral("#f7fafc")},
		{QStringLiteral("alternateBase"), QStringLiteral("#d5e1e8")},
		{QStringLiteral("text"), QStringLiteral("#273749")},
		{QStringLiteral("mutedText"), QStringLiteral("#445b70")},
		{QStringLiteral("border"), QStringLiteral("#687c91")},
		{QStringLiteral("active"), QStringLiteral("#134f8c")},
		{QStringLiteral("selected"), QStringLiteral("#693a8e")}
	};
	QSignalSpy changes(&theme, &Theme::themeChanged);
	theme.SetStyleColors(QStringLiteral("light"), overrides);
	QApplication::processEvents();
	EXPECT_EQ(changes.count(), 1);
	EXPECT_EQ(existing.palette().color(QPalette::Window), QColor("#e3edf2"));
	const auto colors = ColorsFor(QApplication::palette());
	EXPECT_EQ(colors.window, QColor("#e3edf2"));
	EXPECT_EQ(colors.base, QColor("#f7fafc"));
	EXPECT_EQ(colors.alternateBase, QColor("#d5e1e8"));
	EXPECT_EQ(colors.text, QColor("#273749"));
	EXPECT_EQ(colors.mutedText, QColor("#445b70"));
	EXPECT_EQ(colors.border, QColor("#687c91"));
	EXPECT_EQ(colors.active, QColor("#134f8c"));
	EXPECT_EQ(colors.selected, QColor("#693a8e"));
	EXPECT_EQ(colors.nodeCanvas, colors.window);
	EXPECT_EQ(colors.nodeBackground, colors.base);
	EXPECT_EQ(colors.nodeHeader, colors.alternateBase);
	EXPECT_EQ(colors.nodeInk, colors.text);
	EXPECT_EQ(colors.nodeAccent, colors.active);
	EXPECT_EQ(colors.nodeMuted, colors.mutedText);
	EXPECT_EQ(colors.syntaxKeyword, ColorsFor(ThemePalette(false)).syntaxKeyword);
	expectVisibleIcon(icon.pixmap(QSize(24, 24)).toImage(), colors.text);

	theme.SetStyleColors(QStringLiteral("light"), {});
	QApplication::processEvents();
	EXPECT_EQ(changes.count(), 2);
	EXPECT_TRUE(theme.StyleColors(QStringLiteral("light")).isEmpty());
	EXPECT_EQ(existing.palette().color(QPalette::Window), ThemePalette(false).color(QPalette::Window));
	expectVisibleIcon(icon.pixmap(QSize(24, 24)).toImage(), ThemePalette(false).color(QPalette::Text));
}

TEST(ThemeTest, EditingInactivePalettePreservesTheActiveAppearance)
{
	const ApplicationAppearanceGuard restore;
	Theme theme;
	theme.SetMode(QStringLiteral("light"));
	const QPalette original = QApplication::palette();
	const QMap<QString, QString> darkOverrides{
		{QStringLiteral("window"), QStringLiteral("#212637")},
		{QStringLiteral("text"), QStringLiteral("#dbe9f5")}
	};
	QSignalSpy changes(&theme, &Theme::themeChanged);
	theme.SetStyleColors(QStringLiteral("dark"), darkOverrides);
	QApplication::processEvents();
	EXPECT_EQ(changes.count(), 0);
	EXPECT_EQ(QApplication::palette(), original);
	EXPECT_EQ(theme.StyleColors(QStringLiteral("dark")), darkOverrides);

	theme.SetMode(QStringLiteral("dark"));
	QApplication::processEvents();
	EXPECT_EQ(QApplication::palette().color(QPalette::Window), QColor("#212637"));
	EXPECT_EQ(QApplication::palette().color(QPalette::Text), QColor("#dbe9f5"));
	theme.SetMode(QStringLiteral("light"));
	QApplication::processEvents();
	EXPECT_EQ(QApplication::palette(), original);
	theme.SetStyleColors(QStringLiteral("light"), {});
	EXPECT_EQ(theme.StyleColors(QStringLiteral("dark")), darkOverrides);
}

TEST(ThemeTest, InvalidAndUnknownStyleOverridesAreIgnored)
{
	const ApplicationAppearanceGuard restore;
	const QMap<QString, QString> mixed{
		{QStringLiteral("text"), QStringLiteral("#1234AB")},
		{QStringLiteral("window"), QStringLiteral("#fff")},
		{QStringLiteral("base"), QStringLiteral("red")},
		{QStringLiteral("border"), QStringLiteral("#GGGGGG")},
		{QStringLiteral("active"), QStringLiteral("#aabbccdd")},
		{QStringLiteral("unknown"), QStringLiteral("#123456")}
	};
	const QPalette defaults = ThemePalette(false);
	const QPalette custom = ThemePalette(false, mixed);
	EXPECT_EQ(custom.color(QPalette::Text), QColor("#1234AB"));
	for (const auto role : {QPalette::Window, QPalette::Base, QPalette::Mid, QPalette::Accent})
		EXPECT_EQ(custom.color(role), defaults.color(role));

	Theme theme;
	theme.SetMode(QStringLiteral("light"));
	theme.SetStyleColors(QStringLiteral("light"), mixed);
	const auto& stored = theme.StyleColors(QStringLiteral("light"));
	ASSERT_EQ(stored.size(), 1);
	EXPECT_EQ(QColor(stored.value(QStringLiteral("text"))), QColor("#1234AB"));
}

TEST(ThemeTest, CustomAccentAndSelectionForegroundsKeepReadableContrast)
{
	for (const bool dark : {false, true})
	{
		for (const auto* bright : {"#ffffff", "#e0b000"})
		{
			for (const bool reverse : {false, true})
			{
				const QMap<QString, QString> overrides{
					{QStringLiteral("active"), QString::fromLatin1(reverse ? "#1b2249" : bright)},
					{QStringLiteral("selected"), QString::fromLatin1(reverse ? bright : "#1b2249")}
				};
				const auto colors = ColorsFor(ThemePalette(dark, overrides));
				EXPECT_GE(contrast(colors.accentText, colors.active), 4.5);
				EXPECT_GE(contrast(colors.highlightedText, colors.selected), 4.5);
			}
		}
	}
}
