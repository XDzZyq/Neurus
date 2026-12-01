#pragma once

namespace neurus {

namespace editor::event {

/**
 * @brief Camera navigation events carry the camera's integer UID (not a raw
 * pointer - the camera could be deleted mid-drag; a UID stays stable). The
 * controller resolves the id against the current scene at dispatch time.
 */

struct CameraZoomRequested {
	int camId;
	float scroll_dir;
};

struct CameraRotateRequested {
	int camId;
	float mouse_delta_x, mouse_delta_y;
};

struct CameraPushRequested {
	int camId;
	float mouse_delta_x, mouse_delta_y;
};

struct CameraSlideRequested {
	int camId;
	float mouse_delta_x, mouse_delta_y;
};

struct CameraSpinRequested {
	int camId;
	float mouse_delta_x, mouse_delta_y;
};

struct CameraResizeRequested {
	int camId;
	int width; int height;
};

/**
 * @brief Emitted when a continuous camera drag gesture begins (mouse press).
 *
 * The controller captures the camera's "before" pose and mutates live during the
 * drag without recording, so the gesture collapses to one undo entry committed
 * on editor::event::CameraDragEndRequested.
 */
struct CameraDragBeginRequested {
	int camId;
};

/**
 * @brief Emitted when a continuous camera drag gesture ends (mouse release).
 *
 * The controller records a single transform op spanning the captured pose
 * through the current pose, if the pose actually changed.
 */
struct CameraDragEndRequested {
	int camId;
};

} // namespace editor::event

} // namespace neurus
