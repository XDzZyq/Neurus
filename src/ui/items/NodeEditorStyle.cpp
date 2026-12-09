#include "ui/items/NodeEditorStyle.hpp"
#include "ui/models/ShaderComputationModel.hpp"

#include <QtNodes/BasicGraphicsScene>
#include <QtNodes/DefaultNodePainter>
#include <QtNodes/NodeData>
#include <QtNodes/internal/ConnectionGraphicsObject.hpp>
#include <QtNodes/internal/DefaultConnectionPainter.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QFontMetricsF>
#include <QIcon>
#include <QPainterPath>
#include <QWidget>

#include <algorithm>
#include <memory>

namespace neurus::node_editor_style {
namespace {

using namespace QtNodes;

QColor themeColor(const QWidget& widget, const char* property)
{
	return widget.property(property).value<QColor>();
}

void drawHeading(QPainter& painter, QRectF area, QString text, bool title, const QColor& color)
{
	painter.save();
	QFont font = painter.font();
	font.setBold(title);
	painter.setFont(font);
	painter.setPen(color);
	painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine,
	                 QFontMetricsF(font).elidedText(text, Qt::ElideRight, area.width()));
	painter.restore();
}

class CardPainter final : public DefaultNodePainter
{
public:
	explicit CardPainter(const QWidget& theme) : m_theme(theme) {}

