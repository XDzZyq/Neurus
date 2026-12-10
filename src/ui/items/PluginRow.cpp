#include "items/PluginRow.hpp"

#include "ui/Icons.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"

#include <QAbstractButton>
#include <QFontMetrics>
#include <QHBoxLayout>
#include <QLabel>
#include <QPainter>
#include <QSignalBlocker>
#include <QToolButton>

namespace neurus
{
namespace
{

class PluginSwitch final : public QAbstractButton
{
public:
	explicit PluginSwitch(QWidget* parent) : QAbstractButton(parent)
	{
		setCheckable(true);
		setFixedSize(44, 28);
		setCursor(Qt::PointingHandCursor);
	}

protected:
	void paintEvent(QPaintEvent*) override
	{
		QPainter painter(this);
		painter.setRenderHint(QPainter::Antialiasing);
		const ThemeColors colors = ColorsFor(palette());
		const QColor track = isEnabled()
			? (isChecked() ? colors.active : colors.mutedText) : colors.border;
		painter.setPen(Qt::NoPen);
		painter.setBrush(track);
		painter.drawRoundedRect(rect().adjusted(1, 2, -1, -2), 12, 12);
		painter.setBrush(colors.base);
		painter.drawEllipse(QRect(isChecked() ? 20 : 4, 4, 20, 20));
	}
};

QToolButton* iconButton(QWidget* parent, const char* objectName, const char* icon)
{
	auto* button = new QToolButton(parent);
	button->setObjectName(QString::fromLatin1(objectName));
	button->setFixedSize(34, 32);
	button->setIconSize(QSize(20, 20));
	button->setIcon(Icons::GetIcon(icon));
	button->setCursor(Qt::PointingHandCursor);
	return button;
}

} // namespace

PluginRow::PluginRow(QWidget* parent) : QWidget(parent)
{
	setObjectName(QStringLiteral("pluginRow"));
	setFixedHeight(46);
	auto* layout = new QHBoxLayout(this);
	layout->setContentsMargins(6, 6, 6, 8);
	layout->setSpacing(8);
	m_name = new QLabel(this);
	m_namespace = new QLabel(this);
	m_versionLabel = new QLabel(this);
	m_name->setFixedWidth(125);
	m_namespace->setFixedWidth(85);
	m_versionLabel->setFixedWidth(70);
	layout->addWidget(m_name);
	layout->addWidget(m_namespace);
	layout->addWidget(m_versionLabel);
	layout->addStretch(1);
	m_update = iconButton(this, "pluginUpdate", "general:update");
	m_update->setEnabled(false);
	m_settings = iconButton(this, "pluginSettings", "general:settings");
	m_switch = new PluginSwitch(this);
	m_switch->setObjectName(QStringLiteral("pluginEnable"));
	m_uninstall = iconButton(this, "pluginUninstall", "general:cancel");
	layout->addWidget(m_update);
	layout->addWidget(m_settings);
	layout->addWidget(m_switch);
	layout->addWidget(m_uninstall);
	connect(m_settings, &QToolButton::clicked, this,
		[this] { emit actionRequested("config", m_nameSpace); });
	connect(m_uninstall, &QToolButton::clicked, this,
		[this] { emit actionRequested("uninstall", m_nameSpace); });
	connect(m_switch, &QAbstractButton::toggled, this,
		[this](bool enabled) { emit actionRequested(enabled ? "enable" : "disable", m_nameSpace); });
	Retranslate();
}

void PluginRow::paintEvent(QPaintEvent*)
{
	QPainter painter(this);
	painter.setPen(ColorsFor(palette()).separator);
	painter.drawLine(0, height() - 1, width() - 1, height() - 1);
}

void PluginRow::Bind(const plugin::PluginDescriptor& descriptor, bool busy)
{
	if (m_nameSpace != descriptor.nameSpace || m_displayName != descriptor.displayName)
	{
		m_nameSpace = descriptor.nameSpace;
		m_displayName = descriptor.displayName;
		const QString displayName = QString::fromStdString(m_displayName);
		const QString provider = QString::fromStdString(m_nameSpace);
		m_name->setText(m_name->fontMetrics().elidedText(displayName, Qt::ElideRight, m_name->width()));
		m_name->setToolTip(displayName);
		m_namespace->setText(m_namespace->fontMetrics().elidedText(provider, Qt::ElideRight, m_namespace->width()));
		m_namespace->setToolTip(provider);
	}
	if (m_version != descriptor.version)
	{
		m_version = descriptor.version;
		const QString version = QString::fromStdString(m_version);
		m_versionLabel->setText(m_versionLabel->fontMetrics().elidedText(version, Qt::ElideRight, m_versionLabel->width()));
		m_versionLabel->setToolTip(version);
	}
	if (m_desiredEnabled != descriptor.desiredEnabled || m_switch->isChecked() != descriptor.desiredEnabled)
	{
		m_desiredEnabled = descriptor.desiredEnabled;
		QSignalBlocker blocker(m_switch);
		m_switch->setChecked(m_desiredEnabled);
	}
	if (m_diagnostic != descriptor.diagnostic || m_activeEnabled != descriptor.activeEnabled
	    || m_pendingRestart != descriptor.pendingRestart)
	{
		m_diagnostic = descriptor.diagnostic;
		m_activeEnabled = descriptor.activeEnabled;
		m_pendingRestart = descriptor.pendingRestart;
		UpdateStateTooltip();
	}
	if (m_busy != busy)
	{
		m_busy = busy;
		for (auto* button : {m_settings, m_uninstall}) button->setEnabled(!busy);
		m_switch->setEnabled(!busy);
	}
}

void PluginRow::Retranslate()
{
	auto& i18n = I18n::instance();
	m_update->setToolTip(i18n.translate("Provider updates are not available yet"));
	m_settings->setToolTip(i18n.translate("Open Configuration"));
	m_uninstall->setToolTip(i18n.translate("Uninstall"));
	m_switch->setAccessibleName(i18n.translate("Enable"));
	m_namespace->setAccessibleName(i18n.translate("Provider"));
	UpdateStateTooltip();
}

void PluginRow::UpdateStateTooltip()
{
	QString state = m_pendingRestart ? I18n::instance().translate("Restart required")
		: I18n::instance().translate(m_activeEnabled ? "Enabled" : "Disabled");
	if (!m_diagnostic.empty()) state = I18n::instance().translate("Unavailable");
	const QString details = state + (m_diagnostic.empty() ? QString()
		: QStringLiteral("\n") + QString::fromStdString(m_diagnostic));
	setToolTip(details);
	m_switch->setToolTip(details);
}

} // namespace neurus
