#include "ui/utils/StyleSheet.hpp"
#include "ui/utils/Theme.hpp"

#include <QFile>

#include <stdexcept>

namespace neurus
{

QString LoadStyleSheet(const QString& resourcePath, const QPalette& palette)
{
	QFile file(resourcePath);
	if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
		throw std::runtime_error("Cannot load UI stylesheet: " + resourcePath.toStdString());
	QString sheet = QString::fromUtf8(file.readAll());
	const auto colors = ColorsFor(palette);
	const QString glyphTone = colors.text.lightnessF() > 0.5 ? QStringLiteral("light") : QStringLiteral("dark");
	sheet.replace(QStringLiteral("@upArrow@"), QStringLiteral(":/theme/chevron-up-%1.svg").arg(glyphTone));
	sheet.replace(QStringLiteral("@downArrow@"), QStringLiteral(":/theme/chevron-down-%1.svg").arg(glyphTone));
	const auto replace = [&sheet](const char* name, const QColor& color)
	{
		const QString value = color.alpha() == 255 ? color.name()
			: QStringLiteral("rgba(%1, %2, %3, %4)")
				.arg(color.red()).arg(color.green()).arg(color.blue()).arg(color.alpha());
		sheet.replace(QStringLiteral("@%1@").arg(QString::fromLatin1(name)), value);
	};
	#define NEURUS_THEME_TOKEN(name) replace(#name, colors.name)
	NEURUS_THEME_TOKEN(window);
	NEURUS_THEME_TOKEN(base);
	NEURUS_THEME_TOKEN(alternateBase);
	NEURUS_THEME_TOKEN(text);
	NEURUS_THEME_TOKEN(mutedText);
	NEURUS_THEME_TOKEN(border);
	NEURUS_THEME_TOKEN(active);
	NEURUS_THEME_TOKEN(selected);
	NEURUS_THEME_TOKEN(highlightedText);
	NEURUS_THEME_TOKEN(accentText);
	NEURUS_THEME_TOKEN(hover);
	NEURUS_THEME_TOKEN(separator);
	NEURUS_THEME_TOKEN(error);
	NEURUS_THEME_TOKEN(warning);
	NEURUS_THEME_TOKEN(info);
	NEURUS_THEME_TOKEN(success);
	NEURUS_THEME_TOKEN(axisX);
	NEURUS_THEME_TOKEN(axisY);
	NEURUS_THEME_TOKEN(axisZ);
	NEURUS_THEME_TOKEN(nodeCanvas);
	NEURUS_THEME_TOKEN(nodeBackground);
	NEURUS_THEME_TOKEN(nodeHeader);
	NEURUS_THEME_TOKEN(nodeInk);
	NEURUS_THEME_TOKEN(nodeAccent);
	NEURUS_THEME_TOKEN(nodeGrid);
	NEURUS_THEME_TOKEN(nodeMuted);
	NEURUS_THEME_TOKEN(nodeShadow);
	NEURUS_THEME_TOKEN(portImage);
	NEURUS_THEME_TOKEN(portArray);
	NEURUS_THEME_TOKEN(portCube);
	NEURUS_THEME_TOKEN(portVector2);
	NEURUS_THEME_TOKEN(portVector3);
	NEURUS_THEME_TOKEN(portVector4);
	NEURUS_THEME_TOKEN(portScalar);
	NEURUS_THEME_TOKEN(portInteger);
	NEURUS_THEME_TOKEN(portDepth);
	NEURUS_THEME_TOKEN(portLogical);
	#undef NEURUS_THEME_TOKEN
	return sheet;
}

} // namespace neurus
