#include "UIManager.hpp"
#include "Icons.hpp"
#include "panels/LogPanel.hpp"
#include "panels/ShaderGraphEditor.hpp"
#include "panels/Outliner.hpp"
#include "panels/PreferencesDialog.hpp"
#include "ui/panels/PluginPreferences.hpp"
#include "panels/ProfilingPanel.hpp"
#include "panels/PropertyPanel.hpp"
#include "panels/RenderConfigPanel.hpp"
#include "panels/ScriptConsolePanel.hpp"
#include "panels/ShaderEditorPanel.hpp"
#include "panels/Viewport.hpp"
#include "ui/UIContext.hpp"
#include "ui/utils/I18n.hpp"
#include "ui/utils/Theme.hpp"
#include "ui/utils/StyleSheet.hpp"
#include "ui/items/StatusMessage.hpp"

#include "core/Log.hpp"
#include "ui/events/UIEvents.hpp"
#include "editor/operations/HistoryView.hpp"

#include <QApplication>
#include <QAction>
#include <QEvent>
#include <QFileDialog>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QStatusBar>

#include <DockManager.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <DockAreaWidget.h>
#include <FloatingDockContainer.h>

#include <memory>

namespace neurus {

// =========================================================================
// Constructor / Destructor
// =========================================================================

UIManager::UIManager(const QString& language, int targetFps,
                       const ScriptPreferencesUi& script,
                       const QString& preferencesPath, QWidget* parent)
	: QMainWindow(parent)
	, win_currentLanguage(language)
	, win_targetFps(targetFps)
	, win_scriptPreferences(script)
	, win_preferencesPath(preferencesPath)
{
	Icons::Initialize();
	win_theme = new Theme(this);

	setWindowTitle("Neurus");
	resize(1600, 900);

	ads::CDockManager::setConfigFlag(ads::CDockManager::OpaqueSplitterResize, true);
	ads::CDockManager::setConfigFlag(ads::CDockManager::FocusHighlighting, true);

	win_dockManager = new ads::CDockManager(this);
	win_dockManager->setStylesheetColorSchemeBehavior(ads::CDockManager::FollowApplicationPalette);
	// Create the status bar up front. QMainWindow::statusBar() creates it on
	// first use, and the first error notification would then shrink the dock
	// area and refit every splitter, so the layout of a just-opened project
	// would no longer match its saved state and the project would read dirty.
	win_statusMessage = new StatusMessage(statusBar());
	statusBar()->addWidget(win_statusMessage, 1);

	CreateDocks();
	CreateMenus();
	connect(win_theme, &Theme::themeChanged, this, &UIManager::RestyleAll);
	connect(win_theme, &Theme::reducedMotionChanged, this, [this](bool reduced) {
		win_statusMessage->SetReducedMotion(reduced);
		if (auto* outliner = GetPanel<Outliner>())
			outliner->SetReducedMotion(reduced);
	});
	RestyleAll();

	// Language switch retranslates the whole window immediately, no restart.
	connect(&I18n::instance(), &I18n::languageChanged,
	        this, &UIManager::RetranslateAll);

	// Apply the startup language (menus were built with English literals).
	RetranslateAll();
}

UIManager::UIManager(const QString& language, int targetFps,
                     const QString& preferencesPath, QWidget* parent)
	: UIManager(language, targetFps, ScriptPreferencesUi{}, preferencesPath, parent)
{
}

UIManager::~UIManager()
{
	// Release panel/dock pointers before Qt parent-child cleanup destroys them.
	win_panels.clear();
	win_docks.clear();
}

void UIManager::SetTheme(const QString& mode)
{
	win_theme->SetMode(mode);
	if (win_preferencesDialog)
		win_preferencesDialog->SyncAppearance(win_theme->Mode(), win_theme->ReducedMotion());
}

void UIManager::SetReducedMotion(bool reduced)
{
	win_theme->SetReducedMotion(reduced);
	if (win_preferencesDialog)
		win_preferencesDialog->SyncAppearance(win_theme->Mode(), win_theme->ReducedMotion());
}

void UIManager::SetStyleColors(const QString& scheme, const QMap<QString, QString>& colors)
{
	win_theme->SetStyleColors(scheme, colors);
	if (win_preferencesDialog)
		win_preferencesDialog->SyncStyleColors(scheme, win_theme->StyleColors(scheme));
}

void UIManager::RestyleAll()
{
	// The window may still be unpolished during the first theme application.
	const QString tabStyle = LoadStyleSheet(QStringLiteral(":/theme/dock_tab.qss"), QApplication::palette());
	for (const auto& [type, dock] : win_docks)
		dock->tabWidget()->setStyleSheet(tabStyle);
	for (const auto& [type, widget] : win_panels)
		if (auto* panel = qobject_cast<UIPanel*>(widget))
			panel->Restyle();
}

// =========================================================================
// Viewport accessors
// =========================================================================

NativeWindowHandle UIManager::getViewportHwnd() const
{
	auto* vp = GetPanel<Viewport>();
	return vp ? vp->hwnd() : nullptr;
}

int UIManager::getViewportWidth() const
{
	auto* vp = GetPanel<Viewport>();
	return vp ? vp->width() : 0;
}

int UIManager::getViewportHeight() const
{
	auto* vp = GetPanel<Viewport>();
	return vp ? vp->height() : 0;
}

// =========================================================================
// Refresh – push UIContext to all registered panels
// =========================================================================

void UIManager::Refresh(const UIContext& ctx)
{
	if (ctx.plugins && (ctx.plugins->generation != win_plugins.generation
	                    || ctx.plugins->diagnostic != win_plugins.diagnostic))
	{
		win_plugins = *ctx.plugins;
		if (win_preferencesDialog) win_preferencesDialog->PluginsPage()->Refresh(win_plugins);
	}
	// Cache the latest undo/redo labels so the Edit submenus can display the
	// stacks on demand (the snapshot pointer is only valid for this call).
	if (const auto* history = ctx.history)
	{
		win_undoLabels.clear();
		for (const auto& label : history->undo)
			win_undoLabels.push_back(QString::fromStdString(label));

		win_redoLabels.clear();
		for (const auto& label : history->redo)
			win_redoLabels.push_back(QString::fromStdString(label));

		// Grey out an empty submenu, matching how Undo/Redo normally disable.
		if (win_undoMenu)
			win_undoMenu->menuAction()->setEnabled(!win_undoLabels.isEmpty());
		if (win_redoMenu)
			win_redoMenu->menuAction()->setEnabled(!win_redoLabels.isEmpty());
	}

	for (auto& [type, widget] : win_panels)
	{
		auto* panel = qobject_cast<UIPanel*>(widget);
		panel->Refresh(ctx);
	}
}

// =========================================================================
// Edit menu Undo/Redo submenus — populate the stack list before showing
// =========================================================================

void UIManager::PopulateUndoMenu()
{
	for (QAction* item : win_undoItems)
	{
		win_undoMenu->removeAction(item);
		delete item;
	}
	win_undoItems.clear();

	// Newest first: the top row is the next Ctrl+Z target. View-only (disabled).
	for (auto it = win_undoLabels.crbegin(); it != win_undoLabels.crend(); ++it)
	{
		auto* item = new QAction(*it, win_undoMenu);
		item->setEnabled(false);
		win_undoMenu->addAction(item);
		win_undoItems.push_back(item);
	}
}

void UIManager::PopulateRedoMenu()
{
	for (QAction* item : win_redoItems)
	{
		win_redoMenu->removeAction(item);
		delete item;
	}
	win_redoItems.clear();

	// Replay order: the top row is the next Ctrl+Y target. View-only (disabled).
	for (const QString& label : win_redoLabels)
	{
		auto* item = new QAction(label, win_redoMenu);
		item->setEnabled(false);
		win_redoMenu->addAction(item);
		win_redoItems.push_back(item);
	}
}

// =========================================================================
// Menus
// =========================================================================

void UIManager::CreateMenus()
{
	auto& i18n = I18n::instance();

	// Translated-menu helpers: create a menu/action with the current-language
	// text and register (action, key) so RetranslateAll() can re-apply texts
	// on language switches.
	auto addMenu = [this, &i18n](auto* parent, const char* key) -> QMenu* {
		auto* menu = parent->addMenu(i18n.translate(key));
		win_menuItems.emplace_back(menu->menuAction(), key);
		return menu;
	};
	auto trAction = [this, &i18n](auto* parent, const char* key) -> QAction* {
		auto* action = parent->addAction(i18n.translate(key));
		win_menuItems.emplace_back(action, key);
		return action;
	};

	auto* fileMenu = addMenu(menuBar(), N_("&File"));

	auto* newAction = trAction(fileMenu, N_("&New"));
	newAction->setShortcut(QKeySequence("Ctrl+N"));
	connect(newAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestProjectNew();
	});

