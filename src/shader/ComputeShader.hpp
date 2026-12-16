/**
 * @file ComputeShader.hpp
 * @brief CPU-only compute shader using the parse->generate pipeline.
 *
 * ComputeShader manages a single compute-stage shader. Unlike RenderShader
 * (which manages vertex + fragment pairs), ComputeShader owns exactly one
 * ShaderUnit in sh_stages[COMPUTE].
 *
 * Architecture:
 *   - Uses ShaderParser to populate ShaderStruct IR (single struct for compute).
 *   - Uses ShaderGenerator to produce generated GLSL code.
 *   - Per-instance default uniform configs (ported from OpenGL's static
 *     config_list pattern).
 *
 * Lifecycle:
 *   1. Construct with name + GLSL file path.
 *   2. Call ParseAndGenerate() -> parse -> generate.
 *   3. Access via GetStage() for IR or generated code.
 *   4. Recompile() to re-parse and regenerate.
 *
 * Usage:
 * @code
 *   ComputeShader cs("SSAO", "res/shaders/ssao.comp.glsl");
 *   cs.SetDefault("radius", 0.5f);
 *   cs.SetDefault("samples", 32);
 *   cs.ParseAndGenerate();
 *   auto& code = cs.GetStage(ShaderType::COMPUTE).code;
 * @endcode
 *
 * @note Non-copyable, non-movable (inherited from ShaderData).
 * @note Thread-safety: Not thread-safe. Must be used from the main thread.
 */

#pragma once

#include "asset/data/ShaderData.hpp"
#include "asset/ResourceInputArchive.hpp"

#include <cereal/types/vector.hpp>

#include <cstdint>
#include <string>
#include <vector>

namespace neurus {

/**
 * @brief Compute shader with IR-based parse->generate pipeline.
 *
 * Manages a single compute-stage ShaderUnit.
 */
class ComputeShader : public ShaderData
{
public:
	/**
	 * @brief Default uniform configuration entry.
	 *
	 * Describes a uniform parameter and the default value to give it.
	 */
	struct Default
	{
		std::string name;  ///< Uniform parameter name
		std::string type;  ///< GLSL type: "int", "float", or "bool"
		std::string value; ///< String representation of the default value

		/** @brief Serializes the default's name, type and value. */
		template<class Archive>
		void serialize(Archive& ar)
		{
			ar(cereal::make_nvp("name", name),
			   cereal::make_nvp("type", type),
			   cereal::make_nvp("value", value));
		}
	};

	/**
	 * @brief Constructs a compute shader from a GLSL source file.
	 * @param name     Human-readable shader name (for logging and debugging).
	 * @param compPath Path to the compute shader GLSL source file (.comp.glsl).
	 */
	ComputeShader(std::string name = "", std::string compPath = "");

	~ComputeShader() override = default;

	// Non-copyable / non-movable (inherits UID semantics).
	ComputeShader(const ComputeShader&) = delete;
	ComputeShader& operator=(const ComputeShader&) = delete;
	ComputeShader(ComputeShader&&) = delete;
	ComputeShader& operator=(ComputeShader&&) = delete;

	// ----------------------------------
	// Shader interface (override)
	// ----------------------------------

	/**
	 * @brief Parses and generates the compute shader GLSL.
	 *
	 * @return true if all steps succeeded, false on parse/generation error.
	 */
	bool ParseAndGenerate();

	/**
	 * @brief Returns the shader type.
	 * @return Always ShaderType::COMPUTE.
	 */
	ShaderType GetType() const override { return ShaderType::COMPUTE; }

	// ----------------------------------
	// Compute-specific API
	// ----------------------------------

	/**
	 * @brief Retrieves the compute workgroup size from the parsed GLSL.
	 *
	 * @param[out] x Workgroup size in X dimension.
	 * @param[out] y Workgroup size in Y dimension.
	 * @param[out] z Workgroup size in Z dimension.
	 */
	void GetWorkgroupSize(uint32_t& x, uint32_t& y, uint32_t& z) const;

	/**
	 * @brief Re-parses and re-generates the shader from source (CPU-only).
	 *
	 * @return true if re-parse and re-generation succeeded.
	 */
	bool Recompile();

	/**
	 * @brief Reloads the compute stage from its source path.
	 *
	 * No-op for an empty path (cereal's identity shell); otherwise re-parses
	 * and regenerates the stage.
	 */
	void ReloadContent();

	/**
	 * @brief Compiles the compute stage's generated GLSL to SPIR-V in place.
	 * @return true when the stage holds non-empty SPIR-V.
	 */
	bool CompileToSpv();

	/**
	 * @brief Cereal serialization - base content + source path + defaults.
	 *
	 * A source-backed stage with empty code reloads from its path.
	 * CompileToSpv() then rebuilds the runtime SPIR-V.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::base_class<ShaderData>(this),
		   cereal::make_nvp("m_compPath", sh_compPath),
		   cereal::make_nvp("m_defaults", sh_defaults),
		   cereal::make_nvp("stages", sh_stages));
		if constexpr (Archive::is_loading::value)
		{
			auto& unit = sh_stages[ShaderType::COMPUTE];
			if (unit.path.empty()) unit.path = sh_compPath;
			if (!ShouldLoadResourceContent(ar)) return;
			if (unit.code.empty() && !unit.graphAuthored)
			{
				ReloadContent();
			}
			else if (!unit.graphAuthored && unit.code.find("#include") != std::string::npos)
				unit.code = ExpandSourceIncludes(unit.path, unit.code);
			CompileToSpv();
		}
	}

	// ----------------------------------
	// Default uniform configurations (ported from OpenGL ComputeShader)
	// ----------------------------------

	/**
	 * @brief Sets a default value for a uniform parameter (int overload).
	 * @param name  Uniform parameter name.
	 * @param value Default integer value.
	 */
	void SetDefault(const std::string& name, int value);

	/**
	 * @brief Sets a default value for a uniform parameter (float overload).
	 * @param name  Uniform parameter name.
	 * @param value Default float value.
	 */
	void SetDefault(const std::string& name, float value);

	/**
	 * @brief Sets a default value for a uniform parameter (bool overload).
	 * @param name  Uniform parameter name.
	 * @param value Default boolean value.
	 */
	void SetDefault(const std::string& name, bool value);

	/**
	 * @brief Returns the vector of default uniform configurations.
	 *
	 * Each entry holds a uniform name, its GLSL type and default value.
	 */
	const std::vector<Default>& GetDefaults() const { return sh_defaults; }
	/// Independently serialized source path (may differ from the compute stage path).
	const AssetPath& SourcePath() const { return sh_compPath; }

private:
	AssetPath sh_compPath;           ///< Path to the original GLSL source file
	std::vector<Default> sh_defaults; ///< Per-instance default uniform configs
};

} // namespace neurus
