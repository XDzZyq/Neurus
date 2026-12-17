#pragma once

#include "asset/data/ShaderData.hpp"

#include <string>
#include <utility>

namespace neurus {

/// Editable Python source and the last explicitly published neural program,
/// stored in the NEURAL ShaderUnit of ShaderData::sh_stages.
class NeuralShader final : public ShaderData
{
public:
	explicit NeuralShader(std::string name = "", std::string code = "");

	ShaderType GetType() const override { return ShaderType::NEURAL; }
	bool IsValid() const override { return !GetCompiledCode().empty(); }

	const std::string& GetCode() const { return GetStage(ShaderType::NEURAL).code; }
	const std::string& GetCompiledCode() const { return GetStage(ShaderType::NEURAL).m_compiledCode; }
	int GetRevision() const { return GetStage(ShaderType::NEURAL).m_version; }
	bool IsCompileDirty() const
	{
		const auto& unit = GetStage(ShaderType::NEURAL);
		return unit.code != unit.m_compiledCode;
	}

	void SetCode(std::string code);
	/// Freeze source for publication; runtime import and execution report Python errors.
	bool Compile();
	/// Restore an exact publication during history replay.
	void SetCompiledCode(std::string code);

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::base_class<ShaderData>(this),
		   cereal::make_nvp("stages", sh_stages));
		if constexpr (Archive::is_loading::value)
		{
			auto& unit = sh_stages[ShaderType::NEURAL];
			if (!unit.m_compiledCode.empty()) BumpVersion();
			++unit.m_version;
		}
	}
};

} // namespace neurus
