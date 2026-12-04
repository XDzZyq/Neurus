#include "ui/items/CodeEditor.hpp"
#include "ui/items/OutlinerRow.hpp"
#include "ui/items/NodeEditor.hpp"
#include "ui/panels/RenderGraphCanvasModel.hpp"
#include "ui/utils/Theme.hpp"

#include <gtest/gtest.h>
#include <QApplication>
#include <QGraphicsColorizeEffect>
#include <QPropertyAnimation>
#include <QPushButton>
#include <QImage>
#include <QTextBlock>
#include <QTextLayout>

using namespace neurus;

TEST(WidgetThemeTest, CachedNodeCanvasRepaintsAfterPaletteChange)
{
	NodeEditor view(std::make_unique<RenderGraphCanvasModel>());
	view.setCacheMode(QGraphicsView::CacheBackground);
	view.resize(260, 140);
	view.show();
	for (bool dark : {false, true, false})
	{
		view.setPalette(ThemePalette(dark));
		QApplication::processEvents();
		const QImage image = view.viewport()->grab().toImage();
		const auto background = ColorsFor(ThemePalette(dark)).nodeCanvas;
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
	for (bool dark : {true, false})
	{
		editor.setPalette(ThemePalette(dark));
		const auto formats = editor.document()->firstBlock().layout()->formats();
		bool foundKeyword = false;
		for (const auto& range : formats)
		{
			if (range.start == 0 && range.length >= 3)
			{
				foundKeyword = true;
				EXPECT_EQ(range.format.foreground().color(), ColorsFor(ThemePalette(dark)).syntaxKeyword);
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
		const auto* effect = qobject_cast<QGraphicsColorizeEffect*>(animation->targetObject());
		ASSERT_NE(effect, nullptr);
		EXPECT_EQ(effect->color(), ColorsFor(row.palette()).mutedText);
	}
}
