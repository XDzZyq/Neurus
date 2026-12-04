#include "ui/UIManager.hpp"
#include "ui/items/StatusMessage.hpp"
#include "ui/panels/Viewport.hpp"
#include "ui/panels/LogPanel.hpp"
#include "ui/utils/Theme.hpp"
#include "ui/utils/I18n.hpp"

#include <gtest/gtest.h>
#include <QApplication>
#include <QDir>
#include <QGraphicsOpacityEffect>
#include <QPropertyAnimation>
#include <QStyleHints>
#include <QTimer>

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

} // namespace
