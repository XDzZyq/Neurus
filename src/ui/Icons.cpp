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
	PaletteIconEngine(QIcon on, QIcon off)
		: m_on(std::move(on)), m_off(std::move(off)) {}

	QIconEngine* clone() const override { return new PaletteIconEngine(m_on, m_off); }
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
		const QIcon& source = state == QIcon::On ? m_on : m_off;
		QPixmap result = source.pixmap(size, ratio, QIcon::Normal, QIcon::Off);
		if (result.isNull())
			return result;
		const auto group = mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active;
		const auto role = mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::Text;
		QPainter tint(&result);
		tint.setCompositionMode(QPainter::CompositionMode_SourceIn);
		tint.fillRect(result.rect(), QApplication::palette().color(group, role));
		return result;
	}

	QIcon m_on;
	QIcon m_off;
};

} // namespace

QIcon Icons::GetIcon(const std::string& name)
{
	QIcon source(iconPath(name));
	return QIcon(new PaletteIconEngine(source, source));
}

QIcon Icons::GetIconPair(const std::string& name_on, const std::string& name_off)
{
	return QIcon(new PaletteIconEngine(QIcon(iconPath(name_on)), QIcon(iconPath(name_off))));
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
