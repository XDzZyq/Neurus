#pragma once

#include "asset/data/ShaderData.hpp"

#include <string>
#include <utility>

namespace neurus {

/// Editable Python source and the last explicitly published neural program.
class NeuralShader final : public ShaderData
{
public:
	explicit NeuralShader(std::string name = "", std::string code = "");

	ShaderType GetType() const override { return ShaderType::NEURAL; }
	bool IsValid() const override { return !m_compiledCode.empty(); }

	const std::string& GetCode() const { return m_code; }
	const std::string& GetCompiledCode() const { return m_compiledCode; }
	int GetRevision() const { return m_revision; }
	bool IsCompileDirty() const { return m_code != m_compiledCode; }

	void SetCode(std::string code);
	/// Freeze source for publication; runtime import and execution report Python errors.
	bool Compile();
	/// Restore an exact publication during history replay.
	void SetCompiledCode(std::string code);

	template<class Archive>
	void serialize(Archive& ar)
	{
		ar(cereal::base_class<ShaderData>(this),
		   cereal::make_nvp("m_code", m_code),
		   cereal::make_nvp("m_compiledCode", m_compiledCode));
		if constexpr (Archive::is_loading::value)
		{
			if (!m_compiledCode.empty()) BumpVersion();
			++m_revision;
		}
	}

private:
	std::string m_code;
	std::string m_compiledCode;
	int m_revision = 0;
};

} // namespace neurus
