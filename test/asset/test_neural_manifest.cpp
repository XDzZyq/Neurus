/**
 * @file test_neural_manifest.cpp
 * @brief Parsing, validation, serialization and graph-port mapping for neural manifests.
 */

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "asset/data/NeuralManifest.hpp"
#include "asset/data/render_graph/CPUPorts.hpp"

namespace {

using Json = nlohmann::ordered_json;

constexpr char kFullManifest[] = R"({
	"inputs": [
		{"kind": "image", "name": "albedo", "type": "sampler2D", "model_dtype": "float32",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "camera", "name": "view", "type": "CameraUBO"},
		{"kind": "image", "name": "ids", "type": "usampler2D", "model_dtype": "int32",
		 "storage_dtype": "uint32", "shape": ["H", "W", 1], "format": "r32uint",
		 "usage": "storage_sampled"},
		{"kind": "buffer", "name": "lights", "type": "StorageBuffer", "dtype": "float32",
		 "shape": ["N", 12]}
	],
	"outputs": [
		{"kind": "image", "name": "colorOut", "type": "image2D", "model_dtype": "float32",
		 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "unormOut", "type": "image2D", "model_dtype": "float16",
		 "storage_dtype": "uint8", "shape": ["H", "W", 4], "format": "rgba8unorm",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "srgbOut", "type": "image2D", "model_dtype": "bfloat16",
		 "storage_dtype": "uint8", "shape": ["H", "W", 4], "format": "rgba8srgb",
		 "usage": "color_sampled"},
		{"kind": "image", "name": "maskOut", "type": "image2D", "model_dtype": "float32",
		 "storage_dtype": "uint8", "shape": ["H", "W", 1], "format": "r8unorm",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "countOut", "type": "image2D", "model_dtype": "int64",
		 "storage_dtype": "uint32", "shape": ["H", "W", 1], "format": "r32uint",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "scalarOut", "type": "image2D", "model_dtype": "float32",
		 "storage_dtype": "float32", "shape": ["H", "W", 1], "format": "r32sfloat",
		 "usage": "storage_sampled"},
		{"kind": "image", "name": "depthOut", "type": "image2D", "model_dtype": "float32",
		 "storage_dtype": "float32", "shape": ["H", "W", 1], "format": "d32sfloat",
		 "usage": "depth_sampled"}
	]
})";

Json BaseManifest()
{
	return Json::parse(kFullManifest);
}

void ExpectInvalid(const Json& document)
{
	EXPECT_THROW(neurus::ParseNeuralManifest(document.dump()), std::invalid_argument);
}

struct FormatExpectation
{
	neurus::GraphFormat format;
	const char* name;
	std::uint32_t channels;
	std::uint32_t bytesPerPixel;
	const char* storageDType;
	const char* inputType;
	neurus::GraphUsage defaultUsage;
	const char* usageName;
};

constexpr FormatExpectation kFormatExpectations[] = {
	{neurus::GraphFormat::Rgba16f, "rgba16f", 4, 8, "float16", "sampler2D",
	 neurus::GraphUsage::StorageSampled, "storage_sampled"},
	{neurus::GraphFormat::Rgba8Unorm, "rgba8unorm", 4, 4, "uint8", "sampler2D",
	 neurus::GraphUsage::StorageSampled, "storage_sampled"},
	{neurus::GraphFormat::Rgba8Srgb, "rgba8srgb", 4, 4, "uint8", "sampler2D",
	 neurus::GraphUsage::ColorSampled, "color_sampled"},
	{neurus::GraphFormat::R8Unorm, "r8unorm", 1, 1, "uint8", "sampler2D",
	 neurus::GraphUsage::StorageSampled, "storage_sampled"},
	{neurus::GraphFormat::R32Uint, "r32uint", 1, 4, "uint32", "usampler2D",
	 neurus::GraphUsage::StorageSampled, "storage_sampled"},
	{neurus::GraphFormat::R32Sfloat, "r32sfloat", 1, 4, "float32", "sampler2D",
	 neurus::GraphUsage::StorageSampled, "storage_sampled"},
	{neurus::GraphFormat::D32Sfloat, "d32sfloat", 1, 4, "float32", "sampler2D",
	 neurus::GraphUsage::DepthSampled, "depth_sampled"},
};

} // namespace