	void paint(QPainter* painter, NodeGraphicsObject& item) const override
	{
		const auto id = item.nodeId();
		const auto& model = item.graphModel();
		auto& geometry = item.nodeScene()->nodeGeometry();
		const QRectF body(QPointF{}, geometry.size(id));
		const qreal spacing = geometry.getPortSpacing();
		const bool hasTitle = model.nodeData(id, NodeRole::CaptionVisible).toBool();
		const bool hasLabel = model.nodeData(id, NodeRole::LabelVisible).toBool();
		const qreal headerHeight = std::min(body.height(), geometry.captionRect(id).height() +
			geometry.labelRect(id).height() + spacing + (hasLabel ? spacing / 2 : 0));
		const QRectF header(0, 0, body.width(), headerHeight);
		const auto ink = themeColor(m_theme, "inkColor");
		const auto accent = themeColor(m_theme, "accentColor");
		const auto background = themeColor(m_theme, "nodeBackground");
		const auto muted = themeColor(m_theme, "mutedText");
		const auto headingInk = item.isSelected() ? themeColor(m_theme, "accentText") : ink;
		const auto headingMuted = item.isSelected() ? headingInk : muted;
		const auto* shader = dynamic_cast<const ShaderComputationModel*>(&model);
		const qreal radius = m_theme.property("nodeRadius").toDouble();

		painter->save();
		painter->setRenderHint(QPainter::Antialiasing);
		QPainterPath outline;
		outline.addRoundedRect(body, radius, radius);
		painter->fillPath(outline.translated(2, 3), themeColor(m_theme, "shadowColor"));
		painter->fillPath(outline, background);
		if (hasTitle || hasLabel)
		{
			painter->save();
			painter->setClipPath(outline, Qt::IntersectClip);
			painter->fillRect(header, item.isSelected() ? accent : themeColor(m_theme, "nodeHeader"));
			painter->setPen(QPen(themeColor(m_theme, "gridColor"), 1));
			painter->drawLine(header.bottomLeft(), header.bottomRight());
			painter->restore();
			QRectF row = header.adjusted(spacing, 0, -spacing, 0);
			const auto icon = model.nodeData(id, HEADER_ICON_ROLE).value<QIcon>();
			if (!icon.isNull())
			{
				const qreal side = std::min(20.0, header.height());
				const qreal margin = (header.height() - side) / 2;
				const QRectF iconRect(header.right() - margin - side, header.top() + margin, side, side);
				const qreal scale = painter->device()->devicePixelRatioF() * painter->worldTransform().m11();
				auto pixmap = icon.pixmap(QSize(20, 20), std::max(1.0, scale));
				QPainter tint(&pixmap);
				tint.setCompositionMode(QPainter::CompositionMode_SourceIn);
				tint.fillRect(pixmap.rect(), headingInk);
				tint.end();
				painter->drawPixmap(iconRect, pixmap, QRectF(pixmap.rect()));
				row.setRight(iconRect.left() - spacing / 2);
			}
			if (hasTitle && hasLabel)
				row.setHeight(headerHeight / 2);
			if (hasTitle)
				drawHeading(*painter, row, model.nodeData(id, NodeRole::Caption).toString(), true, headingInk);
			if (hasLabel)
			{
				if (hasTitle)
					row.translate(0, row.height());
				drawHeading(*painter, row, model.nodeData(id, NodeRole::Label).toString(), false, headingMuted);
			}
		}
		if (shader)
		{
			const auto* node = shader->GraphNode(id);
			if (node && !node->variableTag.empty())
			{
				const auto tag = QString::fromStdString(node->variableTag);
				const qreal width = std::min<qreal>(body.width() - 2 * spacing,
					QFontMetricsF(painter->font()).horizontalAdvance(tag) + 16);
				const QRectF tab(spacing, -17, width, 19);
				QPainterPath shape;
				shape.addRoundedRect(tab, 4, 4);
				painter->fillPath(shape, item.isSelected() ? accent : themeColor(m_theme, "nodeHeader"));
				painter->setPen(QPen(item.isSelected() ? accent : themeColor(m_theme, "gridColor"), 1));
				painter->drawPath(shape);
				drawHeading(*painter, tab.adjusted(8, 0, -8, 0), tag, false, headingInk);
			}
		}
		if (shader && shader->GraphNode(id)->kind == ShaderNodeKind::Input)
		{
			const auto count = model.nodeData(id, NodeRole::OutPortCount).toUInt();
			for (PortIndex first = 0; first < count;)
			{
				const auto* socket = shader->Socket(id, PortType::Out, first);
				PortIndex last = first;
				while (last + 1 < count)
				{
					if (shader->SourceGroupKey(id, last + 1) != shader->SourceGroupKey(id, first)) break;
					++last;
				}
				if (!socket->sourceStorage.empty())
				{
					const qreal gap = ShaderComputationModel::kSourceGroupGap;
					auto color = socket->sourceStorage == "Push Constants" ? accent
						: socket->sourceStorage == "Uniform Buffer" ? themeColor(m_theme, "vector3Color") : muted;
					const qreal firstY = geometry.portPosition(id, PortType::Out, first).y();
					const qreal top = first == 0 ? header.bottom() + gap : firstY - spacing / 2 - gap;
					const qreal bottom = last + 1 == count ? body.bottom() - gap
						: geometry.portPosition(id, PortType::Out, last + 1).y() - spacing / 2 - 2 * gap;
					QRectF band(gap, top, body.width() - 2 * gap, bottom - top);
					color.setAlpha(24);
					painter->setPen(Qt::NoPen);
					painter->setBrush(color);
					painter->drawRoundedRect(band, 4, 4);
					const qreal titleHeight = QFontMetricsF(painter->font()).height() + 2;
					const QRectF caption(gap + 4, firstY - titleHeight / 2, body.width() * 0.38, titleHeight);
					drawHeading(*painter, caption, shader->SourceGroupCaption(id, first), false, muted);
				}
				first = last + 1;
			}
		}
		painter->strokePath(outline, QPen(ink, item.isSelected() ? 2.0 : 1.25));

		for (auto side : {PortType::In, PortType::Out})
		{
			const auto countRole = side == PortType::In ? NodeRole::InPortCount : NodeRole::OutPortCount;
			const auto count = model.nodeData(id, countRole).toUInt();
			for (PortIndex i = 0; i < count; ++i)
			{
				const QPointF center = geometry.portPosition(id, side, i);
				const auto type = model.portData(id, side, i, PortRole::DataType).value<NodeDataType>();
				const bool mutedRoot = shader && side == PortType::Out
					&& (shader->IsBlockRootSocket(id, i) || shader->IsGroupHeaderSocket(id, i));
				if (item.isSelected() && !mutedRoot)
				{
					painter->setPen(Qt::NoPen);
					painter->setBrush(accent);
					painter->drawEllipse(center, 7, 7);
				}
				painter->setPen(QPen(mutedRoot ? muted : ink, 1.4));
				painter->setBrush(mutedRoot ? muted : DataTypeColor(m_theme, type.id));
				painter->drawEllipse(center, 4.5, 4.5);
				const bool connected = !model.connections(id, side, i).empty();
				if (connected)
				{
					painter->setPen(Qt::NoPen);
					painter->setBrush(background);
					painter->drawEllipse(center, 2.1, 2.1);
				}
				const auto caption = model.portData(id, side, i, PortRole::CaptionVisible).toBool()
					? model.portData(id, side, i, PortRole::Caption).toString()
					: model.portData(id, side, i, PortRole::DataType).value<NodeDataType>().name;
				painter->setPen(connected ? ink : muted);
				painter->drawText(geometry.portTextPosition(id, side, i), caption);
				if (shader && side == PortType::In && shader->HasInlineSlider(id, i))
				{
					const auto track = shader->InlineSliderRect(id, i, geometry, QFontMetricsF(painter->font()));
					const auto [minimum, maximum] = shader->InlineSliderBounds(id, i);
					const double value = QString::fromStdString(shader->Socket(id, side, i)->defaultValue).toDouble();
					const qreal fraction = std::clamp((value - minimum) / (maximum - minimum), 0.0, 1.0);
					painter->setPen(QPen(muted, 2.0));
					painter->drawLine(track.center().x() - track.width() / 2, track.center().y(),
						track.center().x() + track.width() / 2, track.center().y());
					painter->setPen(Qt::NoPen);
					painter->setBrush(accent);
					painter->drawEllipse(QPointF(track.left() + fraction * track.width(), track.center().y()), 4, 4);
				}
			}
		}
		drawValidationIcon(painter, item);
		painter->restore();
	}

private:
	const QWidget& m_theme;
};

class WirePainter final : public DefaultConnectionPainter
{
public:
	explicit WirePainter(const QWidget& theme) : m_theme(theme) {}

