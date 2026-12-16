#pragma once

#include "asset/data/shader/ShaderAST.hpp"
#include <cstddef>
#include <string>

namespace neurus {

/// glsl-lang parsing, AST editing and GLSL emission. Compilation remains shaderc's responsibility.
class ShaderAstBackend
{
public:
	static ShaderAST Parse(const std::string& source);
	/// Only definite grammar failures, not unsupported constructs or projection errors.
	static bool IsDefiniteSyntaxError(const std::string& diagnostic);
	static std::string Generate(const ShaderAST& document);
	static std::string Replace(const ShaderAST& document, const std::string& nodeId, const std::string& source);
	static std::string Connect(const ShaderAST& document, const std::string& sourceNode, const std::string& targetNode, std::size_t input);
	static std::string Remove(const ShaderAST& document, const std::string& nodeId);
	static std::string Append(const ShaderAST& document, const std::string& parent, const std::string& source);
	static std::string MergeLegacy(const ShaderAST& document, const std::string& before, const std::string& after);
	static std::string Reflect(const ShaderAST& document);
	static std::string ReflectSource(const std::string& source);
	static std::string MergeSource(const std::string& source, const std::string& before, const std::string& after);
};

} // namespace neurus
