#pragma once

#include "asset/data/shader/ShaderAst.hpp"
#include <cstddef>
#include <string>

namespace neurus {

/// glsl-lang parsing, AST editing and GLSL emission. Compilation remains shaderc's responsibility.
class ShaderAstBackend
{
public:
	static ShaderAstDocument Parse(const std::string& source);
	static std::string Generate(const ShaderAstDocument& document);
	static std::string Replace(const ShaderAstDocument& document, const std::string& nodeId, const std::string& source);
	static std::string Connect(const ShaderAstDocument& document, const std::string& sourceNode, const std::string& targetNode, std::size_t input);
	static std::string Remove(const ShaderAstDocument& document, const std::string& nodeId);
	static std::string Append(const ShaderAstDocument& document, const std::string& parent, const std::string& source);
	static std::string MergeLegacy(const ShaderAstDocument& document, const std::string& before, const std::string& after);
	static std::string Reflect(const ShaderAstDocument& document);
};

} // namespace neurus
