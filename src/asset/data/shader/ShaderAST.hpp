#pragma once

#include "core/Graph.hpp"

#include <string>
#include <vector>
#include <memory>

namespace neurus {

struct ShaderASTSocket
{
	std::size_t operand = 0;
	std::string role;
	bool expression = false;
};

struct ShaderASTNode
{
	std::string id, parent, kind, label, source, function;
	bool expression = false;
};

/// An operand edge in the editable syntax graph. IDs are valid for one document revision.
struct ShaderAstInput
{
	std::string name;
	std::string node;
	bool operator==(const ShaderAstInput&) const = default;
};

/// Presentation-independent view of one node in the GLSL AST.
struct ShaderAstNode
{
	std::string id, parent, kind, label, source, function;
	std::vector<ShaderAstInput> inputs;
	bool expression = false;
	bool operator==(const ShaderAstNode&) const = default;
};

/// Owned CPU representation. No Rust pointers, compiler state, Qt or GPU objects cross this boundary.
struct ShaderAST
{
	using Tree = Graph<ShaderASTSocket, ShaderASTNode>;
	std::string tree;
	std::vector<ShaderAstNode> nodes;
	std::string error;
	std::string source;
	std::string legacySource; ///< Baseline for compatibility edits to ShaderStruct fields.
	std::shared_ptr<const Tree> graph;
	bool operator==(const ShaderAST& other) const
	{
		return tree == other.tree && nodes == other.nodes && error == other.error
		    && source == other.source && legacySource == other.legacySource;
	}
};

} // namespace neurus
