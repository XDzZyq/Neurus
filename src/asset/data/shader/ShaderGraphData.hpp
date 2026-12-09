#pragma once

#include "core/Graph.hpp"
#include "asset/data/shader/ShaderStage.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace neurus {

enum class ShaderNodeKind
{
	Input, Output, Constant, Math, VectorMath, MatrixMath, PickDimension,
	Combine, ReplaceDimensions, MakeStruct, BreakStruct, ArrayElement,
	TextureSample, FunctionCall, IfElse, Select, Code, Effect,
	LoopBegin, LoopEnd, LoopContinue, LoopBreak,
	ArrayConstruct, ArrayRead, ArrayUpdate, BufferRead
};

/// A typed computation socket. Its identity is independent of its display name.
struct ShaderValueSocket
{
	std::string id;
	std::string type;
	std::string semantic;
	std::string defaultValue;
	bool effect = false;
	std::string sourceStorage; ///< Source category retained after terminal grouping.
	std::string sourceDeclaration; ///< Declaration identity for block and binding details.
	bool operator==(const ShaderValueSocket&) const = default;
};

/// Passive operation parameters and source provenance, never a compiler service.
struct ShaderComputationNode
{
	std::string id, function, region, label;
	ShaderNodeKind kind = ShaderNodeKind::Constant;
	std::string operation, type, value, member;
	std::string variableTag; ///< Optional source variable represented by this computed value.
	std::string sourcePath;
	std::string syntax; ///< Owned AST payload for preserved declarations and source access.
	std::map<std::string, std::string> properties;
	float x = 0.0f, y = 0.0f;
	float width = 0.0f; ///< Zero uses the width required by the node contents.
	bool positioned = false;
	bool editable = true;
	bool operator==(const ShaderComputationNode&) const = default;
};

struct ShaderGraphFunction
{
	std::string id, name, returnType, sourcePath;
	bool editable = true;
	std::string diagnostic;
	bool operator==(const ShaderGraphFunction&) const = default;
};

enum class ShaderGraphRegionKind { IfTrue, IfFalse, LoopHeader, LoopBody, LoopStep };

/// A structured control region. Child regions retain conditional execution.
struct ShaderGraphRegion
{
	std::string id, parent, function, conditionNode;
	bool whenTrue = true;
	ShaderGraphRegionKind kind = ShaderGraphRegionKind::IfTrue;
	std::vector<std::string> statements;
	bool operator==(const ShaderGraphRegion&) const = default;
};

struct ShaderGraphLoopSlot
{
	std::string id, name, type, beginInput, beginOutput, endInput, endOutput;
	bool operator==(const ShaderGraphLoopSlot&) const = default;
};

struct ShaderGraphLoop
{
	std::string id, function, parent, beginNode, endNode, headerRegion, bodyRegion, stepRegion;
	std::vector<ShaderGraphLoopSlot> carried;
	bool operator==(const ShaderGraphLoop&) const = default;
};

struct ShaderGraphDeclaration
{
	std::string id, name, type, storage, instance;
	int set = -1, binding = -1, location = -1;
	std::vector<std::pair<std::string, std::string>> fields;
	bool operator==(const ShaderGraphDeclaration&) const = default;
};

/// Serialized socket field used by operation history; live snapshots own a cloned node.
struct ShaderGraphSocketValue
{
	std::string name;
	ShaderValueSocket data;
	bool operator==(const ShaderGraphSocketValue&) const = default;
};

/// Stable endpoint identities; never stores pointers into a particular graph instance.
struct ShaderGraphLinkValue
{
	std::string sourceNode, output, targetNode, input;
	bool operator==(const ShaderGraphLinkValue&) const = default;
};

struct ShaderGraphNodeValue
{
	std::shared_ptr<const Node<ShaderValueSocket, ShaderComputationNode>> node;
	std::vector<ShaderGraphLinkValue> links;
	std::size_t index = 0;
};

struct ShaderGraphConnectionValue
{
	std::string sourceNode, output, inputType, nodeType, outputType;
};

/// Authoring data for all entry/function regions in one shader stage.
class ShaderGraphData : public Graph<ShaderValueSocket, ShaderComputationNode>
{
public:
	using Base = Graph<ShaderValueSocket, ShaderComputationNode>;
	ShaderType stage = ShaderType::VERTEX;
	std::uint64_t nextId = 1;
	std::string sourceTree; ///< Import baseline for untouched declarations and Code-only functions.
	std::vector<ShaderGraphFunction> functions;
	std::vector<ShaderGraphRegion> regions;
	std::vector<ShaderGraphLoop> loops;
	std::vector<ShaderGraphDeclaration> declarations;
	std::vector<std::string> diagnostics;

	/// Round-trip passive graph data, including unconnected draft nodes and layout.
	std::string Serialize() const;
	static std::shared_ptr<ShaderGraphData> Deserialize(const std::string& data);
	std::shared_ptr<ShaderGraphData> Clone() const;
	/// Add missing terminals and order input sockets after graph mapping.
	void CompleteTerminals();
	/// Mirror persisted shader identities into the generic graph identities.
	void SyncGraphIds();
	NodeType* Find(const std::string& id);
	const NodeType* Find(const std::string& id) const;
	std::optional<ShaderGraphNodeValue> NodeValue(const std::string& id) const;
	void SetNodeValue(const std::string& id, const std::optional<ShaderGraphNodeValue>& value);
	ShaderGraphConnectionValue ConnectionValue(const std::string& node, const std::string& input) const;
	void SetConnectionValue(const std::string& node, const std::string& input,
	                        const ShaderGraphConnectionValue& value);
	bool operator==(const ShaderGraphData& other) const;
};

/// Stable, language-independent operation names for menus and inspectors.
std::string ShaderNodeKindName(ShaderNodeKind kind);

} // namespace neurus
