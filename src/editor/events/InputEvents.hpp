#pragma once

#include <glm/glm.hpp>
#include "editor/Input.hpp"

namespace neurus {

namespace editor::intent {

// Public input contracts keep the names of observed input. Semantic edit
// intents use action names; these payloads still need interpretation by Editor.

/**
 * @brief Mouse movement event emitted every time the cursor moves over the viewport.
 */
struct MouseMove
{
	glm::vec2        position;   ///< Current cursor position in widget-local coords.
	glm::vec2        delta;      ///< Cursor delta since last position.
	Input::Modifiers modifiers;  ///< Bitmask of active modifier keys.
	bool             leftHeld;   ///< Left mouse button is currently held.
	bool             middleHeld; ///< Middle mouse button is currently held.
	bool             rightHeld;  ///< Right mouse button is currently held.
};

/** @brief Mouse button press event. */
struct MousePress
{
	Input::MouseButton button;    ///< Which button was pressed.
	glm::vec2          position;  ///< Cursor position at press time.
	Input::Modifiers   modifiers; ///< Bitmask of active modifier keys.
};

/** @brief Mouse button release event. */
struct MouseRelease
{
	Input::MouseButton button;    ///< Which button was released.
	glm::vec2          position;  ///< Cursor position at release time.
	Input::Modifiers   modifiers; ///< Bitmask of active modifier keys.
};

/** @brief Mouse scroll event emitted on each wheel notch. */
struct MouseScroll
{
	float             delta;     ///< Scroll delta (~+1 per notch up, ~-1 per notch down).
	glm::vec2         position;  ///< Cursor position at scroll time.
	Input::Modifiers  modifiers; ///< Bitmask of active modifier keys.
	bool              leftHeld;  ///< Left mouse button is currently held.
	bool              middleHeld;///< Middle mouse button is currently held.
	bool              rightHeld; ///< Right mouse button is currently held.
};

/**
 * @brief Key press over the viewport, already translated out of Qt.
 *
 * `key` is an Input::Key, so an unmapped key arrives as Key_Unknown and no
 * handler can act on a raw number. Auto-repeat is filtered at the Qt boundary,
 * because a modal operator must react to a press, not the OS repeat rate. There
 * is deliberately no release event: nothing is chorded on a held key.
 */
struct KeyPress
{
	Input::Key       key;       ///< Which key was pressed (Key_Unknown if unmapped).
	Input::Modifiers modifiers; ///< Bitmask of active modifier keys.
};

/**
 * @brief The viewport lost keyboard focus.
 *
 * A raw viewport input fact, not a transform intent: any controller holding a
 * modal state machine must abandon it when the user clicks elsewhere.
 */
struct ViewportFocusLost
{
};

/**
 * @brief The viewport's native window was exposed (paint, focus change, ...).
 *
 * Qt repaints the widget wrapper but cannot redraw the presented image, and the
 * renderer presents only when it has work - so a converged viewport would stay
 * black after a focus change until something else dirtied it. The Editor answers
 * by marking the overlays stale, which makes the renderer draw over the image it
 * already has and present again.
 */
struct ViewportExposed
{
};

/**
 * @brief Pure UI->Editor intent: user clicked a scene-object row in the Outliner.
 *
 * Carries the object's integer UID only.
 */
struct ObjectClicked
{
	int objectUid = 0; ///< Clicked object UID (0 = none).
	int modifiers = 0; ///< Input::Modifiers bitmask.
};

/** @brief Pure UI->Editor intent: user pressed Delete (Outliner or Viewport). */
struct DeleteSelection
{
};

} // namespace editor::intent

} // namespace neurus