TEST(NeuralManifest, RoundTripsOrderedDynamicManifestForEveryFormatAndUsage)
{
	const auto manifest = neurus::ParseNeuralManifest(kFullManifest);
	ASSERT_EQ(manifest.inputs.size(), 4u);
	ASSERT_EQ(manifest.outputs.size(), 7u);

	const auto& albedo = manifest.inputs[0];
	EXPECT_EQ(albedo.kind, neurus::NeuralPortKind::Image);
	EXPECT_EQ(albedo.name, "albedo");
	EXPECT_EQ(albedo.type, "sampler2D");
	EXPECT_EQ(albedo.modelDType, "float32");
	EXPECT_EQ(albedo.storageDType, "float16");
	EXPECT_EQ(albedo.format, neurus::GraphFormat::Rgba16f);
	EXPECT_EQ(albedo.usage, neurus::GraphUsage::StorageSampled);
	ASSERT_EQ(albedo.shape.size(), 3u);
	EXPECT_EQ(std::get<std::string>(albedo.shape[0]), "H");
	EXPECT_EQ(std::get<std::string>(albedo.shape[1]), "W");
	EXPECT_EQ(std::get<std::int64_t>(albedo.shape[2]), 4);

	const auto& camera = manifest.inputs[1];
	EXPECT_EQ(camera.kind, neurus::NeuralPortKind::Camera);
	EXPECT_EQ(camera.name, "view");
	EXPECT_EQ(camera.type, "CameraUBO");
	EXPECT_TRUE(camera.modelDType.empty());
	EXPECT_TRUE(camera.storageDType.empty());
	EXPECT_TRUE(camera.shape.empty());
	EXPECT_EQ(camera.format, neurus::GraphFormat::None);
	EXPECT_EQ(camera.usage, neurus::GraphUsage::Logical);

	const auto& ids = manifest.inputs[2];
	EXPECT_EQ(ids.type, "usampler2D");
	EXPECT_EQ(ids.format, neurus::GraphFormat::R32Uint);
	EXPECT_EQ(ids.storageDType, "uint32");
	EXPECT_EQ(ids.modelDType, "int32");

	const auto& lights = manifest.inputs[3];
	EXPECT_EQ(lights.kind, neurus::NeuralPortKind::Buffer);
	EXPECT_EQ(lights.name, "lights");
	EXPECT_EQ(lights.type, "StorageBuffer");
	EXPECT_EQ(lights.modelDType, "float32");
	EXPECT_EQ(lights.storageDType, "float32");
	ASSERT_EQ(lights.shape.size(), 2u);
	EXPECT_EQ(std::get<std::string>(lights.shape[0]), "N");
	EXPECT_EQ(std::get<std::int64_t>(lights.shape[1]), 12);

	for (size_t index = 0; index < std::size(kFormatExpectations); ++index)
	{
		SCOPED_TRACE(kFormatExpectations[index].name);
		const auto& output = manifest.outputs[index];
		EXPECT_EQ(output.kind, neurus::NeuralPortKind::Image);
		EXPECT_EQ(output.type, "image2D");
		EXPECT_EQ(output.format, kFormatExpectations[index].format);
		EXPECT_EQ(output.usage, kFormatExpectations[index].defaultUsage);
		EXPECT_EQ(output.storageDType, kFormatExpectations[index].storageDType);
		ASSERT_EQ(output.shape.size(), 3u);
		EXPECT_EQ(std::get<std::int64_t>(output.shape.back()),
		          static_cast<std::int64_t>(kFormatExpectations[index].channels));
	}

	const auto serialized = neurus::SerializeNeuralManifest(manifest);
	EXPECT_EQ(Json::parse(serialized), BaseManifest());
	const auto reparsed = neurus::ParseNeuralManifest(serialized);
	EXPECT_EQ(reparsed, manifest);
	EXPECT_EQ(neurus::SerializeNeuralManifest(reparsed), serialized);

	// Input and output namespaces are separate.
	Json shared = BaseManifest();
	shared["outputs"][0]["name"] = "albedo";
	EXPECT_NO_THROW(neurus::ParseNeuralManifest(shared.dump()));

	Json uniformBuffer = BaseManifest();
	uniformBuffer["inputs"][3]["type"] = "UniformBuffer";
	const auto parsedUniform = neurus::ParseNeuralManifest(uniformBuffer.dump());
	ASSERT_EQ(parsedUniform.inputs.size(), 4u);
	EXPECT_EQ(parsedUniform.inputs[3].type, "UniformBuffer");
}

