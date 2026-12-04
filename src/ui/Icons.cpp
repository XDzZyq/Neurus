#include "ui/Icons.hpp"
#include "scene/ObjectID.hpp"

#include <QApplication>
#include <QIconEngine>
#include <QPainter>
#include <QPalette>
#include <QPixmap>

#include <utility>

namespace neurus
{
namespace
{

QString iconPath(const std::string& name)
{
	QString path = QString::fromStdString(name);
	path.replace(QLatin1Char(':'), QLatin1Char('/'));
	return QStringLiteral(":/icons/%1.svg").arg(path);
}

class PaletteIconEngine final : public QIconEngine
{
public:
	PaletteIconEngine(QIcon on, QIcon off, const QColor& color = QColor())
		: m_on(std::move(on)), m_off(std::move(off)), m_color(color) {}

	QIconEngine* clone() const override { return new PaletteIconEngine(m_on, m_off, m_color); }
	QString key() const override { return QStringLiteral("neurus.palette.svg"); }
	bool isNull() override { return m_on.isNull() && m_off.isNull(); }

	void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State state) override
	{
		const qreal ratio = painter->device()->devicePixelRatioF();
		painter->drawPixmap(rect, Render(rect.size(), ratio, mode, state));
	}

	QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
	{
		return Render(size, 1.0, mode, state);
	}

	QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state, qreal scale) override
	{
		return Render(size, scale, mode, state);
	}

private:
	QPixmap Render(const QSize& size, qreal ratio, QIcon::Mode mode, QIcon::State state) const
	{
		const auto group = mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active;
		const auto role = mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::Text;
		const QColor color = m_color.isValid() && mode != QIcon::Disabled
			? m_color : QApplication::palette().color(group, role);
		if (!m_cachedPixmap.isNull() && m_cachedSize == size && m_cachedRatio == ratio
			&& m_cachedState == state && m_cachedColor == color)
			return m_cachedPixmap;

		const QIcon& source = state == QIcon::On ? m_on : m_off;
		QPixmap result = source.pixmap(size, ratio, QIcon::Normal, QIcon::Off);
		if (result.isNull())
			return result;
		{
			QPainter tint(&result);
			tint.setCompositionMode(QPainter::CompositionMode_SourceIn);
			tint.fillRect(result.rect(), color);
		}
		m_cachedSize = size;
		m_cachedRatio = ratio;
		m_cachedState = state;
		m_cachedColor = color;
		m_cachedPixmap = result;
		return result;
	}

	QIcon m_on;
	QIcon m_off;
	QColor m_color;
	// One entry per icon bounds memory even during continuous resizing.
	mutable QPixmap m_cachedPixmap;
	mutable QSize m_cachedSize;
	mutable qreal m_cachedRatio = 0.0;
	mutable QIcon::State m_cachedState = QIcon::Off;
	mutable QColor m_cachedColor;
};

} // namespace

QIcon Icons::GetIcon(const std::string& name)
{
	QIcon source(iconPath(name));
	return QIcon(new PaletteIconEngine(source, source));
}

QIcon Icons::GetIconPair(const std::string& name_on, const std::string& name_off, const QColor& color)
{
	return QIcon(new PaletteIconEngine(QIcon(iconPath(name_on)), QIcon(iconPath(name_off)), color));
}

QIcon Icons::ObjectIcon(int goType)
{
	switch (ObjectID::GOType(goType))
	{
	case ObjectID::GOType::GO_CAM: return GetIcon("scene:camera");
	case ObjectID::GOType::GO_LIGHT: return GetIcon("scene:light");
	case ObjectID::GOType::GO_MESH: return GetIcon("scene:mesh");
	default: return GetIcon("scene:mesh");
	}
}

} // namespace neurus
