/**
 * @file NeuralManifest.cpp
 * @brief JSON parsing, validation, serialization and graph-port conversion for neural manifests.
 */

#include "asset/data/NeuralManifest.hpp"

#include "asset/data/ShaderData.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <limits>
#include <set>
#include <stdexcept>
#include <utility>

namespace neurus {
namespace {

using Json = nlohmann::ordered_json;

struct FormatEntry
{
	GraphFormat format;
	std::string_view name;
	NeuralFormatInfo info;
};

constexpr std::array<FormatEntry, 7> kFormats = {{
	{GraphFormat::Rgba16f, "rgba16f", {4, 8, "float16", "sampler2D", GraphUsage::StorageSampled}},
	{GraphFormat::Rgba8Unorm, "rgba8unorm", {4, 4, "uint8", "sampler2D", GraphUsage::StorageSampled}},
	{GraphFormat::Rgba8Srgb, "rgba8srgb", {4, 4, "uint8", "sampler2D", GraphUsage::ColorSampled}},
	{GraphFormat::R8Unorm, "r8unorm", {1, 1, "uint8", "sampler2D", GraphUsage::StorageSampled}},
	{GraphFormat::R32Uint, "r32uint", {1, 4, "uint32", "usampler2D", GraphUsage::StorageSampled}},
	{GraphFormat::R32Sfloat, "r32sfloat", {1, 4, "float32", "sampler2D", GraphUsage::StorageSampled}},
	{GraphFormat::D32Sfloat, "d32sfloat", {1, 4, "float32", "sampler2D", GraphUsage::DepthSampled}},
}};

constexpr std::array<std::string_view, 15> kDTypeNames = {
	"float16", "bfloat16", "float32", "float64",
	"int8", "int16", "int32", "int64",
	"uint8", "uint16", "uint32", "uint64",
	"bool", "complex64", "complex128",
};

constexpr std::array<std::string_view, 9> kBridgeDTypeNames = {
	"float16", "bfloat16", "float32", "float64",
	"int32", "int64", "uint8", "uint32", "bool",
};

constexpr std::array<std::string_view, 35> kPythonKeywords = {
	"False", "None", "True", "and", "as", "assert", "async", "await", "break",
	"class", "continue", "def", "del", "elif", "else", "except", "finally", "for",
	"from", "global", "if", "import", "in", "is", "lambda", "nonlocal", "not",
	"or", "pass", "raise", "return", "try", "while", "with", "yield",
};

constexpr std::array<std::string_view, 2> kReservedPortNames = {
	"outputs", "output_storage_dtypes",
};

[[noreturn]] void Fail(const std::string& message)
{
	throw std::invalid_argument("Neural manifest: " + message);
}

const NeuralFormatInfo* FindFormatInfo(const GraphFormat format)
{
	for (const auto& entry : kFormats)
	{
		if (entry.format == format)
			return &entry.info;
	}
	return nullptr;
}

bool ValidIdentifier(const std::string_view text)
{
	if (text.empty())
		return false;
	const auto isStart = [](const unsigned char c) {
		return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
	};
	if (!isStart(static_cast<unsigned char>(text.front())))
		return false;
	for (size_t index = 1; index < text.size(); ++index)
	{
		const auto c = static_cast<unsigned char>(text[index]);
		if (!isStart(c) && !(c >= '0' && c <= '9'))
			return false;
	}
	return true;
}

bool ValidPortName(const std::string_view name)
{
	if (!ValidIdentifier(name))
		return false;
	for (const auto keyword : kPythonKeywords)
	{
		if (name == keyword)
			return false;
	}
	for (const auto reserved : kReservedPortNames)
	{
		if (name == reserved)
			return false;
	}
	return true;
}

bool IsSupportedDType(const std::string_view dtype)
{
	for (const auto name : kDTypeNames)
	{
		if (dtype == name)
			return true;
	}
	return false;
}

bool IsBridgeDType(const std::string_view dtype)
{
	for (const auto name : kBridgeDTypeNames)
	{
		if (dtype == name)
			return true;
	}
	return false;
}

bool UsageCompatible(const GraphFormat format, const GraphUsage usage)
{
	if (format == GraphFormat::D32Sfloat)
		return usage == GraphUsage::DepthSampled;
	return usage == GraphUsage::ColorSampled || usage == GraphUsage::StorageSampled;
}

const Json& RequireMember(const Json& object, const char* key, const std::string& owner)
{
	if (!object.is_object() || !object.contains(key))
		Fail(owner + " is missing '" + key + "'");
	return object.at(key);
}

std::string RequireString(const Json& object, const char* key, const std::string& owner)
{
	const auto& value = RequireMember(object, key, owner);
	if (!value.is_string())
		Fail(owner + " field '" + key + "' must be a string");
	return value.get<std::string>();
}

const Json& RequireArray(const Json& object, const char* key, const std::string& owner)
{
	const auto& value = RequireMember(object, key, owner);
	if (!value.is_array())
		Fail(owner + " field '" + key + "' must be an array");
	return value;
}

NeuralDimension ParseDimension(const Json& value, const std::string& owner)
{
	if (value.is_string())
	{
		auto symbol = value.get<std::string>();
		if (!ValidIdentifier(symbol))
			Fail(owner + " has invalid dimension symbol '" + symbol + "'");
		return symbol;
	}
	if (value.is_number_integer())
	{
		if (value.is_number_unsigned())
		{
			const auto raw = value.get<std::uint64_t>();
			if (raw > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
				Fail(owner + " dimension is too large");
			return static_cast<std::int64_t>(raw);
		}
		const auto raw = value.get<std::int64_t>();
		if (raw < 0)
			Fail(owner + " dimension must be nonnegative");
		return raw;
	}
	Fail(owner + " dimension must be a nonnegative integer or symbol");
}

std::vector<NeuralDimension> ParseShape(const Json& port, const std::string& owner)
{
	const auto& array = RequireArray(port, "shape", owner);
	if (array.size() > 32)
		Fail(owner + " shape rank must not exceed 32");
	std::vector<NeuralDimension> shape;
	shape.reserve(array.size());
	for (const auto& value : array)
		shape.push_back(ParseDimension(value, owner));
	return shape;
}

NeuralPortSpec ParsePort(const Json& value, const bool output, std::set<std::string>& names)
{
	const std::string role = output ? "output port" : "input port";
	if (!value.is_object())
		Fail(role + " must be an object");

	const auto kindName = RequireString(value, "kind", role);
	NeuralPortKind kind;
	if (kindName == "image")
		kind = NeuralPortKind::Image;
	else if (kindName == "camera")
		kind = NeuralPortKind::Camera;
	else if (kindName == "buffer")
		kind = NeuralPortKind::Buffer;
	else
		Fail(role + " has unsupported kind '" + kindName + "'");

	const auto name = RequireString(value, "name", role);
	const std::string owner = role + " '" + name + "'";
	if (!ValidPortName(name))
		Fail(role + " has invalid name '" + name + "'");
	if (!names.insert(name).second)
		Fail((output ? "duplicate output port name '" : "duplicate input port name '") + name + "'");
	if (output && kind != NeuralPortKind::Image)
		Fail(owner + " must be image; neural outputs cannot be cameras or buffers");

	const auto type = RequireString(value, "type", owner);
	NeuralPortSpec spec;
	spec.kind = kind;
	spec.name = name;
	spec.type = type;

	switch (kind)
	{
	case NeuralPortKind::Image:
	{
		const auto formatName = RequireString(value, "format", owner);
		const auto format = ParseNeuralFormat(formatName);
		if (!format)
			Fail(owner + " has unsupported format '" + formatName + "'");
		const auto* formatInfo = FindFormatInfo(*format);
		const auto expectedType = output ? std::string_view("image2D") : formatInfo->inputType;
		if (type != expectedType)
			Fail(owner + " type '" + type + "' does not match expected '" + std::string(expectedType) + "'");

		const auto usageName = RequireString(value, "usage", owner);
		const auto usage = ParseNeuralUsage(usageName);
		if (!usage)
			Fail(owner + " has unsupported usage '" + usageName + "'");
		if (!UsageCompatible(*format, *usage))
			Fail(owner + " usage '" + usageName + "' is incompatible with format '" + formatName + "'");

		const auto modelDType = RequireString(value, "model_dtype", owner);
		if (!IsSupportedDType(modelDType))
			Fail(owner + " has unsupported model dtype '" + modelDType + "'");
		const auto storageDType = RequireString(value, "storage_dtype", owner);
		if (!IsSupportedDType(storageDType))
			Fail(owner + " has unsupported storage dtype '" + storageDType + "'");
		if (storageDType != formatInfo->storageDType)
			Fail(owner + " storage dtype '" + storageDType + "' does not match format '"
			     + formatName + "' (" + std::string(formatInfo->storageDType) + ")");

		auto shape = ParseShape(value, owner);
		if (shape.size() != 3)
			Fail(owner + " image shape must be (H, W, channels)");
		const auto* channels = std::get_if<std::int64_t>(&shape.back());
		if (!channels)
			Fail(owner + " image shape channel dimension must be an integer");
		if (*channels != static_cast<std::int64_t>(formatInfo->channels))
			Fail(owner + " image shape channels " + std::to_string(*channels)
			     + " do not match format '" + formatName + "' ("
			     + std::to_string(formatInfo->channels) + ")");

		spec.modelDType = modelDType;
		spec.storageDType = storageDType;
		spec.shape = std::move(shape);
		spec.format = *format;
		spec.usage = *usage;
		break;
	}
	case NeuralPortKind::Camera:
		if (type != "CameraUBO")
			Fail(owner + " camera type must be 'CameraUBO'");
		break;
	case NeuralPortKind::Buffer:
		if (type != "StorageBuffer" && type != "UniformBuffer")
			Fail(owner + " buffer type must be 'StorageBuffer' or 'UniformBuffer'");
		{
			const auto dtype = RequireString(value, "dtype", owner);
			if (!IsBridgeDType(dtype))
				Fail(owner + " has unsupported dtype '" + dtype + "'");
			spec.modelDType = dtype;
			spec.storageDType = dtype;
			spec.shape = ParseShape(value, owner);
		}
		break;
	}
	return spec;
}

Json SerializeShape(const std::vector<NeuralDimension>& shape)
{
	Json array = Json::array();
	for (const auto& dimension : shape)
	{
		if (const auto* integer = std::get_if<std::int64_t>(&dimension))
			array.push_back(*integer);
		else
			array.push_back(std::get<std::string>(dimension));
	}
	return array;
}

Json SerializePort(const NeuralPortSpec& port)
{
	Json object = Json::object();
	switch (port.kind)
	{
	case NeuralPortKind::Image:
		object["kind"] = "image";
		object["name"] = port.name;
		object["type"] = port.type;
		object["model_dtype"] = port.modelDType;
		object["storage_dtype"] = port.storageDType;
		object["shape"] = SerializeShape(port.shape);
		object["format"] = std::string(NeuralFormatName(port.format));
		object["usage"] = std::string(NeuralUsageName(port.usage));
		break;
	case NeuralPortKind::Camera:
		object["kind"] = "camera";
		object["name"] = port.name;
		object["type"] = port.type;
		break;
	case NeuralPortKind::Buffer:
		object["kind"] = "buffer";
		object["name"] = port.name;
		object["type"] = port.type;
		object["dtype"] = port.modelDType.empty() ? port.storageDType : port.modelDType;
		object["shape"] = SerializeShape(port.shape);
		break;
	}
	return object;
}

} // namespace

std::optional<GraphFormat> ParseNeuralFormat(const std::string_view name)
{
	for (const auto& entry : kFormats)
	{
		if (entry.name == name)
			return entry.format;
	}
	return std::nullopt;
}

std::optional<GraphUsage> ParseNeuralUsage(const std::string_view name)
{
	if (name == "color_sampled")
		return GraphUsage::ColorSampled;
	if (name == "storage_sampled")
		return GraphUsage::StorageSampled;
	if (name == "depth_sampled")
		return GraphUsage::DepthSampled;
	return std::nullopt;
}

std::string_view NeuralFormatName(const GraphFormat format)
{
	for (const auto& entry : kFormats)
	{
		if (entry.format == format)
			return entry.name;
	}
	return {};
}

std::string_view NeuralUsageName(const GraphUsage usage)
{
	switch (usage)
	{
	case GraphUsage::ColorSampled:   return "color_sampled";
	case GraphUsage::StorageSampled: return "storage_sampled";
	case GraphUsage::DepthSampled:   return "depth_sampled";
	case GraphUsage::Logical:        return {};
	}
	return {};
}

std::optional<NeuralFormatInfo> QueryNeuralFormat(const GraphFormat format)
{
	if (const auto* info = FindFormatInfo(format))
		return *info;
	return std::nullopt;
}

NeuralManifest ParseNeuralManifest(const std::string_view json)
{
	Json document;
	try
	{
		document = Json::parse(json.begin(), json.end());
	}
	catch (const std::exception& error)
	{
		throw std::invalid_argument(std::string("Invalid neural manifest JSON: ") + error.what());
	}
	if (!document.is_object())
		Fail("root must be an object");

	const auto& inputs = RequireArray(document, "inputs", "manifest");
	const auto& outputs = RequireArray(document, "outputs", "manifest");

	NeuralManifest manifest;
	std::set<std::string> inputNames;
	std::set<std::string> outputNames;
	for (const auto& port : inputs)
		manifest.inputs.push_back(ParsePort(port, false, inputNames));
	for (const auto& port : outputs)
		manifest.outputs.push_back(ParsePort(port, true, outputNames));
	if (manifest.outputs.empty())
		Fail("manifest requires at least one output");
	return manifest;
}

std::string SerializeNeuralManifest(const NeuralManifest& manifest)
{
	Json document = Json::object();
	Json inputs = Json::array();
	for (const auto& port : manifest.inputs)
		inputs.push_back(SerializePort(port));
	Json outputs = Json::array();
	for (const auto& port : manifest.outputs)
		outputs.push_back(SerializePort(port));
	document["inputs"] = std::move(inputs);
	document["outputs"] = std::move(outputs);
	return document.dump();
}

NeuralManifest IdentityNeuralManifest()
{
	NeuralPortSpec input;
	input.kind = NeuralPortKind::Image;
	input.name = "image";
	input.type = "sampler2D";
	input.modelDType = "float16";
	input.storageDType = "float16";
	input.shape = {std::string("H"), std::string("W"), std::int64_t{4}};
	input.format = GraphFormat::Rgba16f;
	input.usage = GraphUsage::StorageSampled;

	NeuralPortSpec output = input;
	output.name = "outputImage";
	output.type = "image2D";

	NeuralManifest manifest;
	manifest.inputs.push_back(std::move(input));
	manifest.outputs.push_back(std::move(output));
	return manifest;
}

const NeuralManifest* CompiledNeuralManifest(const ShaderData& shader)
{
	if (shader.GetType() != ShaderType::NEURAL)
		return nullptr;
	const auto* unit = shader.FindStage(ShaderType::NEURAL);
	if (!unit || unit->m_compiledCode.empty() || !unit->neuralManifest)
		return nullptr;
	return &*unit->neuralManifest;
}

CPUPorts NeuralPassPorts(const NeuralManifest& manifest)
{
	CPUPorts ports;
	ports.kind = "NeuralPass";
	for (const auto& input : manifest.inputs)
	{
		ports.Add({input.name, PortDirection::Input, input.type, 0, 0, std::nullopt, false});
	}
	for (const auto& output : manifest.outputs)
	{
		const GraphOutputTag tag{output.format, output.usage, GraphExtent::Render, GraphLayers::Single};
		ports.Add({output.name, PortDirection::Output, output.type, 0, 0, tag, false});
	}
	return ports;
}

} // namespace neurus
