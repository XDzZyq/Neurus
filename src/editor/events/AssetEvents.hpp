#pragma once

#include <string>

namespace neurus {

namespace editor::intent {

/** @brief Emitted when a mesh file is selected for import (Edit -> Add -> Mesh...). */
struct ImportMeshFile { std::string path; };

} // namespace editor::intent

/**
 * @brief Reply slot for a shader request; filled by the Editor synchronously.
 *
 * A zero @p shaderUid means failure and carries the reason in @p error.
 */
struct ShaderRequestResult
{
	int         shaderUid = 0;  ///< Pooled shader UID; 0 on failure.
	std::string error;          ///< Reason on failure.
};

namespace editor::intent {

/**
 * @brief Imports a shader source file into the pool as a RenderShader or ComputeShader.
 *
 * `.vert.glsl` and `.frag.glsl` build a RenderShader whose missing side is the
 * default G-buffer source; `.comp.glsl` builds a ComputeShader. `.geom.glsl` and
 * unknown extensions are rejected. @p result is borrowed for the synchronous dispatch.
 */
struct ImportShader
{
	std::string          path;              ///< Shader source path, absolute or relative.
	std::string          name;              ///< Registered name; empty uses the path.
	ShaderRequestResult* result = nullptr;  ///< Optional reply slot, borrowed.
};

/** @brief Emitted when a new camera should be added to the scene (Edit -> Add -> Camera). */
struct AddDefaultCamera {};

/** @brief Emitted when a new point light should be added to the scene (Edit -> Add -> Light). */
struct AddPointLight {};

/** @brief Emitted when a new sun light should be added to the scene. */
struct AddSunLight {};

/** @brief Emitted when a new spot light should be added to the scene. */
struct AddSpotLight {};
struct AddAreaLight {};

} // namespace editor::intent

} // namespace neurus