	auto* openAction = trAction(fileMenu, N_("&Open..."));
	openAction->setShortcut(QKeySequence("Ctrl+O"));
	connect(openAction, &QAction::triggered, []() {
		QString path = QFileDialog::getOpenFileName(
			nullptr, I18n::instance().translateCtx("Open Project", "Dialog"), QString(),
			I18n::instance().translateCtx("Neurus Project (*.neurus.json)", "Dialog"));
		if (!path.isEmpty())
			neurus::UIEvents::instance().requestProjectOpen(path);
	});

	auto* saveAction = trAction(fileMenu, N_("&Save"));
	saveAction->setShortcut(QKeySequence("Ctrl+S"));
	connect(saveAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestProjectSave();
	});

	auto* saveAsAction = trAction(fileMenu, N_("Save &As..."));
	saveAsAction->setShortcut(QKeySequence("Ctrl+Shift+S"));
	connect(saveAsAction, &QAction::triggered, []() {
		QString path = QFileDialog::getSaveFileName(
			nullptr, I18n::instance().translateCtx("Save Project As", "Dialog"), QString(),
			I18n::instance().translateCtx("Neurus Project (*.neurus.json)", "Dialog"));
		if (!path.isEmpty())
			neurus::UIEvents::instance().requestProjectSaveAs(path);
	});

	fileMenu->addSeparator();

	auto* prefsAction = trAction(fileMenu, N_("&Preferences..."));
	prefsAction->setObjectName(QStringLiteral("preferencesAction"));
	prefsAction->setShortcut(QKeySequence::Preferences);
	connect(prefsAction, &QAction::triggered, this, &UIManager::OpenPreferences);

	fileMenu->addSeparator();

	auto* exitAction = trAction(fileMenu, N_("E&xit"));
	exitAction->setShortcut(QKeySequence::Quit);
	connect(exitAction, &QAction::triggered, qApp, &QApplication::quit);

	auto* viewMenu = addMenu(menuBar(), N_("&View"));

	connect(trAction(viewMenu, N_("Open Render Graph Editor")), &QAction::triggered, this, [this] {
		auto* dock = GetDock(PanelType::NodeEditor);
		dock->toggleView(true);
		dock->raise();
	});

	auto* resetLayoutAction = trAction(viewMenu, N_("Restore &Default Layout"));
	connect(resetLayoutAction, &QAction::triggered, this, &UIManager::RestoreDefaultLayout);

	// Full screen must be reachable and escapable from the menu: with the frame
	// gone there is no other way back. Leaving full screen clears only that
	// flag, so a window that was maximized stays maximized.
	win_fullScreenAction = trAction(viewMenu, N_("&Full Screen"));
	win_fullScreenAction->setCheckable(true);
	win_fullScreenAction->setShortcut(QKeySequence::FullScreen);
	connect(win_fullScreenAction, &QAction::toggled, this, [this](bool on) {
		if (on)
			showFullScreen();
		else
			setWindowState(windowState() & ~Qt::WindowFullScreen);
	});

	auto* editMenu = addMenu(menuBar(), N_("&Edit"));
	win_pluginScripts = addMenu(editMenu, N_("Scripts"));
	win_pluginScripts->setObjectName("pluginScriptsMenu");
	connect(win_pluginScripts, &QMenu::aboutToShow, this, [this] {
		win_pluginScripts->clear();
		for (const auto& plugin : win_plugins.plugins)
		{
			if (!plugin.activeEnabled) continue;
			QMenu* group = nullptr;
			for (const auto& item : plugin.contributions)
			{
				if (item.kind != plugin::ContributionKind::Script) continue;
				if (!group) group = win_pluginScripts->addMenu(QString::fromStdString(plugin.nameSpace));
				auto* action = group->addAction(QString::fromStdString(item.label));
				connect(action, &QAction::triggered, this,
					[this, name = plugin.nameSpace, id = item.id, generation = win_plugins.generation] {
						emit pluginScriptRequested(QString::fromStdString(name), QString::fromStdString(id), generation);
					});
			}
		}
	});

	// Undo/Redo are expandable submenus that reveal their stacks. The trigger
	// actions live on the window so Ctrl+Z / Ctrl+Y work without a menu action.
	auto* undoTrigger = new QAction(this);
	undoTrigger->setShortcut(QKeySequence::Undo);
	connect(undoTrigger, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestUndo();
	});
	addAction(undoTrigger);

	auto* redoTrigger = new QAction(this);
	// QKeySequence::Redo maps to Ctrl+Y on Windows; also bind Ctrl+Shift+Z so
	// the common cross-platform redo chord works everywhere (Issue #43).
	redoTrigger->setShortcuts({ QKeySequence::Redo, QKeySequence("Ctrl+Shift+Z") });
	connect(redoTrigger, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestRedo();
	});
	addAction(redoTrigger);

	win_undoMenu = addMenu(editMenu, N_("&Undo"));
	connect(win_undoMenu, &QMenu::aboutToShow, this, &UIManager::PopulateUndoMenu);

	win_redoMenu = addMenu(editMenu, N_("&Redo"));
	connect(win_redoMenu, &QMenu::aboutToShow, this, &UIManager::PopulateRedoMenu);

	editMenu->addSeparator();

	auto* addMenu2 = addMenu(editMenu, N_("&Add"));

	auto* meshAction = trAction(addMenu2, N_("&Mesh..."));
	meshAction->setShortcut(QKeySequence("Ctrl+Shift+M"));
	connect(meshAction, &QAction::triggered, []() {
		QString path = QFileDialog::getOpenFileName(
			nullptr, I18n::instance().translateCtx("Import Mesh", "Dialog"), QString(),
			I18n::instance().translateCtx("OBJ Files (*.obj)", "Dialog"));
		if (!path.isEmpty())
			neurus::UIEvents::instance().requestMeshImport(path);
	});

	auto* cameraAction = trAction(addMenu2, N_("&Camera"));
	connect(cameraAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestCameraAdd();
	});

	auto* lightSubmenu = addMenu(addMenu2, N_("&Light"));

	auto* pointLightAction = trAction(lightSubmenu, N_("&Point Light"));
	connect(pointLightAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestLightAdd();
	});

	auto* sunLightAction = trAction(lightSubmenu, N_("&Sun Light"));
	connect(sunLightAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestSunLightAdd();
	});

	auto* areaLightAction = trAction(lightSubmenu, N_("&Area Light"));
	connect(areaLightAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestAreaLightAdd();
	});
	auto* spotLightAction = trAction(lightSubmenu, N_("Spo&t Light"));
	connect(spotLightAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestSpotLightAdd();
	});

	auto* toolsMenu = addMenu(menuBar(), N_("&Tools"));

	auto* screenshotAction = trAction(toolsMenu, N_("Take &Screenshot"));
	screenshotAction->setShortcut(QKeySequence("F12"));
	connect(screenshotAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestScreenshot();
	});

	auto* screenshotAllAction = trAction(toolsMenu, N_("Screenshot All &Passes"));
	screenshotAllAction->setShortcut(QKeySequence("Ctrl+F12"));
	connect(screenshotAllAction, &QAction::triggered, []() {
		neurus::UIEvents::instance().requestScreenshotAll();
	});

	// Reuses the "Run Script" key already translated for the console + dialog.
	auto* runScriptAction = trAction(toolsMenu, N_("Run Script"));
	runScriptAction->setObjectName(QStringLiteral("runScriptAction"));
	connect(runScriptAction, &QAction::triggered, this, [this]() {
		const QString path = QFileDialog::getOpenFileName(
			this, I18n::instance().translate("Run Script"), QString(),
			QStringLiteral("Python scripts (*.py);;All files (*)"));
		if (path.isEmpty())
		{
			return;
		}
		if (auto* dock = GetDock(PanelType::ScriptConsole))
		{
			dock->toggleView(true);
		}
		neurus::UIEvents::instance().requestRunScriptFile(path);
	});

	auto* helpMenu = addMenu(menuBar(), N_("&Help"));
	auto* aboutAction = trAction(helpMenu, N_("&About Neurus"));
	connect(aboutAction, &QAction::triggered, this, [this]() {
		QMessageBox::about(this,
			I18n::instance().translateCtx("About Neurus", "Dialog"),
			QString("<h2>Neurus</h2>"
			        "<p>%1</p>"
			        "<p>%2</p>")
				.arg(I18n::instance().translateCtx(
					"A C++20 Vulkan-HPP 1.4 real-time renderer.", "Dialog"))
				.arg(I18n::instance().translateCtx(
					"Version 0.1.0 (Triangle MVP)", "Dialog")));
	});
}