TEST(NeuralManifest, FormatTableAndNameParsingCoverEverySupportedValue)
{
	for (const auto& expected : kFormatExpectations)
	{
		SCOPED_TRACE(expected.name);
		EXPECT_EQ(std::string(neurus::NeuralFormatName(expected.format)), std::string(expected.name));
		const auto parsed = neurus::ParseNeuralFormat(expected.name);
		ASSERT_TRUE(parsed.has_value());
		EXPECT_EQ(*parsed, expected.format);

		const auto info = neurus::QueryNeuralFormat(expected.format);
		ASSERT_TRUE(info.has_value());
		EXPECT_EQ(info->channels, expected.channels);
		EXPECT_EQ(info->bytesPerPixel, expected.bytesPerPixel);
		EXPECT_EQ(std::string(info->storageDType), std::string(expected.storageDType));
		EXPECT_EQ(std::string(info->inputType), std::string(expected.inputType));
		EXPECT_EQ(info->defaultUsage, expected.defaultUsage);
		EXPECT_EQ(std::string(neurus::NeuralUsageName(expected.defaultUsage)), std::string(expected.usageName));
		EXPECT_EQ(neurus::ParseNeuralUsage(expected.usageName), expected.defaultUsage);
	}
	EXPECT_FALSE(neurus::ParseNeuralFormat("rgba8").has_value());
	EXPECT_FALSE(neurus::ParseNeuralFormat("rgba32f").has_value());
	EXPECT_FALSE(neurus::ParseNeuralFormat("none").has_value());
	EXPECT_FALSE(neurus::ParseNeuralUsage("logical").has_value());
	EXPECT_FALSE(neurus::ParseNeuralUsage("unknown").has_value());
	EXPECT_FALSE(neurus::QueryNeuralFormat(neurus::GraphFormat::None).has_value());
	EXPECT_TRUE(neurus::NeuralFormatName(neurus::GraphFormat::None).empty());
	EXPECT_TRUE(neurus::NeuralUsageName(neurus::GraphUsage::Logical).empty());
}

