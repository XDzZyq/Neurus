#include "ui/items/CodeEditor.hpp"
#include "ui/items/OutlinerRow.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/panels/RenderGraphCanvasModel.hpp"
#include "ui/utils/Theme.hpp"
#include "ui/UIManager.hpp"
#include "ui/panels/Outliner.hpp"
#include "asset/ResourceManager.hpp"
#include "scene/Scene.hpp"
#include "scene/Mesh.hpp"

#include <gtest/gtest.h>
#include <QApplication>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QImage>
#include <QTextBlock>
#include <QTextLayout>
#include <QDir>

using namespace neurus;

TEST(WidgetThemeTest, CachedNodeCanvasRepaintsAfterPaletteChange)
{
	NodeEditor view(std::make_unique<RenderGraphCanvasModel>());
	view.setCacheMode(QGraphicsView::CacheBackground);
	view.resize(260, 140);
	view.show();
	const QMap<QString, QString> customColors{
		{QStringLiteral("window"), QStringLiteral("#263347")}
	};
	for (const auto& palette : {ThemePalette(false), ThemePalette(true),
		ThemePalette(true, customColors), ThemePalette(false)})
	{
		view.setPalette(palette);
		QApplication::processEvents();
		const QImage image = view.viewport()->grab().toImage();
		const auto background = palette.color(QPalette::Window);
		int matchingPixels = 0;
		for (int y = 0; y < image.height(); ++y)
			for (int x = 0; x < image.width(); ++x)
				matchingPixels += image.pixelColor(x, y) == background;
		EXPECT_GT(matchingPixels, image.width() * image.height() / 2);
	}
}

TEST(WidgetThemeTest, SyntaxRestylesWithoutChangingCodeOrLanguage)
{
	CodeEditor editor;
	editor.setLanguage(CodeEditor::Language::Python);
	const std::string code = "def example():\n    return 1\n";
	editor.setCode(code);
	int changes = 0;
	QObject::connect(&editor, &CodeEditor::codeChanged, [&changes](const std::string&) { ++changes; });
	const QMap<QString, QString> customColors{
		{QStringLiteral("base"), QStringLiteral("#111a27")},
		{QStringLiteral("text"), QStringLiteral("#d5e5fa")}
	};
	for (const auto& palette : {ThemePalette(true), ThemePalette(true, customColors), ThemePalette(false)})
	{
		editor.setPalette(palette);
		const auto formats = editor.document()->firstBlock().layout()->formats();
		bool foundKeyword = false;
		for (const auto& range : formats)
		{
			if (range.start == 0 && range.length >= 3)
			{
				foundKeyword = true;
				EXPECT_EQ(range.format.foreground().color(), ColorsFor(palette).syntaxKeyword);
			}
		}
		EXPECT_TRUE(foundKeyword);
		EXPECT_EQ(editor.getCode(), code);
	}
	EXPECT_EQ(changes, 0);
}

TEST(WidgetThemeTest, VisibilityMotionIsOptInRetargetableAndStopsImmediately)
{
	OutlinerRow row;
	row.show();
	QApplication::processEvents();
	const auto animations = row.findChildren<QPropertyAnimation*>();
	ASSERT_EQ(animations.size(), 2);
	for (auto* button : row.findChildren<QPushButton*>())
		EXPECT_EQ(button->graphicsEffect(), nullptr);
	row.setVisibilities(false, false);
	for (const auto* animation : animations)
		EXPECT_EQ(animation->state(), QAbstractAnimation::Stopped);

	row.SetReducedMotion(false);
	row.setVisibilities(true, true);
	for (auto* animation : animations)
	{
		EXPECT_EQ(animation->state(), QAbstractAnimation::Running);
		EXPECT_LE(animation->duration(), 150);
		EXPECT_EQ(animation->easingCurve().type(), QEasingCurve::OutCubic);
		animation->setCurrentTime(animation->duration() / 2);
	}
	const QColor halfway = animations.front()->currentValue().value<QColor>();
	row.setVisibilities(false, false);
	EXPECT_EQ(animations.front()->startValue().value<QColor>(), halfway);
	row.SetReducedMotion(true);
	for (auto* animation : animations)
	{
		EXPECT_EQ(animation->state(), QAbstractAnimation::Stopped);
		EXPECT_EQ(animation->targetObject()->property(animation->propertyName().constData()).value<QColor>(),
			ColorsFor(row.palette()).mutedText);
	}
}

TEST(WidgetThemeTest, OutlinerRowsFollowThemeChangesWithoutFreezingInheritedColors)
{
	UIManager window(QStringLiteral("en"), 60, QString());
	window.SetTheme(QStringLiteral("light"));
	ResourceManager resources;
	Scene scene;
	for (int i = 0; i < 2; ++i)
	{
		auto mesh = resources.Load<Mesh>();
		mesh->o_name = "Mesh " + std::to_string(i);
		scene.UseMesh(mesh);
	}
	UIContext context;
	context.scene = &scene;
	auto* outliner = window.GetPanel<Outliner>();
	outliner->Refresh(context);
	window.show();
	const auto items = outliner->findChildren<OutlinerRow*>();
	ASSERT_EQ(items.size(), 2);
	for (const auto& mode : {QStringLiteral("light"), QStringLiteral("dark"), QStringLiteral("light")})
	{
		SCOPED_TRACE(mode.toStdString());
		window.SetTheme(mode);
		QApplication::processEvents();
		outliner->Refresh(context);
		const auto expected = ThemePalette(mode == QStringLiteral("dark"));
		for (int index = 0; index < items.size(); ++index)
		{
			SCOPED_TRACE(index);
			auto* row = items[index];
			EXPECT_EQ(row->palette().color(QPalette::Text), expected.color(QPalette::Text));
			EXPECT_EQ(row->palette().color(QPalette::AlternateBase), expected.color(QPalette::AlternateBase));
			EXPECT_EQ(row->property("eyeColor").value<QColor>(), expected.color(QPalette::Text));
			EXPECT_EQ(row->property("renderColor").value<QColor>(), expected.color(QPalette::Text));
			auto* name = row->findChild<QPushButton*>("outlinerNameBtn");
			ASSERT_NE(name, nullptr);
			EXPECT_EQ(name->palette().color(QPalette::ButtonText), expected.color(QPalette::Text));
			const QImage capture = row->grab().toImage();
			EXPECT_EQ(capture.pixelColor(0, 0), expected.color(index % 2 ? QPalette::AlternateBase : QPalette::Window));
			const QString directory = qEnvironmentVariable("NEURUS_UI_CAPTURE_DIR");
			if (!directory.isEmpty())
			{
				ASSERT_TRUE(QDir().mkpath(directory));
				EXPECT_TRUE(capture.save(QDir(directory).filePath(QStringLiteral("row-%1-%2.png").arg(mode).arg(index))));
			}
		}
	}
}
