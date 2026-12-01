#pragma once

#include "core/RenderConfig.hpp"

namespace neurus {

namespace editor::intent {

/** @brief Requests a render-configuration change or restoration of defaults. */
struct SetRenderConfig
{
	RenderConfig config;
	bool useDefault = false; ///< Restore implicit defaults without storing a config.
};

/**
 * @brief Emitted when a bounded render-config edit gesture begins (slider press).
 *
 * The controller captures the "before" config and applies intermediate values
 * live without recording, so the whole drag collapses to one undo entry
 * committed on editor::intent::EndConfigEdit.
 */
struct BeginConfigEdit {};

/**
 * @brief Emitted when a bounded render-config edit gesture ends (slider release).
 *
 * The controller records a single op spanning the captured config through the
 * current config, if it changed.
 */
struct EndConfigEdit {};

} // namespace editor::intent

} // namespace neurus
