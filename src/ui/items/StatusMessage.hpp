#pragma once

#include <QLabel>

class QGraphicsOpacityEffect;
class QPropertyAnimation;
class QTimer;

namespace neurus
{

/** @brief Interruptible status feedback; opacity applies only to this text label. */
class StatusMessage : public QLabel
{
	Q_OBJECT

public:
	explicit StatusMessage(QWidget* parent = nullptr);
	/** @brief Replaces current feedback and restarts its three-second lifetime. */
	void ShowMessage(const QString& message);
	/** @brief Uses immediate transitions when reduced motion is enabled. */
	void SetReducedMotion(bool reduced);

private:
	void FadeTo(qreal opacity);
	QGraphicsOpacityEffect* m_opacity = nullptr;
	QPropertyAnimation* m_animation = nullptr;
	QTimer* m_expiry = nullptr;
	bool m_reducedMotion = true;
};

} // namespace neurus
