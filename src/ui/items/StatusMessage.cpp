#include "ui/items/StatusMessage.hpp"
#include "ui/utils/Theme.hpp"

#include <QGraphicsOpacityEffect>
#include <QPropertyAnimation>
#include <QTimer>

namespace neurus
{

StatusMessage::StatusMessage(QWidget* parent)
	: QLabel(parent)
	, m_opacity(new QGraphicsOpacityEffect(this))
	, m_animation(new QPropertyAnimation(m_opacity, "opacity", this))
	, m_expiry(new QTimer(this))
{
	setObjectName(QStringLiteral("statusMessage"));
	setTextFormat(Qt::PlainText);
	setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
	setGraphicsEffect(m_opacity);
	m_opacity->setOpacity(1.0);
	m_opacity->setEnabled(false);
	m_animation->setDuration(UiMetrics::ANIMATION_MS);
	m_animation->setEasingCurve(QEasingCurve::OutCubic);
	// One expiry per message, never a repaint loop. Qt drives the fade itself.
	m_expiry->setSingleShot(true);
	connect(m_expiry, &QTimer::timeout, this, [this]() {
		if (m_reducedMotion)
		{
			clear();
			setToolTip({});
		}
		else
			FadeTo(0.0);
	});
	connect(m_animation, &QPropertyAnimation::finished, this, [this]() {
		if (m_opacity->opacity() == 0.0)
		{
			clear();
			setToolTip({});
		}
	});
}

void StatusMessage::ShowMessage(const QString& message)
{
	m_animation->stop();
	if (text().isEmpty())
		m_opacity->setOpacity(0.0);
	setText(message);
	setToolTip(message);
	if (m_reducedMotion)
		m_opacity->setOpacity(1.0);
	else
		FadeTo(1.0);
	m_expiry->start(3000 - (m_reducedMotion ? 0 : UiMetrics::ANIMATION_MS));
}

void StatusMessage::SetReducedMotion(bool reduced)
{
	m_reducedMotion = reduced;
	if (reduced)
	{
		m_animation->stop();
		m_opacity->setOpacity(1.0);
		if (!m_expiry->isActive())
		{
			clear();
			setToolTip({});
		}
	}
	m_opacity->setEnabled(!reduced);
}

void StatusMessage::FadeTo(qreal opacity)
{
	m_animation->stop();
	m_animation->setStartValue(m_opacity->opacity());
	m_animation->setEndValue(opacity);
	m_animation->start();
}

} // namespace neurus