	void paint(QPainter* painter, const ConnectionGraphicsObject& item) const override
	{
		const auto& id = item.connectionId();
		auto* scene = item.nodeScene();
		const auto* from = scene->nodeGraphicsObject(id.outNodeId);
		const auto* to = scene->nodeGraphicsObject(id.inNodeId);
		const auto [first, second] = item.pointsC1C2();
		QPainterPath curve(item.out());
		curve.cubicTo(first, second, item.in());
		painter->save();
		painter->setRenderHint(QPainter::Antialiasing);
		const qreal width = m_theme.property("wireWidth").toDouble();
		const auto type = scene->graphModel().portData(id.outNodeId, PortType::Out, id.outPortIndex,
		                                             PortRole::DataType).value<NodeDataType>();
		if (item.isSelected() || (from && from->isSelected()) || (to && to->isSelected()))
			painter->strokePath(curve, QPen(themeColor(m_theme, "accentColor"), width + 3.4, Qt::SolidLine, Qt::RoundCap));
		painter->strokePath(curve, QPen(DataTypeColor(m_theme, type.id), width, Qt::SolidLine, Qt::RoundCap));
		painter->restore();
	}

private:
	const QWidget& m_theme;
};

} // namespace

QColor DataTypeColor(const QWidget& theme, const QString& type)
{
	const auto name = type.toLower();
	const char* property = "inkColor";
	if (name == "logical" || name == "bool" || name.startsWith("bvec"))
		property = "logicalColor";
	else if (name.startsWith("d16_") || name.startsWith("d24_") || name.startsWith("d32_")
	         || name.contains("shadow"))
		property = "depthColor";
	else if (name.contains("sampler") || name.contains("image"))
		property = name.contains("cube") ? "cubeColor" : name.contains("array") ? "arrayColor" : "imageColor";
	else if (name == "int" || name == "uint" || name.startsWith("ivec") || name.startsWith("uvec"))
		property = "integerColor";
	else if (name == "vec2" || name == "dvec2")
		property = "vector2Color";
	else if (name == "vec3" || name == "dvec3")
		property = "vector3Color";
	else if (name == "vec4" || name == "dvec4")
		property = "vector4Color";
	else if (name == "float" || name == "double")
		property = "scalarColor";
	return themeColor(theme, property);
}

void InstallPainters(QtNodes::BasicGraphicsScene& scene, const QWidget& theme)
{
	scene.setNodePainter(std::make_unique<CardPainter>(theme));
	scene.setConnectionPainter(std::make_unique<WirePainter>(theme));
}

} // namespace neurus::node_editor_style
