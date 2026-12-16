#pragma once

#include "ShaderStruct.hpp"
#include "ShaderStructSerialize.hpp"
#include "ShaderGraphData.hpp"
#include "asset/data/AssetPath.hpp"

#include <string>

namespace neurus {

struct ShaderUnit
{
	AssetPath path;                  ///< Path to GLSL source file
	std::string code;                ///< Editable GLSL source
	ShaderStruct parsed;             ///< Editable structure used by CPU graph and metadata consumers
	std::vector<uint32_t> spv;       ///< Compiled SPIR-V (ShaderLibrary::Compile output)
	std::shared_ptr<const ShaderGraphData> graph; ///< Owned semantic computation snapshot.
	int         m_version = 0;       ///< Display revision; bumped on editing, compilation and history replay

	std::string compileError;        ///< Runtime diagnostics for the last explicit compile attempt
	bool compileDirty = false;        ///< Runtime edit marker; cleared after successful compilation.
	bool graphAuthored = false;      ///< Graph is authoritative; code may be an older generated preview.
	std::string graphError;          ///< Diagnostic for an incomplete graph draft.

	int  GetVersion() const          { return m_version; }
	void BumpVersion()               { m_version++; }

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
		std::string graphRecord;
		if constexpr (Archive::is_saving::value)
			if (graph) graphRecord = graph->Serialize();
		archive::Optional(ar, cereal::make_nvp("shaderGraph", graphRecord),
			cereal::make_nvp("graphAuthored", graphAuthored), cereal::make_nvp("graphError", graphError));
		if constexpr (Archive::is_loading::value)
			graph = graphRecord.empty() ? nullptr : ShaderGraphData::Deserialize(graphRecord);
	}
};

} // namespace neurus
