#include "ui/UIManager.hpp"
#include "ui/UIContext.hpp"
#include "ui/items/StatusMessage.hpp"
#include "ui/panels/Viewport.hpp"
#include "ui/panels/LogPanel.hpp"
#include "ui/panels/PreferencesDialog.hpp"
#include "ui/events/UIEvents.hpp"
#include "ui/utils/Theme.hpp"
#include "ui/utils/I18n.hpp"
#include "plugin/PluginCatalog.hpp"

#include <gtest/gtest.h>
#include <QApplication>
#include <QAction>
#include <QComboBox>
#include <QDir>
#include <QGraphicsOpacityEffect>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QLineEdit>
#include <QPainter>
#include <QStyle>
#include <QStyleHints>
#include <QStyleOption>
#include <QTabWidget>
#include <QTimer>

#include <DockWidget.h>
#include <DockWidgetTab.h>

using namespace neurus;

namespace
{

class AppearanceTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		m_palette = QApplication::palette();
		m_stylesheet = qApp->styleSheet();
	}
	void TearDown() override
	{
		QGuiApplication::styleHints()->unsetColorScheme();
		qApp->setStyleSheet(m_stylesheet);
		QApplication::setPalette(m_palette);
	}
	QPalette m_palette;
	QString m_stylesheet;
};

TEST_F(AppearanceTest, ColdLightStartupUsesCurrentPaletteForDockHover)
{
	for (const auto& mode : {QStringLiteral("auto"), QStringLiteral("light")})
	{
		SCOPED_TRACE(mode.toStdString());
		// Start from Qt's native palette, as a fresh process does before Theme
		// is constructed. Auto must also work without a second SetMode apply.
		qApp->setStyleSheet(QString());
		QApplication::setPalette(QApplication::style()->standardPalette());
		UIManager window(QStringLiteral("en"), 60, QString());
		window.SetTheme(mode);
		window.resize(1280, 800);
		window.show();
		QApplication::processEvents();
		// QSS serializes tokens as #RRGGBB, so compare its 8-bit output rather
		// than the higher-precision QColor returned by the blend calculation.
		const QColor expectedHover(ColorsFor(QApplication::palette()).hover.name());
		if (mode == QStringLiteral("light"))
			ASSERT_EQ(QApplication::palette().color(QPalette::Window), ThemePalette(false).color(QPalette::Window));
		for (const auto type : {PanelType::Viewport, PanelType::Outliner, PanelType::Log})
		{
			SCOPED_TRACE(UIPanel::PanelIdFor(type));
			auto* dock = window.GetDock(type);
			ASSERT_NE(dock, nullptr);
			auto* tab = dock->tabWidget();
			ASSERT_NE(tab, nullptr);
			tab->ensurePolished();
			QImage image(160, 32, QImage::Format_ARGB32_Premultiplied);
			image.fill(Qt::transparent);
			QStyleOption option;
			option.initFrom(tab);
			option.rect = image.rect();
			option.state |= QStyle::State_Enabled | QStyle::State_MouseOver;
			{
				QPainter painter(&image);
				tab->style()->drawPrimitive(QStyle::PE_Widget, &option, &painter, tab);
			}
			EXPECT_EQ(image.pixelColor(image.rect().center()), expectedHover);
		}
	}
}

TEST_F(AppearanceTest, LiveThemesReachEveryPanelWithoutEffectsOnViewport)
{
	UIManager window(QStringLiteral("en"), 60, QString());
	window.resize(1280, 800);
	window.show();
	const auto* viewport = window.GetPanel<Viewport>();
	const auto handle = window.getViewportHwnd();
	for (const QString& mode : {QStringLiteral("dark"), QStringLiteral("light")})
	{
		window.SetTheme(mode);
		QApplication::processEvents();
		for (auto* panel : window.findChildren<UIPanel*>())
			EXPECT_EQ(panel->palette().color(QPalette::Window),
			          ThemePalette(mode == QStringLiteral("dark")).color(QPalette::Window));
		EXPECT_EQ(window.getViewportHwnd(), handle);
		EXPECT_EQ(viewport->graphicsEffect(), nullptr);
		EXPECT_FALSE(viewport->autoFillBackground());
		auto* logPanel = window.GetPanel<LogPanel>();
		EXPECT_TRUE(logPanel->autoFillBackground());
		EXPECT_EQ(logPanel->grab().toImage().pixelColor(1, 1),
		          ThemePalette(mode == QStringLiteral("dark")).color(QPalette::Window));
		QLabel* emptyHint = nullptr;
		for (auto* label : logPanel->findChildren<QLabel*>())
			if (label->text() == I18n::instance().translate("No logs to display"))
				emptyHint = label;
		ASSERT_NE(emptyHint, nullptr);
		EXPECT_TRUE(emptyHint->isVisibleTo(logPanel));
		EXPECT_GE(emptyHint->height(), emptyHint->fontMetrics().height());
		EXPECT_TRUE(logPanel->rect().contains(emptyHint->geometry()));
		EXPECT_TRUE(emptyHint->visibleRegion().contains(emptyHint->rect().center()));
		const QString captureDirectory = qEnvironmentVariable("NEURUS_UI_CAPTURE_DIR");
		if (!captureDirectory.isEmpty())
		{
			ASSERT_TRUE(QDir().mkpath(captureDirectory));
			EXPECT_TRUE(emptyHint->grab().save(QDir(captureDirectory).filePath(mode + "-log-hint.png")));
			EXPECT_TRUE(window.grab().save(QDir(captureDirectory).filePath(mode + ".png")));
		}
	}
}