// =========================================================================
// Docks
// =========================================================================

namespace {

/**
 * @brief Fallback dock area for a panel, used by RepairOrphanedDocks().
 *
 * Only the "put it somewhere sensible" placement for a dock the restored
 * layout failed to claim; CreateDocks() keeps its own explicit areas.
 */
ads::DockWidgetArea DefaultDockArea(PanelType type)
{
	switch (type)
	{
	case PanelType::Viewport:
	case PanelType::NodeEditor:
	case PanelType::Outliner:
	case PanelType::ShaderEditor:   return ads::LeftDockWidgetArea;
	case PanelType::PropertyPanel:
	case PanelType::RenderConfig:   return ads::RightDockWidgetArea;
	case PanelType::Profiling:
	case PanelType::Log:
	case PanelType::ScriptConsole:  return ads::BottomDockWidgetArea;
	case PanelType::Count:          break;
	}
	return ads::CenterDockWidgetArea;
}

} // namespace

void UIManager::changeEvent(QEvent* event)
{
	QMainWindow::changeEvent(event);

	if (event->type() != QEvent::WindowStateChange)
		return;

	// Fires for maximize and minimize too, so compare against the tracked state
	// instead of acting on every transition.
	const bool fullScreen = isFullScreen();

	// Keep View > Full Screen in step with a transition we did not initiate.
	// setChecked() with an unchanged value emits no toggled(), so this cannot
	// bounce back into the action's lambda.
	if (win_fullScreenAction && win_fullScreenAction->isChecked() != fullScreen)
		win_fullScreenAction->setChecked(fullScreen);

	if (fullScreen == win_floatingLocked)
		return;

	if (fullScreen)
		DockFloatingPanels();
	SetFloatingLocked(fullScreen);
}

