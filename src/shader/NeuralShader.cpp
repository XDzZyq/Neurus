#include "shader/NeuralShader.hpp"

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
	unit.compileDirty = unit.code != unit.m_compiledCode;
	++unit.m_version;
}

bool NeuralShader::HasCompiledProgram() const
{
	const auto& unit = GetStage(ShaderType::NEURAL);
	return !unit.m_compiledCode.empty() && unit.neuralManifest.has_value();
}

const NeuralManifest& NeuralShader::GetManifest() const
{
	static const NeuralManifest empty;
	const auto& unit = GetStage(ShaderType::NEURAL);
	return unit.neuralManifest ? *unit.neuralManifest : empty;
}

void NeuralShader::SetCompiledProgram(std::string source, NeuralManifest manifest)
{
	auto& unit = GetStage(ShaderType::NEURAL);
	if (source.empty())
	{
		if (unit.m_compiledCode.empty() && !unit.neuralManifest.has_value())
			return;
		unit.m_compiledCode.clear();
		unit.neuralManifest.reset();
	}
	else
	{
		if (unit.m_compiledCode == source && unit.neuralManifest && *unit.neuralManifest == manifest)
			return;
		unit.m_compiledCode = std::move(source);
		unit.neuralManifest = std::move(manifest);
	}
	unit.compileDirty = unit.code != unit.m_compiledCode;
	BumpVersion();
	++unit.m_version;
}

} // namespace neurus
