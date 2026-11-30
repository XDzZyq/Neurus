#pragma once

#include "platform/NativeWindow.hpp"
#include "UIPanel.hpp"

#include <QTimer>
#include <glm/glm.hpp>

#include "editor/events/InputEvents.hpp"
#include "editor/events/SceneEvents.hpp"

class QFocusEvent;
class QKeyEvent;
class QMouseEvent;
class QWheelEvent;

namespace neurus {

/**
 * @brief A QWidget subclass that exposes a native window handle
 *        for Vulkan surface creation.
 *
 * Sets WA_NativeWindow and WA_OpaquePaintEvent so the widget has a dedicated
 * native window handle and Qt draws no background over the rendered content.
 * The widget is focusable (Qt::StrongFocus) and emits resized when
 * its dimensions change.
 *
 * Mouse and keyboard events are translated to typed event structs and emitted
 * as Qt signals; the viewport tracks its own button state and mouse position.
 */
class Viewport : public UIPanel
{
	Q_OBJECT

public:
	static constexpr PanelType kType = PanelType::Viewport;

	/**
	 * @brief Constructs a Viewport with native window attributes.
	 * @param parent Optional parent widget.
	 */
	explicit Viewport(QWidget* parent = nullptr);

	/**
	 * @brief Refreshes the panel from a UIContext snapshot.
	 *
	 * The viewport holds no scene state; mouse/Delete events are pure intents.
	 *
	 * @param ctx Read-only UI context (scene snapshot).
	 */
	void Refresh(const UIContext& ctx) override;

	/** @brief Vulkan supplies all pixels for the native window. */
	QPaintEngine* paintEngine() const override { return nullptr; }

	/** @brief Default destructor. */
	~Viewport() override;

	Viewport(const Viewport&) = delete;
	Viewport& operator=(const Viewport&) = delete;

	/**
	 * @brief Returns the native window handle.
	 * @return NativeWindowHandle of the underlying native window.
	 *
	 * Valid once the widget is shown or realize()d.
	 */
	NativeWindowHandle hwnd() const { return reinterpret_cast<NativeWindowHandle>(winId()); }

	bool IsResizing() const { return m_resizeTimer.isActive(); }

signals:
	/**
	 * @brief Emitted when the widget is resized.
	 * @param width New width in pixels.
	 * @param height New height in pixels.
	 * @param mouseDrag Whether the left mouse button is held.
	 */
	void resized(int width, int height, bool mouseDrag);

	/** @brief Emitted on splitter release or after a quiet buttonless resize. */
	void resizeSettled();

	/**
	 * @brief Emitted when the mouse cursor moves over the viewport.
	 * @param event editor::intent::MouseMove with position, delta, modifiers, and button state.
	 */
	void mouseMoved(const neurus::editor::intent::MouseMove& event);

	/**
	 * @brief Emitted when a mouse button is pressed inside the viewport.
	 * @param event editor::intent::MousePress with button, position, and modifiers.
	 */
	void mousePressed(const neurus::editor::intent::MousePress& event);

	/**
	 * @brief Emitted when a mouse button is released inside the viewport.
	 * @param event editor::intent::MouseRelease with button, position, and modifiers.
	 */
	void mouseReleased(const neurus::editor::intent::MouseRelease& event);

	/**
	 * @brief Emitted when the mouse wheel is scrolled over the viewport.
	 * @param event editor::intent::MouseScroll with delta, position, modifiers, and button state.
	 */
	void mouseScrolled(const neurus::editor::intent::MouseScroll& event);

	/**
	 * @brief Emitted when the Delete key is pressed while the viewport has focus.
	 * @note Pure intent, not a direct scene mutation.
	 */
	void deleteRequested(const neurus::editor::intent::DeleteSelection& event);

	/**
	 * @brief Emitted when a key the editor handles is pressed in the viewport.
	 * @param event editor::intent::KeyPress carrying an Input::Key and the modifiers.
	 *
	 * Only keys Input::GetKey() recognises are forwarded, and auto-repeat is
	 * filtered here so a held key arms a modal operator once. Deliberately not
	 * QShortcuts: a Qt::WindowShortcut on G/R/S/X/Y/Z would steal those letters
	 * from text fields and spinboxes, and cannot filter auto-repeat.
	 */
	void keyPressed(const neurus::editor::intent::KeyPress& event);