void UIManager::SetFloatingLocked(bool lock)
{
	if (!win_dockManager)
		return;

	// Lock Floatable only: Movable stays available so a panel can still be
	// dragged to a different dock position. With no floatable content at drop
	// time, the panel snaps back instead of becoming a window.
	win_dockManager->lockDockWidgetFeaturesGlobally(
		lock ? ads::CDockWidget::DockWidgetFloatable
		     : ads::CDockWidget::NoDockWidgetFeatures);
	win_floatingLocked = lock;
}

void UIManager::DockFloatingPanels()
{
	if (!win_dockManager)
		return;

	// Collect first: addDockWidget() empties the floating container and deletes
	// it, which would invalidate the list mid-iteration.
	std::vector<ads::CDockWidget*> stranded;
	for (ads::CFloatingDockContainer* container : win_dockManager->floatingWidgets())
	{
		if (!container)
			continue;
		for (ads::CDockWidget* dock : container->dockWidgets())
			if (dock)
				stranded.push_back(dock);
	}
	if (stranded.empty())
		return;

	QStringList docked;
	for (ads::CDockWidget* dock : stranded)
	{
		// Reverse-lookup the panel type to reuse RepairOrphanedDocks()'s fallback areas.
		auto area = ads::BottomDockWidgetArea;
		for (const auto& [type, registered] : win_docks)
			if (registered == dock)
			{
				area = DefaultDockArea(type);
				break;
			}

		win_dockManager->addDockWidget(area, dock);
		docked << dock->objectName();
	}

	NEURUS_LOG("[UIManager] Full screen cannot host separate panel windows; "
	           "re-docked: " << docked.join(QStringLiteral(", ")).toStdString());
}

