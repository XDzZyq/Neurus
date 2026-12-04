#pragma once

#include <QColor>
#include <QMap>
#include <QObject>
#include <QPalette>
#include <QString>

namespace neurus
{

/** @brief Semantic UI colors; all authored chrome colors live in Theme.cpp. */
struct ThemeColors
{
	QColor window, base, alternateBase, text, mutedText, border;
	QColor active, selected, highlightedText, accentText, hover, separator;
	QColor error, warning, info, success, axisX, axisY, axisZ;
	QColor syntaxKeyword, syntaxType, syntaxPreprocessor, syntaxComment;
	QColor syntaxString, syntaxNumber, syntaxBuiltin, syntaxFunction;
	QColor nodeCanvas, nodeBackground, nodeHeader, nodeInk, nodeAccent;
	QColor nodeGrid, nodeMuted, nodeShadow;
	QColor portImage, portArray, portCube, portVector2, portVector3, portVector4;
	QColor portScalar, portInteger, portDepth, portLogical;
};

/** @brief Returns semantic tokens matching the supplied palette's scheme. */
ThemeColors ColorsFor(const QPalette& palette);

/** @brief Builds the complete application palette for one explicit scheme. */
QPalette ThemePalette(bool dark, const QMap<QString, QString>& overrides = {});

namespace UiMetrics
{
inline constexpr int PANEL_MARGIN = 8;
inline constexpr int SPACING = 6;
inline constexpr int LABEL_WIDTH = 88;
inline constexpr int ANIMATION_MS = 120;
}

/**
 * @brief Explicitly owned application theme, following OS changes in auto mode.
 *
 * UIManager owns this object and fans themeChanged out to its panels. The object
 * changes Qt's application palette and stylesheet only in response to settings
 * or OS events; it does no per-frame work and never applies graphics effects.
 */
class Theme : public QObject
{
	Q_OBJECT

public:
	explicit Theme(QObject* parent = nullptr);

	/** @brief Selects auto, light or dark; invalid codes resolve to auto. */
	void SetMode(const QString& mode);
	QString Mode() const { return m_mode; }

	/** @brief Replaces one scheme's color overrides; an empty map restores defaults. */
	void SetStyleColors(const QString& scheme, const QMap<QString, QString>& colors);
	const QMap<QString, QString>& StyleColors(const QString& scheme) const;

	/** @brief Disables motion globally; true by default for standalone widget tests. */
	void SetReducedMotion(bool reduced);
	bool ReducedMotion() const { return m_reducedMotion; }

signals:
	void themeChanged();
	void reducedMotionChanged(bool reduced);

private:
	void Apply();

	QString m_mode;
	QMap<QString, QString> m_lightColors, m_darkColors;
	bool m_reducedMotion = true;
	bool m_changingMode = false;
	bool m_applied = false;
	bool m_dark = false;
};

} // namespace neurus
