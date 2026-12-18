/**
 * @file PassKinds.hpp
 * @brief Built-in pass kinds: their shader sources and declared-only ports.
 *
 * The Vulkan-free table defines each built-in kind's shader recipes and the
 * socket declarations that cannot be extracted from the shader. The CPU catalog
 * and renderer use the same rows.
 *
 * A kind lists every shader it owns, because two passes carry a second shader
 * for the sun variant (`ShadowDepthPass`, `ShadowIntensityPass`). Ports are
 * merged over all of them.
 */

#pragma once

#include "asset/data/render_graph/CPUPorts.hpp"

#include <cstdint>
#include <span>
#include <string_view>

namespace neurus {

/**
 * @brief One shader a pass kind owns.
 *
 * A graphics source names a vertex and a fragment path; a compute source names
 * only @c computePath.
 */
struct PassShaderSource
{
	std::string_view name;
	std::string_view vertexPath;    ///< Empty for a compute source.
	std::string_view fragmentPath;  ///< Empty for a compute source.
	std::string_view computePath;   ///< Empty for a graphics source.
};

/**
 * @brief One port a pass declares without shader port extraction.
 *
 * G-Buffer depth, per-light shadow dependencies and the lighting storage
 * buffers are fixed roles. The graph allocates depth, orders the logical shadow
 * tokens and supplies buffer providers through data nodes.
 */
struct DeclaredPort
{
	std::string_view name;
	std::string_view type;   ///< "d32_sfloat", "logical" or "StorageBuffer".
	uint32_t binding = 0;    ///< Set-0 descriptor binding; 0 for unbuffered roles.
	uint32_t location = 0;   ///< Distinguishes logical roles with the same type.
	PortDirection direction = PortDirection::Output;
	bool optional = false;   ///< Input may remain unconnected or unavailable.
};

/**
 * @brief One built-in pass kind.
 */
struct PassKindInfo
{
	std::string_view                  name;
	std::span<const PassShaderSource> shaders;    ///< First source is the primary shader.
	std::span<const DeclaredPort>     declaredPorts;    ///< Ports with no shader binding.
	std::span<const std::string_view> externalInputs;   ///< Inputs resolved outside the graph.
	std::span<const uint32_t>         optionalBindings; ///< PARTIALLY_BOUND bindings.
};

inline constexpr uint32_t kLightingOptionalBindings[] = {5, 6, 11, 12};

inline constexpr DeclaredPort kGeometryDeclaredOutputs[] = {
	{"depth", "d32_sfloat"},
};

inline constexpr DeclaredPort kShadowDepthDeclaredOutputs[] = {
	{"point_shadow", "logical", 0, 0},
	{"sun_shadow", "logical", 0, 1},
	{"spot_shadow", "logical", 0, 2},
};

inline constexpr DeclaredPort kShadowIntensityDeclaredInputs[] = {
	// Spot lights share the point-light shader; this is a separate ordering dependency.
	{"spot_shadow", "logical", 0, 2, PortDirection::Input},
};

inline constexpr DeclaredPort kNeuralDeclaredPorts[] = {
	{"image", "sampler2D", 0, 0, PortDirection::Input},
	{"camera", "CameraUBO", 0, 0, PortDirection::Input, true},
	{"outputImage", "image2D", 0, 1, PortDirection::Output},
};

inline constexpr DeclaredPort kLightingDeclaredInputs[] = {
	{"LightBuffer", "StorageBuffer", 5, 0, PortDirection::Input, true},
	{"SunLightBuffer", "StorageBuffer", 6, 0, PortDirection::Input, true},
	{"SpotLightBuffer", "StorageBuffer", 11, 0, PortDirection::Input, true},
	{"AreaLightBuffer", "StorageBuffer", 12, 0, PortDirection::Input, true},
};

inline constexpr PassShaderSource kGeometryShaders[] = {
	{
		"GeometryPass",
		"res/shaders/render/gbuffer.vert.glsl",
		"res/shaders/render/gbuffer.frag.glsl",
		"",
	},
};

inline constexpr PassShaderSource kShadowDepthShaders[] = {
	{
		"ShadowDepthMultiview",
		"res/shaders/render/shadow_depth_multiview.vert.glsl",
		"res/shaders/render/shadow_depth.frag.glsl",
		"",
	},
	{
		"ShadowDepthSun",
		"res/shaders/render/sun_shadow_depth.vert.glsl",
		"res/shaders/render/sun_shadow_depth.frag.glsl",
		"",
	},
};

inline constexpr PassShaderSource kShadowIntensityShaders[] = {
	{"shadow_eval", "", "", "res/shaders/compute/shadow_eval.comp.glsl"},
	{"sun_shadow_eval", "", "", "res/shaders/compute/sun_shadow_eval.comp.glsl"},
};

inline constexpr PassShaderSource kSsaoShaders[] = {
	{"ssao", "", "", "res/shaders/compute/ssao.comp.glsl"},
};

inline constexpr PassShaderSource kLightingShaders[] = {
	{"pbr_lighting", "", "", "res/shaders/compute/pbr_lighting.comp.glsl"},
};

inline constexpr PassShaderSource kComposeShaders[] = {
	{"compose", "", "", "res/shaders/compute/compose.comp.glsl"},
};

inline constexpr PassShaderSource kFxaaShaders[] = {
	{"fxaa", "", "", "res/shaders/compute/fxaa.comp.glsl"},
};

inline constexpr PassShaderSource kCustomComputeShaders[] = {
	{"custom_compute", "", "", "res/shaders/compute/custom.comp.glsl"},
};

/// @brief Pass kinds and their default recipes; registration does not add a default graph node.
inline constexpr PassKindInfo kPassKinds[] = {
	{
		"GeometryPass",
		kGeometryShaders,
		kGeometryDeclaredOutputs,
		{},
		{},
	},
	{
		"ShadowDepthPass",
		kShadowDepthShaders,
		kShadowDepthDeclaredOutputs,
		{},
		{},
	},
	{
		"ShadowIntensityPass",
		kShadowIntensityShaders,
		kShadowIntensityDeclaredInputs,
		{},
		{},
	},
	{
		"SSAOPass",
		kSsaoShaders,
		{},
		{},
		{},
	},
	{
		"LightingPass",
		kLightingShaders,
		kLightingDeclaredInputs,
		{},
		kLightingOptionalBindings,
	},
	{
		"ComposePass",
		kComposeShaders,
		{},
		{},
		{},
	},
	{
		"FXAAPass",
		kFxaaShaders,
		{},
		{},
		{},
	},
	{
		"CustomComputePass",
		kCustomComputeShaders,
		{},
		{},
		{},
	},
	{
		"NeuralPass",
		{},
		kNeuralDeclaredPorts,
		{},
		{},
	},
};

/**
 * @brief Finds a built-in pass kind by name.
 * @return Non-owning row, or nullptr when the kind is unknown.
 */
inline const PassKindInfo* FindPassKind(const std::string_view name)
{
	for (const PassKindInfo& kind : kPassKinds)
	{
		if (kind.name == name)
			return &kind;
	}
	return nullptr;
}

} // namespace neurus