ads::CDockWidget* UIManager::MakeDock(UIPanel* panel)
{
	// The title is translated (display only); the objectName is the stable
	// serialization key ADS saves and restores by, and CDockWidget's ctor
	// derives it from the title, so it MUST be overwritten here.
	auto* dock = new ads::CDockWidget(win_dockManager, panel->PanelName());
	dock->setObjectName(panel->PanelId());
	return dock;
}

void UIManager::CreateDocks()
{
	// --- Viewport (MUST be created FIRST - ADS central widget requirement) ---
	auto viewport = std::make_unique<Viewport>();
	viewport->resize(800, 600);
	viewport->winId();  // Force native window handle creation
	NativeWindowHandle newHwnd = viewport->hwnd();

	auto* viewportDock = MakeDock(viewport.get());
	viewportDock->setWidget(viewport.get(), ads::CDockWidget::ForceNoScrollArea);
	viewportDock->setFeature(ads::CDockWidget::DockWidgetClosable, false);
	win_dockManager->addDockWidget(ads::LeftDockWidgetArea, viewportDock);

	// Transfer panel ownership to CDockWidget (Qt parent-child).
	// After setWidget(), the dock owns the panel; release unique_ptr to avoid double-delete.
	win_panels[PanelType::Viewport] = viewport.release();
	win_docks[PanelType::Viewport] = viewportDock;

	auto* nodeEditor = new ShaderGraphEditor();
	auto* nodeDock = MakeDock(nodeEditor);
	nodeDock->setWidget(nodeEditor, ads::CDockWidget::ForceNoScrollArea);
	auto* viewportArea = win_dockManager->addDockWidgetTabToArea(nodeDock, viewportDock->dockAreaWidget());
	viewportArea->setCurrentDockWidget(viewportDock);
	win_panels[PanelType::NodeEditor] = nodeEditor;
	win_docks[PanelType::NodeEditor] = nodeDock;

	// --- Bottom tools: Shader Editor, Profiling, Log and Script Console ---
	auto shaderEditor = std::make_unique<ShaderEditorPanel>();
	auto* shaderDock = MakeDock(shaderEditor.get());
	shaderDock->setWidget(shaderEditor.get(), ads::CDockWidget::ForceNoScrollArea);
	shaderDock->resize(280, 300);
	shaderDock->setMinimumSize(200, 200);
	auto* toolsArea = win_dockManager->addDockWidget(ads::BottomDockWidgetArea, shaderDock);
	win_panels[PanelType::ShaderEditor] = shaderEditor.release();
	win_docks[PanelType::ShaderEditor] = shaderDock;

	// --- Left: Outliner ---
	auto outliner = std::make_unique<Outliner>();
	auto* outlinerDock = MakeDock(outliner.get());
	outlinerDock->setWidget(outliner.get());
	outlinerDock->resize(280, 300);
	outlinerDock->setMinimumSize(200, 200);
	win_dockManager->addDockWidget(ads::LeftDockWidgetArea, outlinerDock, viewportArea);
	win_panels[PanelType::Outliner] = outliner.release();
	win_docks[PanelType::Outliner] = outlinerDock;

	// --- Right: Property Panel ---
	auto propertyPanel = std::make_unique<PropertyPanel>();
	auto* propDock = MakeDock(propertyPanel.get());
	propDock->setWidget(propertyPanel.get());
	propDock->resize(280, 300);
	propDock->setMinimumSize(200, 200);
	auto* inspectorArea = win_dockManager->addDockWidget(ads::RightDockWidgetArea, propDock, viewportArea);
	win_panels[PanelType::PropertyPanel] = propertyPanel.release();
	win_docks[PanelType::PropertyPanel] = propDock;

	// --- Right: Render Config ---
	auto renderConfigPanel = std::make_unique<RenderConfigPanel>();
	auto* configDock = MakeDock(renderConfigPanel.get());
	configDock->setWidget(renderConfigPanel.get(), ads::CDockWidget::ForceNoScrollArea);
	configDock->resize(280, 400);
	configDock->setMinimumSize(220, 300);
	win_dockManager->addDockWidgetTabToArea(configDock, inspectorArea);
	inspectorArea->setCurrentDockWidget(propDock);
	win_panels[PanelType::RenderConfig] = renderConfigPanel.release();
	win_docks[PanelType::RenderConfig] = configDock;

	// --- Bottom: Profiling ---
	auto profilingPanel = std::make_unique<ProfilingPanel>();
	auto* profilingDock = MakeDock(profilingPanel.get());
	profilingDock->setWidget(profilingPanel.get(), ads::CDockWidget::ForceNoScrollArea);
	profilingDock->resize(640, 220);
	profilingDock->setMinimumSize(320, 140);
	win_dockManager->addDockWidgetTabToArea(profilingDock, toolsArea);
	win_panels[PanelType::Profiling] = profilingPanel.release();
	win_docks[PanelType::Profiling] = profilingDock;

	// --- Bottom: Log Panel ---
	auto logPanel = std::make_unique<neurus::LogPanel>();
	auto* logPanelRaw = logPanel.get();
	auto* logDock = MakeDock(logPanel.get());
	logDock->setWidget(logPanel.get(), ads::CDockWidget::ForceNoScrollArea);
	logDock->resize(640, 220);
	logDock->setMinimumSize(320, 140);
	// ADS otherwise advertises a 60x40 minimum and can clip the content.
	logDock->setMinimumSizeHintMode(ads::CDockWidget::MinimumSizeHintFromDockWidgetMinimumSize);
	win_dockManager->addDockWidgetTabToArea(logDock, toolsArea);
	win_panels[PanelType::Log] = logPanel.release();
	win_docks[PanelType::Log] = logDock;

	// Error notifier: LogPanel signal -> status bar (3s).
	QObject::connect(logPanelRaw, &neurus::LogPanel::errorNotified,
	                 this, [this](int delta, const QString& first) {
	                     win_statusMessage->ShowMessage(
	                         I18n::instance().translateCtx("%1 new error(s): %2", "StatusBar")
	                             .arg(delta).arg(first));
	                 });

	// --- Bottom: Script Console ---
	auto scriptConsole = std::make_unique<neurus::ScriptConsolePanel>();
	auto* scriptDock = MakeDock(scriptConsole.get());
	scriptDock->setWidget(scriptConsole.get(), ads::CDockWidget::ForceNoScrollArea);
	scriptDock->resize(640, 220);
	scriptDock->setMinimumSize(320, 140);
	win_dockManager->addDockWidgetTabToArea(scriptDock, toolsArea);
	win_panels[PanelType::ScriptConsole] = scriptConsole.release();
	win_docks[PanelType::ScriptConsole] = scriptDock;
	toolsArea->setCurrentDockWidget(logDock);
	win_dockManager->setSplitterSizes(viewportArea, {220, 900, 480});
	win_dockManager->setSplitterSizes(toolsArea, {650, 220});

	// Notify the new native window handle for surface recreation.
	UIEvents::instance().requestUIRecreation(reinterpret_cast<quintptr>(newHwnd));
}