TEST(NeuralManifest, PassPortsMatchManifestOrderTypesAndOutputTags)
{
	const auto manifest = neurus::ParseNeuralManifest(kFullManifest);
	const auto ports = neurus::NeuralPassPorts(manifest);
	EXPECT_EQ(ports.kind, "NeuralPass");
	EXPECT_TRUE(ports.problems.empty());
	ASSERT_EQ(ports.ports.size(), manifest.inputs.size() + manifest.outputs.size());

	const auto expectInput = [&](size_t index, const char* name, const char* type) {
		const auto& port = ports.ports[index];
		EXPECT_EQ(port.name, name);
		EXPECT_EQ(port.direction, neurus::PortDirection::Input);
		EXPECT_EQ(port.type, type);
		EXPECT_EQ(port.binding, 0u);
		EXPECT_EQ(port.location, 0u);
		EXPECT_FALSE(port.tag.has_value());
		EXPECT_FALSE(port.optional);
	};
	expectInput(0, "albedo", "sampler2D");
	expectInput(1, "view", "CameraUBO");
	expectInput(2, "ids", "usampler2D");
	expectInput(3, "lights", "StorageBuffer");

	for (size_t index = 0; index < manifest.outputs.size(); ++index)
	{
		SCOPED_TRACE(manifest.outputs[index].name);
		const auto& port = ports.ports[manifest.inputs.size() + index];
		EXPECT_EQ(port.name, manifest.outputs[index].name);
		EXPECT_EQ(port.direction, neurus::PortDirection::Output);
		EXPECT_EQ(port.type, "image2D");
		EXPECT_EQ(port.binding, 0u);
		EXPECT_EQ(port.location, 0u);
		EXPECT_FALSE(port.optional);
		ASSERT_TRUE(port.tag.has_value());
		EXPECT_EQ(port.tag->format, kFormatExpectations[index].format);
		EXPECT_EQ(port.tag->usage, kFormatExpectations[index].defaultUsage);
		EXPECT_EQ(port.tag->extent, neurus::GraphExtent::Render);
		EXPECT_EQ(port.tag->layers, neurus::GraphLayers::Single);
	}
}

TEST(NeuralManifest, RejectsMalformedDocumentsAndInvalidPortDefinitions)
{
	EXPECT_THROW(neurus::ParseNeuralManifest(""), std::invalid_argument);
	EXPECT_THROW(neurus::ParseNeuralManifest("{"), std::invalid_argument);
	EXPECT_THROW(neurus::ParseNeuralManifest("[]"), std::invalid_argument);
	EXPECT_THROW(neurus::ParseNeuralManifest(R"({"inputs": []})"), std::invalid_argument);

	{
		Json document = BaseManifest();
		document["inputs"][3]["name"] = "albedo";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][1]["name"] = "albedo";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][1]["name"] = "colorOut";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"] = Json::array();
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document.erase("outputs");
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["kind"] = "buffer";
		document["outputs"][0]["type"] = "StorageBuffer";
		document["outputs"][0]["dtype"] = "float32";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["kind"] = "camera";
		document["outputs"][0]["type"] = "CameraUBO";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["kind"] = "unknown";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"][2] = 3;
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][0]["shape"][2] = 1;
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"] = Json::array({"H", "W"});
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"][2] = "C";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"][0] = -1;
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"][0] = 1.5;
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"][0] = true;
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["shape"][0] = "bad-symbol";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["format"] = "rgba32f";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["usage"] = "logical";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["usage"] = "unknown";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][6]["usage"] = "storage_sampled";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["usage"] = "depth_sampled";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["storage_dtype"] = "float32";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["model_dtype"] = "float";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["model_dtype"] = "qint8";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["model_dtype"] = "uint32";
		EXPECT_NO_THROW(neurus::ParseNeuralManifest(document.dump()));
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["model_dtype"] = "complex64";
		EXPECT_NO_THROW(neurus::ParseNeuralManifest(document.dump()));
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["dtype"] = "not_a_dtype";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["dtype"] = "int8";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["dtype"] = "uint16";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["dtype"] = "complex64";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["dtype"] = "uint32";
		EXPECT_NO_THROW(neurus::ParseNeuralManifest(document.dump()));
	}
	{
		Json document = BaseManifest();
		document["inputs"][3].erase("dtype");
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][2]["type"] = "sampler2D";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["type"] = "sampler2D";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][1]["type"] = "StorageBuffer";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["type"] = "CameraUBO";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["name"] = "";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["name"] = "bad-name";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["name"] = "1bad";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["name"] = "class";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][0]["name"] = "outputs";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["name"] = "output_storage_dtypes";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0]["name"] = "outputs";
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["outputs"][0].erase("model_dtype");
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][0].erase("shape");
		ExpectInvalid(document);
	}
	{
		Json document = BaseManifest();
		document["inputs"][3]["shape"] = Json::array();
		for (int index = 0; index < 33; ++index)
			document["inputs"][3]["shape"].push_back(index);
		ExpectInvalid(document);
	}
}
