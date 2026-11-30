#pragma once

#include "ShaderStruct.hpp"
#include "ShaderStructSerialize.hpp"

#include <string>
#include <optional>

namespace neurus {

struct ShaderUnit
{
	std::string path;                ///< Path to GLSL source file
	std::string code;                ///< Generated GLSL code (ShaderGenerator output)
	ShaderStruct parsed;             ///< Parsed IR (ShaderParser output)
	std::vector<uint32_t> spv;       ///< Compiled SPIR-V (ShaderLibrary::Compile output)
	int         m_version = 0;       ///< Display revision; bumped on editing, compilation and history replay

	std::optional<ShaderStruct> compiledStructure; ///< Interface metadata paired with SPIR-V while IR is edited
	std::string compileError;        ///< Runtime diagnostics for the last explicit compile attempt

	int  GetVersion() const          { return m_version; }
	void BumpVersion()               { m_version++; }

	const ShaderStruct& CompiledStructure() const { return compiledStructure ? *compiledStructure : parsed; }

	/// Preserve only interface metadata; source text and function bodies have one editable owner.
	void PreserveCompiledStructure()
	{
		if (compiledStructure || spv.empty()) return;
		SetCompiledStructure(parsed);
	}

	/// Record the interface compiled from source without overwriting independently edited IR.
	void SetCompiledStructure(const ShaderStruct& source)
	{
		auto& layout = compiledStructure.emplace();
		layout.AB_list = source.AB_list;
		layout.pass_list = source.pass_list;
		layout.uniform_list = source.uniform_list;
		layout.ubuffer_list = source.ubuffer_list;
		layout.SB_list = source.SB_list;
		layout.push_constants = source.push_constants;
		layout.local_size_x = source.local_size_x;
		layout.local_size_y = source.local_size_y;
		layout.local_size_z = source.local_size_z;
	}

	/**
	 * @brief Serializes the editable content only: path, code and parsed IR.
	 *
	 * SPIR-V and the version are runtime state and are rebuilt on load.
	 */
	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::make_nvp("path", path),
		   cereal::make_nvp("code", code),
		   cereal::make_nvp("parsed", parsed));
	}
};

} // namespace neurus