// =========================================================================
// RetranslateAll — apply the active language to every user-visible string
// =========================================================================

void UIManager::RetranslateAll()
{
	auto& i18n = I18n::instance();

	// --- Menu bar ---
	for (const auto& [action, key] : win_menuItems)
		action->setText(i18n.translate(key));

	// --- Dock titles + per-panel texts ---
	for (const auto& [type, widget] : win_panels)
	{
		auto* panel = qobject_cast<UIPanel*>(widget);
		if (!panel)
			continue;
		auto dockIt = win_docks.find(type);
		if (dockIt != win_docks.end())
			dockIt->second->setWindowTitle(panel->PanelName());
		panel->Retranslate();
	}

	// --- Preferences dialog (if already opened) ---
	if (win_preferencesDialog)
		win_preferencesDialog->Retranslate();
}

// =========================================================================
// Preferences dialog — lazy creation + show
// =========================================================================

void UIManager::OpenPreferences()
{
	if (!win_preferencesDialog)
	{
		win_preferencesDialog = new PreferencesDialog(
			win_currentLanguage, win_targetFps, win_scriptPreferences,
			win_preferencesPath, this);
		connect(win_preferencesDialog->PluginsPage(), &PluginPreferences::actionRequested,
		        this, &UIManager::pluginActionRequested);

		// Dialog changes update the local cache and are routed on the UIEvents
		// bus so they get applied and persisted.
		connect(win_preferencesDialog, &PreferencesDialog::languageChangeRequested,
		        this, [this](const QString& lang) {
		            win_currentLanguage = lang;
		            neurus::UIEvents::instance().requestLanguageChange(lang);
		        });
		connect(win_preferencesDialog, &PreferencesDialog::targetFpsChangeRequested,
		        this, [this](int fps) {
		            win_targetFps = fps;
		            neurus::UIEvents::instance().requestTargetFps(fps);
		        });
		connect(win_preferencesDialog, &PreferencesDialog::themeChangeRequested,
		        this, [](const QString& mode) {
		            UIEvents::instance().requestThemeChange(mode);
		        });
		connect(win_preferencesDialog, &PreferencesDialog::reducedMotionChangeRequested,
		        this, [](bool reduced) {
		            UIEvents::instance().requestReducedMotion(reduced);
		        });
		connect(win_preferencesDialog, &PreferencesDialog::styleColorsChangeRequested,
		        this, [](const QString& scheme, const QMap<QString, QString>& colors) {
		            UIEvents::instance().requestStyleColors(scheme, colors);
		        });
		connect(win_preferencesDialog, &PreferencesDialog::scriptPreferencesChanged,
		        this, [this]() {
		            win_scriptPreferences = win_preferencesDialog->ScriptPreferences();
		            neurus::UIEvents::instance().requestScriptPreferences(
		                win_scriptPreferences.readRoots, win_scriptPreferences.writeRoots,
		                win_scriptPreferences.blockedModules, win_scriptPreferences.preload,
		                win_scriptPreferences.allowNetwork, win_scriptPreferences.allowSubprocess,
		                win_scriptPreferences.allowCtypes, win_scriptPreferences.timeLimitSeconds,
		                win_scriptPreferences.memoryLimitMb);
		        });
	}

	// Re-seed the controls from the cache in case values changed since the
	// dialog was last shown (e.g. after a Reset to Defaults).
	win_preferencesDialog->SyncFrom(win_currentLanguage, win_targetFps, win_scriptPreferences);
	win_preferencesDialog->SyncAppearance(win_theme->Mode(), win_theme->ReducedMotion());
	win_preferencesDialog->SyncStyleColors(QStringLiteral("light"), win_theme->StyleColors(QStringLiteral("light")));
	win_preferencesDialog->SyncStyleColors(QStringLiteral("dark"), win_theme->StyleColors(QStringLiteral("dark")));

	win_preferencesDialog->show();
	win_preferencesDialog->PluginsPage()->Refresh(win_plugins);
	win_preferencesDialog->PluginsPage()->SetActivity(win_pluginBusy, win_pluginReport);
	win_preferencesDialog->raise();
	win_preferencesDialog->activateWindow();
}