	/**
	 * @brief Emitted when the viewport loses keyboard focus.
	 * @param event editor::intent::ViewportFocusLost (empty - the fact is the whole payload).
	 *
	 * A live modal gesture is driven by viewport keys, so losing focus must
	 * abort it rather than leave an invisible operator armed against a widget
	 * that no longer receives its keys.
	 */
	void focusLost(const neurus::editor::intent::ViewportFocusLost& event);

	/**
	 * @brief Emitted when the native window needs the last image presented again.
	 *
	 * A Qt paint event does not redraw a Vulkan surface, and a converged renderer
	 * presents nothing on its own, so the Editor turns this into one overlay
	 * redraw. Also emitted on focus loss: clicking another panel is the common
	 * way the viewport gets invalidated.
	 */
	void exposed();

protected:
	bool eventFilter(QObject* watched, QEvent* event) override;
	void showEvent(QShowEvent* event) override;

	/**
	 * @brief Override to prevent Qt from drawing a background.
	 * @param event The paint event (ignored).
	 */
	void paintEvent(QPaintEvent* event) override;

	/**
	 * @brief Handles resize events and emits the resized signal.
	 * @param event The resize event containing new dimensions.
	 */
	void resizeEvent(QResizeEvent* event) override;

	/**
	 * @brief Handles keyboard input.
	 * @param event The key event.
	 *
	 * Delete emits deleteRequested; F12 triggers a screenshot and Ctrl+F12 an
	 * attachment dump. Keys Input::GetKey() recognises are translated and
	 * emitted as keyPressed, accepted so the menus do not also see them.
	 */
	void keyPressEvent(QKeyEvent* event) override;

	/**
	 * @brief Handles key release events.
	 * @param event The key event.
	 *
	 * A modal operator is closed by a confirm or a cancel, never by letting go
	 * of the key that armed it, so no release event is emitted.
	 */
	void keyReleaseEvent(QKeyEvent* event) override;

	/**
	 * @brief Emits focusLost so a live modal gesture can abort.
	 * @param event The focus event.
	 */
	void focusOutEvent(QFocusEvent* event) override;

	/**
	 * @brief Handles mouse movement and emits the mouseMoved signal.
	 * @param event The mouse event.
	 *
	 * Computes delta from the last recorded position, translates Qt types via
	 * Input helpers and emits mouseMoved(). Mouse tracking is enabled so
	 * movement is captured even without a button held.
	 */
	void mouseMoveEvent(QMouseEvent* event) override;

	/**
	 * @brief Handles mouse button presses and emits the mousePressed signal.
	 * @param event The mouse event.
	 *
	 * Resets m_lastPos so the first move after the press reports zero delta,
	 * updates the internal button state, and emits mousePressed().
	 */
	void mousePressEvent(QMouseEvent* event) override;

	/**
	 * @brief Handles mouse button releases and emits the mouseReleased signal.
	 * @param event The mouse event.
	 *
	 * Clears internal button state, translates via Input helpers, and
	 * emits mouseReleased().
	 */
	void mouseReleaseEvent(QMouseEvent* event) override;

	/**
	 * @brief Handles mouse wheel scrolling and emits the mouseScrolled signal.
	 * @param event The wheel event.
	 *
	 * Converts angleDelta to notches (~+/-1 per detent), translates via
	 * Input helpers, and emits mouseScrolled().
	 */
	void wheelEvent(QWheelEvent* event) override;

private:
	void SyncNativePosition();
	QTimer m_resizeTimer;
	bool m_resizeWithMouse = false;
	QPointF m_lastPos;        ///< Last mouse position for delta computation.
	bool    m_leftHeld = false;   ///< Left mouse button held.
	bool    m_middleHeld = false; ///< Middle mouse button held.
	bool    m_rightHeld = false;  ///< Right mouse button held.
};

} // namespace neurus
