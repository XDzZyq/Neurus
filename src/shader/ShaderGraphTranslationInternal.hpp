#pragma once

#include "shader/ShaderGraphTranslator.hpp"
#include <nlohmann/json.hpp>

namespace neurus::shader_graph {
using Json = nlohmann::json;
using Node = ShaderGraphData::NodeType;
using Value = ShaderGraphData::SocketOutT;

/// Private typed intermediate graph; no persistence or UI dependencies.
class ShaderFlowGraph : public Graph<ShaderValueSocket, ShaderComputationNode> {};

inline const Json& content(const Json& value)
{
	return value.is_object() && value.contains("content") ? value.at("content") : value;
}
inline Json wrap(Json value) { return Json{{"content", std::move(value)}, {"span", nullptr}}; }
inline std::string identifier(const Json& value)
{
	const auto& item = content(value);
	return item.is_string() ? item.get<std::string>() : std::string{};
}
inline Json variable(const std::string& name) { return wrap(Json{{"Variable", wrap(name)}}); }
inline Json expressionStatement(Json expression) { return wrap(Json{{"Expression", wrap(std::move(expression))}}); }
inline Json compound(Json statements) { return wrap(Json{{"statement_list", std::move(statements)}}); }
inline Json compoundStatement(Json statements) { return wrap(Json{{"Compound", compound(std::move(statements))}}); }

std::string typeName(const Json& specifier);
Json typeSpecifier(const std::string& type);
Json declaration(const std::string& type, const std::string& name, const Json& initial = nullptr);
int vectorSize(const std::string& type);
std::string scalarType(const std::string& type);
std::string vectorType(const std::string& scalar, int count);
bool isMatrix(const std::string& type);
bool assignable(const std::string& from, const std::string& to);
std::string swizzleType(const std::string& type, const std::string& mask, bool writable = false);
std::string binaryType(const std::string& operation, const std::string& a, const std::string& b);
std::string binaryName(const std::string& operation);
std::string binaryEnum(const std::string& operation);
std::string callType(const std::string& name, const std::vector<std::string>& arguments);
Json literal(const std::string& type, const std::string& value);

std::shared_ptr<ShaderGraphData> importAST(const ShaderAST& ast, ShaderType stage);
void fuseTerminals(ShaderFlowGraph& flow, ShaderGraphData& graph);
ShaderFlowGraph expandTerminals(const ShaderGraphData& graph);
Json lowerGraph(const ShaderGraphData& graph);

} // namespace neurus::shader_graph
