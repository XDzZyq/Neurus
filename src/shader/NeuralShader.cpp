#include "shader/NeuralShader.hpp"

#include <algorithm>
#include <cctype>

namespace neurus {

NeuralShader::NeuralShader(std::string name, std::string code)
	: ShaderData(std::move(name))
{
	sh_stages[ShaderType::NEURAL].code = std::move(code);
}

void NeuralShader::SetCode(std::string code)
{
	auto& unit = GetStage(ShaderType::NEURAL);
	if (unit.code == code) return;
	unit.code = std::move(code);
	++unit.m_version;
}

bool NeuralShader::Compile()
{
	auto& unit = GetStage(ShaderType::NEURAL);
	if (std::ranges::all_of(unit.code, [](unsigned char c) { return std::isspace(c); }))
	{
		sh_errorMessage = "Neural pass source is empty";
		++unit.m_version;
		return false;
	}
	sh_errorMessage.clear();
	SetCompiledCode(unit.code);
	return true;
}

void NeuralShader::SetCompiledCode(std::string code)
{
	auto& unit = GetStage(ShaderType::NEURAL);
	if (unit.m_compiledCode == code) return;
	unit.m_compiledCode = std::move(code);
	BumpVersion();
	++unit.m_version;
}

} // namespace neurus
