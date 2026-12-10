#include "shader/NeuralShader.hpp"

#include <algorithm>
#include <cctype>

namespace neurus {

NeuralShader::NeuralShader(std::string name, std::string code)
	: ShaderData(std::move(name)), m_code(std::move(code))
{}

void NeuralShader::SetCode(std::string code)
{
	if (m_code == code) return;
	m_code = std::move(code);
	++m_revision;
}

bool NeuralShader::Compile()
{
	if (std::ranges::all_of(m_code, [](unsigned char c) { return std::isspace(c); }))
	{
		sh_errorMessage = "Neural pass source is empty";
		++m_revision;
		return false;
	}
	sh_errorMessage.clear();
	SetCompiledCode(m_code);
	return true;
}

void NeuralShader::SetCompiledCode(std::string code)
{
	if (m_compiledCode == code) return;
	m_compiledCode = std::move(code);
	BumpVersion();
	++m_revision;
}

} // namespace neurus