void UIManager::SetPluginActivity(bool busy, const QString& report)
{
	win_pluginBusy = busy;
	win_pluginReport = report;
	if (win_preferencesDialog) win_preferencesDialog->PluginsPage()->SetActivity(busy, report);
}

// =========================================================================
// Layout persistence
// =========================================================================

std::string UIManager::ExportLayout() const
{
	QByteArray geom  = saveGeometry();
	QByteArray state = win_dockManager->saveState();
	QByteArray packed = geom.toBase64() + '\n' + state.toBase64();
	return packed.toStdString();
}

void UIManager::ApplyLayout(const std::string& blob)
{
	if (blob.empty()) return;
	// ADS hides and reparents every dock during restoreState(). Reopening the
	// current document can carry the exact layout already on screen; avoid
	// disturbing the live native viewport and its Vulkan surface in that case.
	if (!isFullScreen() && blob == ExportLayout()) return;
	QByteArray packed = QByteArray::fromStdString(blob);
	int nl = packed.indexOf('\n');
	if (nl < 0)
	{
		NEURUS_ERR("[UIManager] Layout blob is malformed (no geometry/state "
		           "separator); keeping the default layout.");
		return;
	}
	QByteArray geom  = QByteArray::fromBase64(packed.left(nl));
	QByteArray state = QByteArray::fromBase64(packed.mid(nl + 1));
	if (!geom.isEmpty())
	{
		restoreGeometry(geom);
		// restoreGeometry() round-trips the window *state*, not just the
		// rectangle: a blob saved in full screen would restore it full screen,
		// with no frame and no obvious way back. Clear the flag rather than
		// calling showNormal(), which would show the window from here.
		if (isFullScreen())
			setWindowState(windowState() & ~Qt::WindowFullScreen);
	}
	if (!state.isEmpty())
	{
		// restoreState() only reports false for XML that fails to parse or has a
		// version mismatch. A blob whose dock names do not match ours parses
		// fine and returns true, leaving those docks unassigned - so log the
		// hard failure here, then repair either way.
		if (!win_dockManager->restoreState(state))
			NEURUS_ERR("[UIManager] Dock layout state could not be parsed; "
			           "falling back to default dock placement.");
		RepairOrphanedDocks();
	}
}