TEST_F(AppearanceTest, StatusFeedbackIsImmediateByDefaultAndInterruptibleWhenEnabled)
{
	StatusMessage status;
	status.ShowMessage(QStringLiteral("first"));
	auto* animation = status.findChild<QPropertyAnimation*>();
	auto* effect = status.findChild<QGraphicsOpacityEffect*>();
	ASSERT_NE(animation, nullptr);
	ASSERT_NE(effect, nullptr);
	EXPECT_EQ(animation->state(), QAbstractAnimation::Stopped);
	EXPECT_EQ(status.text(), QStringLiteral("first"));
	EXPECT_FALSE(effect->isEnabled());

	status.SetReducedMotion(false);
	status.clear();
	status.ShowMessage(QStringLiteral("second"));
	EXPECT_LE(animation->duration(), 150);
	EXPECT_EQ(animation->easingCurve().type(), QEasingCurve::OutCubic);
	animation->setCurrentTime(animation->duration() / 2);
	const qreal halfway = effect->opacity();
	status.ShowMessage(QStringLiteral("replacement"));
	EXPECT_EQ(status.text(), QStringLiteral("replacement"));
	EXPECT_EQ(animation->startValue().toReal(), halfway);
	status.SetReducedMotion(true);
	EXPECT_EQ(animation->state(), QAbstractAnimation::Stopped);
	EXPECT_DOUBLE_EQ(effect->opacity(), 1.0);
	auto* expiry = status.findChild<QTimer*>();
	ASSERT_NE(expiry, nullptr);
	EXPECT_TRUE(expiry->isSingleShot());
	QMetaObject::invokeMethod(expiry, "timeout", Qt::DirectConnection);
	EXPECT_TRUE(status.text().isEmpty());

	status.SetReducedMotion(false);
	status.ShowMessage(QStringLiteral("expires while fading"));
	expiry->stop();
	QMetaObject::invokeMethod(expiry, "timeout", Qt::DirectConnection);
	status.SetReducedMotion(true);
	EXPECT_TRUE(status.text().isEmpty());
	EXPECT_TRUE(status.toolTip().isEmpty());
}

TEST_F(AppearanceTest, PreferencesStyleEditsReachExistingPanelsAndTabsRemainAccessible)
{
	UIManager window(QStringLiteral("en"), 60, QString());
	window.show();
	window.SetTheme(QStringLiteral("dark"));
	window.SetStyleColors(QStringLiteral("dark"), {{QStringLiteral("active"), QStringLiteral("#b9a3ff")}});
	// Application owns persistence; this UI integration test supplies its live-apply receiver.
	QObject::connect(&UIEvents::instance(), &UIEvents::styleColorsChangeRequested,
		&window, &UIManager::SetStyleColors);
	auto* preferences = window.findChild<QAction*>("preferencesAction");
	ASSERT_NE(preferences, nullptr);
	preferences->trigger();
	QApplication::processEvents();
	auto* dialog = window.findChild<PreferencesDialog*>();
	ASSERT_NE(dialog, nullptr);
	plugin::CatalogSnapshot catalog;
	catalog.generation = 1;
	plugin::PluginDescriptor tint;
	tint.nameSpace = "Neurus";
	tint.displayName = "Tint";
	tint.version = "0.1.0";
	tint.desiredEnabled = true;
	tint.activeEnabled = true;
	catalog.plugins.push_back(tint);
	plugin::PluginDescriptor disabled;
	disabled.nameSpace = "example.provider.with.a.long.name";
	disabled.displayName = "Long Plugin Name That Needs Clipping";
	disabled.version = "2.0.0";
	catalog.plugins.push_back(disabled);
	UIContext pluginContext;
	pluginContext.plugins = &catalog;
	dialog->Refresh(pluginContext);
	auto* tabs = dialog->findChild<QTabWidget*>("preferencesTabs");
	auto* scheme = dialog->findChild<QComboBox*>("stylePaletteScheme");
	auto* accent = dialog->findChild<QLineEdit*>("styleHex_active");
	auto* close = dialog->findChild<QPushButton*>("preferencesClose");
	ASSERT_NE(tabs, nullptr);
	ASSERT_NE(scheme, nullptr);
	ASSERT_NE(accent, nullptr);
	ASSERT_NE(close, nullptr);
	tabs->setCurrentIndex(2);
	scheme->setCurrentIndex(scheme->findData(QStringLiteral("dark")));
	EXPECT_EQ(accent->text(), QStringLiteral("#B9A3FF"));
	accent->setText(QStringLiteral("#9bd5bc"));
	QMetaObject::invokeMethod(accent, "editingFinished", Qt::DirectConnection);
	QApplication::processEvents();
	EXPECT_EQ(window.GetPanel<LogPanel>()->palette().color(QPalette::Accent), QColor("#9bd5bc"));
	window.SetStyleColors(QStringLiteral("dark"), {});
	for (const QString& mode : {QStringLiteral("dark"), QStringLiteral("light")})
	{
		window.SetTheme(mode);
		scheme->setCurrentIndex(scheme->findData(mode));
		for (int i = 0; i < tabs->count(); ++i)
		{
			tabs->setCurrentIndex(i);
			QApplication::processEvents();
			EXPECT_TRUE(close->visibleRegion().contains(close->rect().center()));
			EXPECT_LE(dialog->minimumSizeHint().width(), 680);
			const QString captureDirectory = qEnvironmentVariable("NEURUS_UI_CAPTURE_DIR");
			if (!captureDirectory.isEmpty())
			{
				ASSERT_TRUE(QDir().mkpath(captureDirectory));
				EXPECT_TRUE(dialog->grab().save(QDir(captureDirectory).filePath(
					QStringLiteral("preferences-%1-%2.png").arg(mode).arg(i))));
			}
		}
	}
}

} // namespace
