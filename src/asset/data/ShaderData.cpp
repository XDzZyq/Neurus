/**
 * @file ShaderData.cpp
 * @brief ShaderData stage access, source file IO and identity.
 */

#include "ShaderData.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceOutputArchive.hpp"

#include "core/Log.hpp"

#include <filesystem>
#include <algorithm>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <stdexcept>

namespace neurus {
namespace
{
std::string expandSourceIncludes(const AssetPath& sourcePath, const std::string& code,
	std::set<std::filesystem::path>& active, int depth = 0)
{
	if (depth > 16) throw std::invalid_argument("Shader include depth exceeds 16");
	std::istringstream input(code);
	std::string line, result;
	while (std::getline(input, line))
	{
		const auto marker = line.find("#include");
		if (marker != std::string::npos && marker == line.find_first_not_of(" \t"))
		{
			const auto quote = line.find('"', marker + 8);
			const auto end = quote == std::string::npos ? quote : line.find('"', quote + 1);
			if (quote == std::string::npos || end == std::string::npos)
				throw std::invalid_argument("Shader includes require quoted local paths");
			const auto literal = line.substr(quote + 1, end - quote - 1);
			if (literal.empty() || Utf8AssetPath(literal).has_root_path())
				throw std::invalid_argument("Shader include must be relative to " + sourcePath.Description());
			const AssetPath include = sourcePath.Relative(literal);
			const auto resolved = include.Resolve();
			if (!active.insert(resolved).second) throw std::invalid_argument("Shader include cycle");
			std::error_code error;
			if (std::filesystem::file_size(resolved, error) > 1024 * 1024 && !error)
				throw std::invalid_argument("Shader include exceeds 1 MiB: " + include.Description());
			std::ifstream file(resolved);
			if (!file)
				throw std::runtime_error("Cannot read shader include '" + literal + "' from " + sourcePath.Description());
			const std::string contents{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
			if (file.bad()) throw std::runtime_error("Cannot read shader include: " + include.Description());
			result += expandSourceIncludes(include, contents, active, depth + 1);
			if (sourcePath.IsBound()) sourcePath.Store().RecordLoadedDependency(sourcePath, include);
			active.erase(resolved);
		}
		else result += line + '\n';
		if (result.size() > 1024 * 1024)
			throw std::invalid_argument("Expanded shader exceeds the 1 MiB source limit");
	}
	return result;
}
} // namespace

std::string ShaderData::ExpandSourceIncludes(const AssetPath& path, const std::string& source)
{
	if (source.find("#include") == std::string::npos) return source;
	std::set<std::filesystem::path> active;
	if (!path.empty()) active.insert(path.Resolve());
	return expandSourceIncludes(path, source, active);
}

// --------------------------------------
// Constructor - initialises name only; sh_stages starts empty
// --------------------------------------

ShaderData::ShaderData(std::string name)
	: sh_name(std::move(name))
{
}

// --------------------------------------
// Stage accessors
// --------------------------------------

bool ShaderData::IsValid() const
{
	const auto ready = [this](ShaderType type)
	{
		const ShaderUnit* stage = FindStage(type);
		return stage && !stage->spv.empty();
	};
	if (GetType() == ShaderType::COMPUTE)
		return ready(ShaderType::COMPUTE);
	if (GetType() == ShaderType::VERTEX)
		return ready(ShaderType::VERTEX) && ready(ShaderType::FRAGMENT);
	return false;
}

bool ShaderData::HasGraphDraft() const
{
	return std::ranges::any_of(sh_stages, [](const auto& stage) {
		return stage.second.graphAuthored && stage.second.graph;
	});
}

bool ShaderData::HasStage(ShaderType type) const
{
	return sh_stages.count(type) > 0;
}

ShaderUnit* ShaderData::FindStage(ShaderType type)
{
	auto it = sh_stages.find(type);
	return it == sh_stages.end() ? nullptr : &it->second;
}

const ShaderUnit* ShaderData::FindStage(ShaderType type) const
{
	auto it = sh_stages.find(type);
	return it == sh_stages.end() ? nullptr : &it->second;
}

ShaderUnit& ShaderData::GetStage(ShaderType type)
{
	return sh_stages[type];
}

const ShaderUnit& ShaderData::GetStage(ShaderType type) const
{
	return sh_stages.at(type);
}

// --------------------------------------
// Type -> string conversion
// --------------------------------------

std::string ShaderData::TypeToString(ShaderType type)
{
	switch (type)
	{
	case ShaderType::VERTEX:   return "VERTEX";
	case ShaderType::FRAGMENT: return "FRAGMENT";
	case ShaderType::COMPUTE:  return "COMPUTE";
	case ShaderType::GEOMETRY: return "GEOMETRY";
	case ShaderType::NEURAL:   return "NEURAL";
	default:                   return "UNKNOWN";
	}
}

// --------------------------------------
// Source file IO
// --------------------------------------

std::string ShaderData::ResolveSourcePath(const std::string& path)
{
	return ResolveAssetPath(path);
}

void ShaderData::PrepareSourceExport(const ResourceOutputArchive& output, bool deferred) const
{
	if (!output.AssetCopies()) return;
	for (const auto& entry : sh_stages)
	{
		const auto& stage = entry.second;
		if (stage.path.empty()) continue;
		const auto source = output.ExportSource(stage.path, deferred);
		if (!source.IsBound()) continue;
		// Discover files using the same bounded reader, without a parser or compiler.
		if (!stage.graphAuthored && stage.code.find("#include") != std::string::npos)
			(void)ExpandSourceIncludes(source, stage.code);
		else
		{
			std::string error;
			const auto contents = ReadSource(source, &error);
			if (!contents) throw std::runtime_error(error);
			// An imported shader's editable code may already have expanded its
			// includes. Discover the original source edges for the owned archive.
			if (contents->find("#include") != std::string::npos)
				(void)ExpandSourceIncludes(source, *contents);
		}
	}
}

std::optional<std::string> ShaderData::ReadSource(const AssetPath& path, std::string* error)
{
	if (error)
		error->clear();
	const auto resolved = path.Resolve();
	const auto fail = [&path, &resolved, error](const char* reason) -> std::optional<std::string>
	{
		const auto utf8 = resolved.u8string();
		const std::string message = std::string(reason) + " '" + path.Description()
		                          + "' (resolved to '" + std::string(utf8.begin(), utf8.end()) + "')";
		if (error)
			*error = message;
		else
			NEURUS_ERR("[ShaderData] " << message);
		return std::nullopt;
	};

	std::error_code sizeError;
	if (std::filesystem::file_size(resolved, sizeError) > 1024 * 1024 && !sizeError)
		throw std::invalid_argument("Shader exceeds the 1 MiB source limit: " + path.Description());
	std::ifstream file(resolved);
	if (!file.is_open())
		return fail("cannot open file");
	std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	if (file.bad())
		return fail("cannot read file");
	if (source.empty())
		return fail("file is empty");
	if (source.size() > 1024 * 1024)
		throw std::invalid_argument("Shader exceeds the 1 MiB source limit");
	return ExpandSourceIncludes(path, source);
}

} // namespace neurus