void UIManager::RepairOrphanedDocks()
{
	// Layouts saved before the graph panel existed have a valid viewport area.
	// Add the new tab there and preserve the user's active tab.
	auto* viewportArea = GetDock(PanelType::Viewport)->dockAreaWidget();
	auto* graphDock = GetDock(PanelType::NodeEditor);
	if (viewportArea && !graphDock->dockAreaWidget())
	{
		auto* current = viewportArea->currentDockWidget();
		win_dockManager->addDockWidgetTabToArea(graphDock, viewportArea);
		graphDock->toggleView(true);
		if (current)
			viewportArea->setCurrentDockWidget(current);
	}

	// flagAsUnassigned() clears the dock area, so a null area means the restored
	// state did not claim this dock: an unknown objectName (foreign or stale
	// blob) or a panel added since the layout was saved.
	//
	// Re-dock the existing widgets rather than calling RestoreDefaultLayout():
	// that would destroy and re-create the Viewport, invalidating the native
	// window handle the surface was already built from.
	QStringList repaired;
	auto repair = [&](ads::CDockWidget* dock, ads::DockWidgetArea area) {
		if (!dock || dock->dockAreaWidget()) return;
		win_dockManager->addDockWidget(area, dock);
		dock->toggleView(true);
		repaired << dock->objectName();
	};

	for (const auto& [type, dock] : win_docks)
		repair(dock, DefaultDockArea(type));

	if (!repaired.isEmpty())
		NEURUS_ERR("[UIManager] Saved layout did not claim these docks; restored "
		           "them to default areas: "
		           << repaired.join(QStringLiteral(", ")).toStdString());
}

void UIManager::RestoreDefaultLayout()
{
	// Clear panel/dock maps before the dock manager destroys its children:
	// docks and panels are owned via Qt parent-child, the maps hold
	// non-owning pointers only.
	win_panels.clear();
	win_docks.clear();

	auto docks = win_dockManager->dockWidgetsMap();
	for (auto it = docks.begin(); it != docks.end(); ++it)
	{
		it.value()->deleteDockWidget();
	}

	// Re-create the default dock arrangement (emits uiRecreated)
	CreateDocks();
	GetPanel<Outliner>()->SetReducedMotion(win_theme->ReducedMotion());
	RestyleAll();
}

} // namespace neurus
