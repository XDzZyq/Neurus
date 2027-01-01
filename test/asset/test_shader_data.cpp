/**
 * @file test_shader_data.cpp
 * @brief Persistence tests for the CPU-side shader data.
 *
 * Covers the ShaderStruct/ShaderUnit cereal round-trip, RenderShader edited
 * content and source-backed stage reload, ComputeShader content/defaults, and the
 * pooled shader name re-seed performed by ResourceComponent::Load.
 */

#include <gtest/gtest.h>

#include <cereal/archives/json.hpp>

#include <nlohmann/json.hpp>
#include <glslang/SPIRV/spirv.hpp11>

#include <algorithm>
#include <array>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <string>

#include "shader/BuiltInRenderData.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/Project.hpp"
#include "asset/data/MeshData.hpp"
#include "shader/registrations/ShaderRegistration.hpp"
#include "asset/data/NeuralManifest.hpp"
#include "asset/data/ShaderData.hpp"
#include "asset/data/shader/ShaderStruct.hpp"
#include "asset/data/shader/ShaderInterface.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/ResourceInputArchive.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/ResourceType.hpp"
#include "asset/AssetStore.hpp"
#include "scene/Mesh.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/NeuralShader.hpp"
#include "shader/ShaderLibrary.hpp"
#include "shader/ShaderParser.hpp"
#include "shader/ShaderGraphTranslator.hpp"
#include "shader/RenderShader.hpp"

namespace
{

constexpr char kMinimalVertex[] =
	"#version 450\nvoid main() { gl_Position = vec4(0.0); }\n";
constexpr char kMinimalFragment[] =
	"#version 450\nlayout(location=0) out vec4 o;\nvoid main() { o = vec4(1.0); }\n";

struct PackageShaderDirectory
{
	std::filesystem::path root;
	PackageShaderDirectory()
	{
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		root = std::filesystem::temp_directory_path() / ("neurus-shader-package-" + std::to_string(stamp));
		std::filesystem::create_directories(root / "res/shaders/compute");
	}
	~PackageShaderDirectory()
	{
		std::error_code error;
		std::filesystem::remove_all(root, error);
	}
	void Write(const std::filesystem::path& relative, const std::string& code) const
	{
		std::ofstream file(root / relative);
		file << code;
	}
};

std::string SerializedComputeSource(const std::string& path)
{
	neurus::ComputeShader source("PackageCompute", path);
	const auto* type = neurus::ResourceTypeRegistration::Find("neurus::ComputeShader");
	if (!type) throw std::runtime_error("ComputeShader resource type is not registered");
	std::ostringstream text;
	{
		cereal::JSONOutputArchive archive(text);
		type->WriteBody(archive, source);
	}
	return text.str();
}

neurus::NeuralManifest MinimalNeuralManifest()
{
	return neurus::ParseNeuralManifest(R"({
		"inputs": [
			{"kind": "image", "name": "image", "type": "sampler2D", "model_dtype": "float32",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		],
		"outputs": [
			{"kind": "image", "name": "outputImage", "type": "image2D", "model_dtype": "float32",
			 "storage_dtype": "float16", "shape": ["H", "W", 4], "format": "rgba16f",
			 "usage": "storage_sampled"}
		]
	})");
}

} // anonymous namespace

TEST(ShaderDataPersistence, ShaderStructRoundTripsEveryContainer)
{
	neurus::ShaderStruct src;
	src.SetAB(0, neurus::ParaType::VEC3, "a_position");
	src.SetUB("Ubo", "ubo", {{neurus::ParaType::FLOAT, "u_time", ""}}, 3);
	src.SetSB(1, "Sbo", {{neurus::ParaType::FLOAT, "g_value", ""}});
	src.DefStruct("Light", {{neurus::ParaType::VEC3, "color", ""}});
	src.SetUni(neurus::ParaType::FLOAT, 1, "u_roughness", 4);
	src.SetInp(neurus::ParaType::VEC2, 1, "v_uv");
	src.SetOut(neurus::ParaType::VEC4, 1, "o_color");
	src.SetConst(neurus::ParaType::FLOAT, "PI", "3.14");
	src.SetGlob(neurus::ParaType::FLOAT, 0.5f, "g_gain");
	src.SetVar("float", "local", 1);
	src.DefFunc(neurus::ParaType::FLOAT, "helper", "return 1.0;", {});
	src.Main = "o_color = vec4(1.0);";
	src.SetPushConstant("pc_x", 0, 4, "float");
	src.SetLocalSize(8, 4, 1);
	src.AddExtension("GL_EXT_debug_printf");
	src.AddDefine("#define N 4");
	src.SetVersion(450);

	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("ir", src));
	}
	neurus::ShaderStruct dst;
	{
		cereal::JSONInputArchive in(ss);
		in(cereal::make_nvp("ir", dst));
	}

	EXPECT_EQ(dst.AB_list.size(), 1u);
	EXPECT_EQ(dst.ubuffer_list.at(0).binding, 3);
	EXPECT_EQ(dst.uniform_list.at(0).name, "u_roughness");
	EXPECT_EQ(dst.func_list.at(0).name, "helper");
	EXPECT_EQ(dst.Main, "o_color = vec4(1.0);");
	EXPECT_EQ(dst.push_constants.at(0).offset, 0u);
	EXPECT_EQ(dst.local_size_x, 8u);
	EXPECT_EQ(dst.version, 450);
}

TEST(ShaderDataPersistence, ShaderUnitDoesNotPersistSpvOrVersion)
{
	neurus::ShaderUnit unit;
	unit.path = "res/x.frag.glsl";
	unit.code = "#version 450\nvoid main() {}\n";
	unit.m_compiledCode = "print('published')\n";
	unit.spv = {0x07230203u};
	unit.BumpVersion();

	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("unit", unit));
	}
	neurus::ShaderUnit dst;
	{
		cereal::JSONInputArchive in(ss);
		in(cereal::make_nvp("unit", dst));
	}

	EXPECT_EQ(dst.path, unit.path);
	EXPECT_EQ(dst.code, unit.code);
	EXPECT_EQ(dst.m_compiledCode, unit.m_compiledCode);
	EXPECT_TRUE(dst.spv.empty());
	EXPECT_EQ(dst.GetVersion(), 0);
}

TEST(ShaderDataPersistence, AbsentPublishedSourceLoadsEmpty)
{
	neurus::ShaderUnit source;
	source.code = "#version 450\nvoid main() {}\n";
	std::stringstream saved;
	{
		cereal::JSONOutputArchive out(saved);
		out(cereal::make_nvp("unit", source));
	}
	auto document = nlohmann::ordered_json::parse(saved.str());
	ASSERT_TRUE(document["unit"].contains("m_compiledCode"));
	document["unit"].erase("m_compiledCode");
	std::stringstream legacy(document.dump());
	neurus::ShaderUnit dst;
	{
		cereal::JSONInputArchive in(legacy);
		in(cereal::make_nvp("unit", dst));
	}
	EXPECT_TRUE(dst.m_compiledCode.empty());
}

TEST(ShaderDataPersistence, NeuralShaderRoundTripsSourceAndPublication)
{
	neurus::NeuralShader source("Neural", "print('draft')\n");
	const auto manifest = MinimalNeuralManifest();
	EXPECT_FALSE(source.IsValid());
	EXPECT_TRUE(source.IsCompileDirty());
	EXPECT_EQ(source.GetRevision(), 0);
	source.SetCompiledProgram("print('draft')\n", manifest);
	EXPECT_TRUE(source.IsValid());
	EXPECT_FALSE(source.IsCompileDirty());
	EXPECT_EQ(source.GetCompiledCode(), "print('draft')\n");
	EXPECT_EQ(source.GetRevision(), 1);
	source.SetCode("print('edited')\n");
	EXPECT_TRUE(source.IsCompileDirty());
	EXPECT_EQ(source.GetCompiledCode(), "print('draft')\n");
	EXPECT_EQ(source.GetRevision(), 2);

	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("shader", source));
	}
	neurus::NeuralShader restored;
	{
		cereal::JSONInputArchive in(ss);
		in(cereal::make_nvp("shader", restored));
	}
	EXPECT_EQ(restored.GetCode(), "print('edited')\n");
	EXPECT_EQ(restored.GetCompiledCode(), "print('draft')\n");
	EXPECT_TRUE(restored.IsValid());
	EXPECT_TRUE(restored.IsCompileDirty());
	EXPECT_EQ(restored.GetRevision(), 1);
	const auto* unit = restored.FindStage(neurus::ShaderType::NEURAL);
	ASSERT_NE(unit, nullptr);
	EXPECT_EQ(unit->code, "print('edited')\n");
	EXPECT_EQ(unit->m_compiledCode, "print('draft')\n");
}

TEST(ShaderDataPersistence, NeuralShaderRecordRoundTripsThroughRegistration)
{
	neurus::NeuralShader source("Neural", "print('draft')\n");
	source.SetCompiledProgram("print('draft')\n", MinimalNeuralManifest());
	source.SetCode("print('edited')\n");
	const auto* type = neurus::ResourceTypeRegistration::Find("neurus::NeuralShader");
	ASSERT_NE(type, nullptr);
	std::ostringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		type->WriteBody(archive, source);
	}
	const auto document = nlohmann::ordered_json::parse(saved.str());
	ASSERT_TRUE(document["data"].contains("stages"));
	EXPECT_FALSE(document["data"].contains("m_code"));
	EXPECT_TRUE(type->ValidPayload(document["data"]));
	auto withoutStages = document["data"];
	withoutStages.erase("stages");
	EXPECT_FALSE(type->ValidPayload(withoutStages));

	auto resource = type->Create();
	std::istringstream input(saved.str());
	{
		cereal::JSONInputArchive archive(input);
		ASSERT_NO_THROW(type->ReadBody(archive, *resource));
	}
	auto* restored = dynamic_cast<neurus::NeuralShader*>(resource.get());
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(restored->GetCode(), "print('edited')\n");
	EXPECT_EQ(restored->GetCompiledCode(), "print('draft')\n");
	EXPECT_TRUE(restored->IsValid());
	EXPECT_TRUE(restored->IsCompileDirty());
	EXPECT_TRUE(type->Usable(*restored));
}

TEST(ShaderDataPersistence, NeuralShaderSetCompiledProgramBumpsVersionsAndCarriesManifest)
{
	neurus::NeuralShader shader("Neural", "print('draft')\n");
	const auto manifest = MinimalNeuralManifest();
	EXPECT_FALSE(shader.HasCompiledProgram());
	EXPECT_TRUE(shader.GetManifest().inputs.empty());
	EXPECT_TRUE(shader.GetManifest().outputs.empty());

	const int version = shader.GetVersion();
	const int revision = shader.GetRevision();
	shader.SetCompiledProgram("print('compiled')\n", manifest);
	EXPECT_TRUE(shader.HasCompiledProgram());
	EXPECT_EQ(shader.GetCode(), "print('draft')\n");
	EXPECT_EQ(shader.GetCompiledCode(), "print('compiled')\n");
	EXPECT_EQ(shader.GetManifest(), manifest);
	EXPECT_EQ(shader.GetVersion(), version + 1);
	EXPECT_EQ(shader.GetRevision(), revision + 1);
	EXPECT_TRUE(shader.IsCompileDirty());

	// Re-publishing the identical program does not bump either version.
	shader.SetCompiledProgram("print('compiled')\n", manifest);
	EXPECT_EQ(shader.GetVersion(), version + 1);
	EXPECT_EQ(shader.GetRevision(), revision + 1);

	// The manifest participates in versioning: changing only the manifest bumps both.
	auto renamed = manifest;
	renamed.outputs[0].name = "renamedOut";
	shader.SetCompiledProgram("print('compiled')\n", renamed);
	EXPECT_EQ(shader.GetVersion(), version + 2);
	EXPECT_EQ(shader.GetRevision(), revision + 2);
	EXPECT_EQ(shader.GetManifest(), renamed);
}

TEST(ShaderDataPersistence, NeuralShaderCompiledProgramManifestRoundTripsThroughCereal)
{
	neurus::NeuralShader source("Neural", "print('draft')\n");
	const auto manifest = MinimalNeuralManifest();
	source.SetCompiledProgram("print('compiled')\n", manifest);

	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("shader", source));
	}
	neurus::NeuralShader restored;
	{
		cereal::JSONInputArchive in(ss);
		in(cereal::make_nvp("shader", restored));
	}
	EXPECT_TRUE(restored.HasCompiledProgram());
	EXPECT_EQ(restored.GetManifest(), manifest);
	EXPECT_EQ(restored.GetCode(), "print('draft')\n");
	EXPECT_EQ(restored.GetCompiledCode(), "print('compiled')\n");
	EXPECT_EQ(restored.GetRevision(), 1);
}

TEST(ShaderDataPersistence, NeuralShaderRecordAcceptsAndRestoresCompiledManifest)
{
	neurus::NeuralShader source("Neural", "print('draft')\n");
	const auto manifest = MinimalNeuralManifest();
	source.SetCompiledProgram("print('compiled')\n", manifest);
	const auto* type = neurus::ResourceTypeRegistration::Find("neurus::NeuralShader");
	ASSERT_NE(type, nullptr);

	std::ostringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		type->WriteBody(archive, source);
	}
	auto document = nlohmann::ordered_json::parse(saved.str());
	ASSERT_TRUE(document["data"].contains("stages"));
	EXPECT_TRUE(type->ValidPayload(document["data"]));
	bool foundManifest = false;
	for (const auto& stage : document["data"]["stages"])
	{
		if (stage.at("key").get<int>() != static_cast<int>(neurus::ShaderType::NEURAL))
			continue;
		const auto& record = stage.at("value");
		ASSERT_TRUE(record.contains("neuralManifest"));
		ASSERT_TRUE(record.at("neuralManifest").is_object());
		EXPECT_FALSE(record.at("neuralManifest").at("nullopt").get<bool>());
		EXPECT_TRUE(record.at("neuralManifest").at("data").is_object());
		foundManifest = true;
	}
	EXPECT_TRUE(foundManifest);

	auto resource = type->Create();
	std::istringstream input(saved.str());
	{
		cereal::JSONInputArchive archive(input);
		ASSERT_NO_THROW(type->ReadBody(archive, *resource));
	}
	auto* restored = dynamic_cast<neurus::NeuralShader*>(resource.get());
	ASSERT_NE(restored, nullptr);
	EXPECT_TRUE(restored->HasCompiledProgram());
	EXPECT_EQ(restored->GetManifest(), manifest);
	EXPECT_EQ(restored->GetCompiledCode(), "print('compiled')\n");
	EXPECT_TRUE(type->Usable(*restored));

	auto malformed = document;
	for (auto& stage : malformed["data"]["stages"])
		if (stage.at("key").get<int>() == static_cast<int>(neurus::ShaderType::NEURAL))
			stage["value"]["neuralManifest"] = "not a manifest";
	EXPECT_FALSE(type->ValidPayload(malformed["data"]));

	auto missingOutputs = document;
	for (auto& stage : missingOutputs["data"]["stages"])
		if (stage.at("key").get<int>() == static_cast<int>(neurus::ShaderType::NEURAL))
			stage["value"]["neuralManifest"]["data"]["outputs"] = nlohmann::ordered_json::array();
	EXPECT_FALSE(type->ValidPayload(missingOutputs["data"]));
}

TEST(ShaderDataPersistence, RenderShaderKeepsEditedContent)
{
	neurus::RenderShader src("Edited", "v.vert.glsl", "f.frag.glsl");
	src.GetStage(neurus::ShaderType::VERTEX).code = kMinimalVertex;
	src.GetStage(neurus::ShaderType::FRAGMENT).code = kMinimalFragment;
	src.GetStage(neurus::ShaderType::FRAGMENT).parsed.SetUni(
		neurus::ParaType::FLOAT, 1, "u_time", 2);

	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("shader", src));
	}
	neurus::RenderShader dst("", "", "");
	{
		cereal::JSONInputArchive in(ss);
		in(cereal::make_nvp("shader", dst));
	}

	EXPECT_EQ(dst.GetStage(neurus::ShaderType::VERTEX).code, kMinimalVertex);
	EXPECT_EQ(dst.GetStage(neurus::ShaderType::FRAGMENT).code, kMinimalFragment);
	ASSERT_EQ(dst.GetStage(neurus::ShaderType::FRAGMENT).parsed.uniform_list.size(), 1u);
	EXPECT_EQ(dst.GetStage(neurus::ShaderType::FRAGMENT).parsed.uniform_list[0].name, "u_time");
	EXPECT_FALSE(dst.GetStage(neurus::ShaderType::VERTEX).spv.empty());
}

TEST(ShaderDataPersistence, EmptyRenderStageCodeReloadsFromDisk)
{
	neurus::RenderShader src("Legacy", "res/shaders/render/gbuffer.vert.glsl",
	                         "res/shaders/render/gbuffer.frag.glsl");
	// No ParseAndGenerate: code is empty, so load must reload from the paths.
	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		out(cereal::make_nvp("shader", src));
	}
	neurus::RenderShader dst("", "", "");
	{
		cereal::JSONInputArchive in(ss);
		in(cereal::make_nvp("shader", dst));
	}
	EXPECT_FALSE(dst.GetStage(neurus::ShaderType::VERTEX).code.empty());
	EXPECT_FALSE(dst.GetStage(neurus::ShaderType::VERTEX).spv.empty());
}

TEST(ShaderDataPersistence, PackageComputeSourceEmbedsIncludesAndSurvivesPackageRemoval)
{
	PackageShaderDirectory package;
	const std::string relative = "res/shaders/compute/dummy.comp.glsl";
	package.Write("res/shaders/compute/common.glsl", "// PACKAGE_INCLUDE_TOKEN\n");
	package.Write(relative,
		"#version 450\n#include \"common.glsl\"\n"
		"layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;\nvoid main() {}\n");
	const auto* type = neurus::ResourceTypeRegistration::Find("neurus::ComputeShader");
	ASSERT_NE(type, nullptr);
	neurus::ResourceManager pool;
	auto resource = type->Create();
	std::istringstream input(SerializedComputeSource(relative));
	{
		neurus::ResourceInputArchive archive(input, pool, neurus::AssetStore::Open(package.root));
		ASSERT_NO_THROW(type->ReadBody(archive, *resource));
	}
	auto* shader = dynamic_cast<neurus::ComputeShader*>(resource.get());
	ASSERT_NE(shader, nullptr);
	const auto& unit = shader->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_NE(unit.code.find("PACKAGE_INCLUDE_TOKEN"), std::string::npos);
	EXPECT_EQ(unit.code.find("#include"), std::string::npos);
	EXPECT_EQ(unit.path.Path(), relative);
	EXPECT_TRUE(std::filesystem::equivalent(unit.path.Resolve(), package.root / relative));
	EXPECT_TRUE(shader->IsValid());
	PackageShaderDirectory project;
	project.Write("res/shaders/compute/common.glsl", "// PROJECT_INCLUDE_TOKEN\n");
	project.Write(relative,
		"#version 450\n#include \"common.glsl\"\n"
		"layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;\nvoid main() {}\n");
	auto projectResource = type->Create();
	std::istringstream projectInput(SerializedComputeSource(relative));
	{
		neurus::ResourceInputArchive archive(projectInput, pool,
			neurus::AssetStore::Open(project.root, neurus::AssetAccess::Project));
		ASSERT_NO_THROW(type->ReadBody(archive, *projectResource));
	}
	auto* projectShader = dynamic_cast<neurus::ComputeShader*>(projectResource.get());
	ASSERT_NE(projectShader, nullptr);
	const auto& projectUnit = projectShader->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_NE(projectUnit.code.find("PROJECT_INCLUDE_TOKEN"), std::string::npos);
	EXPECT_EQ(projectUnit.code.find("PACKAGE_INCLUDE_TOKEN"), std::string::npos);
	EXPECT_TRUE(std::filesystem::equivalent(projectUnit.path.Resolve(), project.root / relative));
	const int sourceUid = pool.Register(resource);
	neurus::ResourceManager destination;
	const auto imported = neurus::ImportResources(destination, pool, sourceUid);
	const auto importedShader = destination.Get<neurus::ComputeShader>(imported.rootUid);
	ASSERT_NE(importedShader, nullptr);
	const auto& importedUnit = importedShader->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_TRUE(importedUnit.path.IsBound());
	EXPECT_NE(importedUnit.path.Path(), relative);
	EXPECT_NE(importedUnit.path.Resolve(), unit.path.Resolve());
	EXPECT_TRUE(std::filesystem::exists(importedUnit.path.Resolve()));
	EXPECT_TRUE(std::filesystem::exists(importedUnit.path.Relative("common.glsl").Resolve()));
	EXPECT_EQ(importedUnit.code, unit.code);
	PackageShaderDirectory firstSave;
	PackageShaderDirectory relocated;
	const auto firstDocument = firstSave.root / "first.neurus.json";
	const auto relocatedDocument = relocated.root / "relocated.neurus.json";
	neurus::project::Project firstProject;
	firstProject.Register<neurus::project::ResourceComponent>(destination);
	firstProject.Save(firstDocument.string());
	neurus::ResourceManager deferred;
	neurus::project::Project opened;
	opened.Register<neurus::project::ResourceComponent>(deferred);
	opened.Load(firstDocument.string());
	EXPECT_FALSE(deferred.GetLive(imported.rootUid));
	neurus::project::Project saveAs;
	saveAs.Register<neurus::project::ResourceComponent>(deferred);
	saveAs.Save(relocatedDocument.string());
	EXPECT_FALSE(deferred.GetLive(imported.rootUid));

	std::ostringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		type->WriteBody(archive, *shader);
	}
	const auto document = nlohmann::ordered_json::parse(saved.str());
	EXPECT_FALSE(document["data"]["m_compPath"].get<std::string>().empty());
	std::filesystem::remove_all(package.root);
	std::filesystem::remove_all(firstSave.root);
	neurus::ResourceManager moved;
	neurus::project::Project reopenedProject;
	reopenedProject.Register<neurus::project::ResourceComponent>(moved);
	reopenedProject.Load(relocatedDocument.string());
	EXPECT_FALSE(moved.GetLive(imported.rootUid));
	const auto movedShader = moved.Get<neurus::ComputeShader>(imported.rootUid);
	ASSERT_NE(movedShader, nullptr);
	const auto& movedUnit = movedShader->GetStage(neurus::ShaderType::COMPUTE);
	EXPECT_TRUE(movedUnit.path.IsBound());
	EXPECT_TRUE(std::filesystem::exists(movedUnit.path.Resolve()));
	EXPECT_TRUE(std::filesystem::exists(movedUnit.path.Relative("common.glsl").Resolve()));
	movedShader->ReloadContent();
	EXPECT_NE(movedShader->GetStage(neurus::ShaderType::COMPUTE).code.find("PACKAGE_INCLUDE_TOKEN"),
	          std::string::npos);
	auto reopened = type->Create();
	std::istringstream persisted(saved.str());
	{
		cereal::JSONInputArchive archive(persisted);
		ASSERT_NO_THROW(type->ReadBody(archive, *reopened));
	}
	auto* restored = dynamic_cast<neurus::ComputeShader*>(reopened.get());
	ASSERT_NE(restored, nullptr);
	EXPECT_EQ(restored->GetStage(neurus::ShaderType::COMPUTE).code, unit.code);
	EXPECT_TRUE(restored->IsValid());
}

TEST(ShaderDataPersistence, PackageComputeSourceRejectsRootAndNestedIncludeEscapes)
{
	PackageShaderDirectory package;
	const auto* type = neurus::ResourceTypeRegistration::Find("neurus::ComputeShader");
	ASSERT_NE(type, nullptr);
	neurus::ResourceManager pool;
	const auto load = [&](const std::string& path) {
		auto resource = type->Create();
		std::istringstream input(SerializedComputeSource(path));
		neurus::ResourceInputArchive archive(input, pool, neurus::AssetStore::Open(package.root));
		type->ReadBody(archive, *resource);
	};
	EXPECT_THROW(load("../outside.comp.glsl"), std::invalid_argument);
	package.Write("res/shaders/compute/dummy.comp.glsl",
		"#version 450\n#include \"nested.glsl\"\n"
		"layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;\nvoid main() {}\n");
	package.Write("res/shaders/compute/nested.glsl", "#include \"../../../../escape.glsl\"\n");
	EXPECT_THROW(load("res/shaders/compute/dummy.comp.glsl"), std::invalid_argument);
}

TEST(ShaderDataPersistence, MissingStageMapIsRejected)
{
	neurus::RenderShader src("Legacy", "res/shaders/render/gbuffer.vert.glsl",
	                         "res/shaders/render/gbuffer.frag.glsl");

	std::stringstream saved;
	{
		cereal::JSONOutputArchive out(saved);
		out(cereal::make_nvp("shader", src));
	}

	auto doc = nlohmann::ordered_json::parse(saved.str());
	ASSERT_TRUE(doc["shader"].contains("stages"));
	doc["shader"].erase("stages");

	std::stringstream legacy(doc.dump());
	neurus::RenderShader dst("", "", "");
	cereal::JSONInputArchive in(legacy);
	EXPECT_THROW(in(cereal::make_nvp("shader", dst)), cereal::Exception);
}

TEST(ShaderDataPersistence, ResourceComponentPreservesRenderAndComputeShadersByName)
{

	neurus::ResourceManager resources;
	auto compute = resources.Load<neurus::ComputeShader>(
		"Comp", "res/shaders/compute/dummy.comp.glsl");
	ASSERT_TRUE(compute->ParseAndGenerate());
	EXPECT_TRUE(compute->GetStage(neurus::ShaderType::COMPUTE).parsed.ast.tree.empty());
	EXPECT_FALSE(compute->GetStage(neurus::ShaderType::COMPUTE).graph);
	resources.SetName(compute->GetObjectID(), "Comp");
	compute->SetName("Comp");

	compute->SetDefault("radius", 0.5f);
	auto shader = resources.Load<neurus::RenderShader>(
		"MyFrag", "res/shaders/render/gbuffer.vert.glsl", "res/shaders/render/gbuffer.frag.glsl");
	resources.SetName(shader->GetObjectID(), "MyFrag");
	shader->SetName("MyFrag");

	std::stringstream ss;
	{
		cereal::JSONOutputArchive out(ss);
		neurus::project::ResourceComponent save(resources);
		save.Save(out);
	}
	// Both shader types persist their name and concrete shader fields.
	const auto saved = nlohmann::ordered_json::parse(ss.str());
	for (const auto& entry : saved.at("m_resources").at("resources_"))
	{
		const auto& data = entry.at("data");
		if (entry.at("key") == compute->GetObjectID())
		{
			EXPECT_EQ(data.at("value0").at("m_name"), "Comp");
			EXPECT_EQ(data.at("m_compPath"), "res/shaders/compute/dummy.comp.glsl");
			EXPECT_EQ(data.at("m_defaults").at(0).at("name"), "radius");
		}
		if (entry.at("key") == shader->GetObjectID())
		{
			EXPECT_EQ(data.at("value0").at("m_name"), "MyFrag");
			EXPECT_EQ(data.at("m_vertPath"), "res/shaders/render/gbuffer.vert.glsl");
			EXPECT_EQ(data.at("m_fragPath"), "res/shaders/render/gbuffer.frag.glsl");
		}
	}
	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored).LoadJson(ss.str());

	auto loaded = restored.GetByName<neurus::ComputeShader>("Comp");
	ASSERT_TRUE(loaded);
	EXPECT_EQ(loaded->GetType(), neurus::ShaderType::COMPUTE);
	EXPECT_FALSE(loaded->GetStage(neurus::ShaderType::COMPUTE).code.empty());
	EXPECT_FALSE(loaded->GetStage(neurus::ShaderType::COMPUTE).spv.empty());
	ASSERT_EQ(loaded->GetDefaults().size(), 1u);
	EXPECT_EQ(loaded->GetDefaults()[0].name, "radius");
	EXPECT_TRUE(restored.GetByName<neurus::RenderShader>("MyFrag"));
}

TEST(ShaderDataPersistence, FindStageReturnsNullptrWhenStageIsAbsent)
{
	neurus::RenderShader source("Source", "res/shaders/render/gbuffer.vert.glsl",
	                            "res/shaders/render/gbuffer.frag.glsl");
	source.GetStage(neurus::ShaderType::VERTEX).code = "VERT";
	source.GetStage(neurus::ShaderType::FRAGMENT).code = "FRAG";

	const neurus::ShaderUnit* frag = source.FindStage(neurus::ShaderType::FRAGMENT);
	ASSERT_NE(frag, nullptr);
	EXPECT_EQ(frag->code, "FRAG");

	// A compute bundle has no vertex stage: FindStage never default-inserts.
	EXPECT_EQ(source.FindStage(neurus::ShaderType::COMPUTE), nullptr);
}

TEST(ShaderDataPersistence, CompiledReadinessRequiresEveryRenderStage)
{
	neurus::RenderShader shader("Stages");
	EXPECT_FALSE(shader.IsValid());
	shader.GetVertex().code = kMinimalVertex;
	shader.GetFragment().code = kMinimalFragment;
	ASSERT_TRUE(shader.CompileToSpv());
	EXPECT_TRUE(shader.IsValid());
	shader.GetFragment().spv.clear();
	EXPECT_FALSE(shader.IsValid());
}

TEST(ShaderDataPersistence, FailedShaderLoadClearsMeshReferenceAndIsOmittedOnSave)
{

	neurus::ResourceManager resources;
	auto broken = resources.Load<neurus::RenderShader>("Broken");
	broken->GetVertex().code = kMinimalVertex;
	broken->GetFragment().code = "this is not valid GLSL";
	auto mesh = resources.Load<neurus::Mesh>();
	mesh->SetObjShader(broken);
	auto good = resources.Load<neurus::ComputeShader>(
		"Good", "res/shaders/compute/dummy.comp.glsl");
	const int meshId = mesh->GetObjectID();
	const int brokenId = broken->GetObjectID();
	const int goodId = good->GetObjectID();
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ResourceComponent save(resources);
		save.Save(archive);
	}

	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored).LoadJson(serialized.str());
	EXPECT_FALSE(restored.Get(brokenId));
	EXPECT_FALSE(restored.Contains(brokenId));
	const auto restoredMesh = restored.Get<neurus::Mesh>(meshId);
	ASSERT_NE(restoredMesh, nullptr);
	EXPECT_FALSE(restoredMesh->o_shader);
	EXPECT_EQ(restoredMesh->o_shader.id(), 0);
	const auto restoredGood = restored.Get<neurus::ShaderData>(goodId);
	ASSERT_NE(restoredGood, nullptr);
	EXPECT_TRUE(restoredGood->IsValid());

	std::stringstream savedAgain;
	{
		cereal::JSONOutputArchive archive(savedAgain);
		neurus::project::ResourceComponent save(restored);
		save.Save(archive);
	}
	EXPECT_EQ(savedAgain.str().find("Broken"), std::string::npos);
	EXPECT_EQ(savedAgain.str().find("o_shaderId"), std::string::npos);
	EXPECT_NE(savedAgain.str().find("Good"), std::string::npos);
}

TEST(ShaderDataPersistence, IncompleteGraphResourcesSurviveReloadWithoutCompilingStalePreview)
{
	using namespace neurus;
	ResourceManager resources;
	auto render = resources.Load<RenderShader>("GraphDraft", "missing.vert.glsl", "missing.frag.glsl");
	render->GetVertex().code = kMinimalVertex;
	render->GetFragment().code = kMinimalFragment;
	auto compute = resources.Load<ComputeShader>("ComputeGraphDraft", "missing.comp.glsl");
	compute->GetStage(ShaderType::COMPUTE).code = "#version 450\nlayout(local_size_x=1) in; void main(){}";
	const auto makeDraft = [](ShaderUnit& unit, ShaderType stage) {
		unit.parsed = ShaderParser::ParseShaderCode(unit.code, stage);
		ShaderLibrary::RefreshGraph(unit, stage);
		if (!unit.graph || unit.graph->functions.empty()) throw std::runtime_error("Graph import failed");
		auto graph = unit.graph->Clone();
		ShaderGraphTranslator::AddNode(*graph, ShaderNodeKind::Math, graph->functions.front().id, "+", "float");
		unit.graph = std::move(graph);
		unit.graphAuthored = true;
		unit.graphError = "Unconnected graph draft";
	};
	makeDraft(render->GetVertex(), ShaderType::VERTEX);
	makeDraft(compute->GetStage(ShaderType::COMPUTE), ShaderType::COMPUTE);
	const auto renderGraph = render->GetVertex().graph->Serialize();
	const auto computeGraph = compute->GetStage(ShaderType::COMPUTE).graph->Serialize();
	auto mesh = resources.Load<Mesh>();
	mesh->SetObjShader(render);
	const auto renderId = render->GetObjectID(), computeId = compute->GetObjectID(), meshId = mesh->GetObjectID();
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		project::ResourceComponent(resources).Save(archive);
	}
	ResourceManager restored;
	project::ResourceComponent(restored).LoadJson(serialized.str());
	const auto restoredRender = restored.Get<RenderShader>(renderId);
	const auto restoredCompute = restored.Get<ComputeShader>(computeId);
	ASSERT_TRUE(restoredRender);
	ASSERT_TRUE(restoredCompute);
	ASSERT_TRUE(restoredRender->GetVertex().graph);
	ASSERT_TRUE(restoredCompute->GetStage(ShaderType::COMPUTE).graph);
	EXPECT_EQ(restoredRender->GetVertex().graph->Serialize(), renderGraph);
	EXPECT_EQ(restoredCompute->GetStage(ShaderType::COMPUTE).graph->Serialize(), computeGraph);
	EXPECT_TRUE(restoredRender->GetVertex().graphAuthored);
	EXPECT_TRUE(restoredCompute->GetStage(ShaderType::COMPUTE).graphAuthored);
	EXPECT_TRUE(restoredRender->GetVertex().spv.empty());
	EXPECT_TRUE(restoredCompute->GetStage(ShaderType::COMPUTE).spv.empty());
	EXPECT_FALSE(restoredRender->GetVertex().compileError.empty());
	EXPECT_FALSE(restoredCompute->GetStage(ShaderType::COMPUTE).compileError.empty());
	EXPECT_EQ(restoredRender->GetVertex().code, kMinimalVertex);
	const auto restoredMesh = restored.Get<Mesh>(meshId);
	ASSERT_TRUE(restoredMesh);
	EXPECT_EQ(restoredMesh->o_shader.id(), renderId);
}

TEST(ShaderDataPersistence, MissingShaderSourceDoesNotCreatePersistedFallback)
{

	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::RenderShader>(
		"Unavailable", "missing-default-fallback.vert.glsl", "missing-default-fallback.frag.glsl");
	auto mesh = resources.Load<neurus::Mesh>();
	mesh->SetObjShader(shader);
	const int shaderId = shader->GetObjectID();
	const int meshId = mesh->GetObjectID();
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ResourceComponent save(resources);
		save.Save(archive);
	}
	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored).LoadJson(serialized.str());
	EXPECT_FALSE(restored.Get(shaderId));
	EXPECT_FALSE(restored.Contains(shaderId));
	const auto restoredMesh = restored.Get<neurus::Mesh>(meshId);
	ASSERT_NE(restoredMesh, nullptr);
	EXPECT_FALSE(restoredMesh->o_shader);
	EXPECT_EQ(restoredMesh->o_shader.id(), 0);
	int shaderCount = 0;
	restored.ForEachUID([&shaderCount](const std::shared_ptr<neurus::UID>& resource)
	{
		if (std::dynamic_pointer_cast<neurus::ShaderData>(resource))
			++shaderCount;
	});
	EXPECT_EQ(shaderCount, 0);
}

TEST(ShaderDataPersistence, SavingLiveCompileFailurePreservesEditableSource)
{

	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::RenderShader>("Editable");
	shader->GetVertex().code = kMinimalVertex;
	shader->GetFragment().code = kMinimalFragment;
	ASSERT_TRUE(shader->CompileToSpv());
	shader->GetFragment().code = "incomplete live edit";
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ResourceComponent save(resources);
		save.Save(archive);
	}
	EXPECT_TRUE(resources.Contains(shader->GetObjectID()));
	EXPECT_NE(serialized.str().find("incomplete live edit"), std::string::npos);
}

TEST(ShaderDataPersistence, NullPoolEntryFailsTheLoad)
{

	neurus::ResourceManager restored;
	const auto kept = restored.Load<neurus::RenderShader>("Kept");
	const int keptId = kept->GetObjectID();
	std::stringstream serialized(
		R"({"m_resources":{"next_uid":9124,"resources_":[{"key":9123,"type":"neurus::RenderShader","data":null}]}})");
	// Validation must fail the load before the pool is cleared.
	EXPECT_THROW(neurus::project::ResourceComponent(restored).LoadJson(serialized.str()),
	             std::runtime_error);
	EXPECT_TRUE(restored.Contains(keptId));
}

TEST(ShaderDataPersistence, ConcurrentCompilationKeepsDiagnosticsWithTheirSource)
{
	constexpr int rounds = 8;
	std::barrier ready(3);
	std::array<std::array<std::string, rounds>, 2> errors;
	std::array<std::array<bool, rounds>, 2> failed{};
	std::array<bool, rounds> valid{};
	const auto compileFailure = [&](int worker)
	{
		for (int round = 0; round < rounds; ++round)
		{
			neurus::ShaderUnit stage;
			stage.code = "#version 450\nvoid main() { unknown_symbol(); }\n";
			const std::string name = "thread-source-" + std::to_string(worker);
			ready.arrive_and_wait();
			const auto spv = neurus::ShaderLibrary::Compile(
				stage, neurus::ShaderType::VERTEX, name, &errors[worker][round]);
			failed[worker][round] = spv.empty();
		}
	};
	std::thread first(compileFailure, 0);
	std::thread second(compileFailure, 1);
	for (int round = 0; round < rounds; ++round)
	{
		neurus::ShaderUnit stage;
		stage.code = kMinimalVertex;
		ready.arrive_and_wait();
		const auto spv = neurus::ShaderLibrary::Compile(
			stage, neurus::ShaderType::VERTEX, "thread-valid-source");
		valid[round] = !spv.empty() && spv.front() == 0x07230203u;
	}
	first.join();
	second.join();

	for (int round = 0; round < rounds; ++round)
	{
		EXPECT_TRUE(valid[round]);
		for (int worker = 0; worker < 2; ++worker)
		{
			EXPECT_TRUE(failed[worker][round]);
			EXPECT_NE(errors[worker][round].find("thread-source-" + std::to_string(worker)),
			          std::string::npos) << errors[worker][round];
		}
	}
}

TEST(ShaderDataPersistence, MalformedShaderEntryFailsTheProjectOpen)
{

	neurus::ResourceManager resources;
	auto geometry = resources.Load<neurus::MeshData>("res/obj/plane.obj");
	ASSERT_NE(geometry->GetObjectID(), 0);
	ASSERT_GT(geometry->GetVertexCount(), 0u);
	auto first = resources.Load<neurus::RenderShader>("First");
	auto second = resources.Load<neurus::RenderShader>("Second");
	for (const auto& shader : {first, second})
	{
		shader->GetVertex().code = kMinimalVertex;
		shader->GetFragment().code = kMinimalFragment;
	}
	auto mesh = resources.Load<neurus::Mesh>(geometry);
	auto otherMesh = resources.Load<neurus::Mesh>(geometry);
	mesh->SetObjShader(first);
	otherMesh->SetObjShader(first);

	const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto path = std::filesystem::temp_directory_path()
		/ ("neurus-isolated-resource-" + std::to_string(stamp) + ".json");
	struct Cleanup
	{
		std::filesystem::path path;
		~Cleanup() { std::error_code error; std::filesystem::remove(path, error); }
	} cleanup{path};
	neurus::project::Project source;
	source.Register<neurus::project::ResourceComponent>(resources);
	source.Save(path.string());
	nlohmann::ordered_json document;
	{ std::ifstream file(path); file >> document; }
	auto& entries = document["project"]["m_resources"]["resources_"];
	int brokenId = 0;
	for (auto& entry : entries)
	{
		if (entry.at("type") == "neurus::RenderShader")
		{
			// One unreadable record fails the whole open; nothing is skipped.
			brokenId = entry["key"].get<int>();
			entry["data"] = nlohmann::ordered_json::object();
			break;
		}
	}
	ASSERT_NE(brokenId, 0);
	{ std::ofstream file(path); file << document.dump(); }

	neurus::ResourceManager restored;
	neurus::project::Project loaded;
	loaded.Register<neurus::project::ResourceComponent>(restored);
	EXPECT_THROW(loaded.Load(path.string()), std::runtime_error);
}

TEST(ShaderDataPersistence, ComputeShaderRemainsPooledButCannotBindToAMesh)
{

	neurus::ResourceManager resources;
	auto compute = resources.Load<neurus::ComputeShader>(
		"Standalone", "res/shaders/compute/dummy.comp.glsl");
	auto mesh = resources.Load<neurus::Mesh>();
	mesh->SetObjShader(compute);
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ResourceComponent save(resources);
		save.Save(archive);
	}
	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored).LoadJson(serialized.str());
	ASSERT_NE(restored.Get<neurus::ComputeShader>(compute->GetObjectID()), nullptr);
	EXPECT_TRUE(restored.Get<neurus::ComputeShader>(compute->GetObjectID())->IsValid());
	const auto restoredMesh = restored.Get<neurus::Mesh>(mesh->GetObjectID());
	ASSERT_NE(restoredMesh, nullptr);
	EXPECT_FALSE(restoredMesh->o_shader);
	EXPECT_EQ(restoredMesh->o_shader.id(), 0);
}

TEST(ShaderDataPersistence, WrongShaderPrimitiveTypeFailsTheLoad)
{

	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::RenderShader>("Malformed");
	shader->GetVertex().code = kMinimalVertex;
	shader->GetFragment().code = kMinimalFragment;
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ResourceComponent save(resources);
		save.Save(archive);
	}
	auto document = nlohmann::ordered_json::parse(serialized.str());
	for (auto& entry : document["m_resources"]["resources_"])
	{
		if (entry["key"] == shader->GetObjectID())
			entry["data"]["m_vertPath"] = 42;
	}
	neurus::ResourceManager restored;
	EXPECT_THROW(neurus::project::ResourceComponent(restored).LoadJson(document.dump()),
	             std::runtime_error);
}

TEST(ShaderInterface, ResourceReflectionPreservesGenericBufferAndImageFacts)
{
	neurus::ShaderUnit stage;
	stage.code = R"(#version 450
layout(local_size_x=4, local_size_y=2, local_size_z=1) in;
layout(set=2, binding=7, std140, row_major) uniform ArbitraryParameters
{
	mat2x3 transform;
	layout(offset=64) vec4 weights[2];
} parameters;
layout(set=3, binding=9, rgba32f) uniform writeonly image2D target;
layout(push_constant) uniform PushData { float scale; } pushData;
void main()
{
	imageStore(target, ivec2(gl_GlobalInvocationID.xy),
		vec4(parameters.transform[0], pushData.scale) + parameters.weights[1]);
}
)";
	const auto words = neurus::ShaderLibrary::Compile(stage, neurus::ShaderType::COMPUTE, "generic-resources");
	ASSERT_FALSE(words.empty());
	const auto reflected = neurus::ReflectShaderResources(words, neurus::ShaderType::COMPUTE);
	EXPECT_TRUE(reflected.hasEntryPoint);
	EXPECT_EQ(reflected.workgroupSize, (std::array<uint32_t, 3>{4, 2, 1}));
	ASSERT_EQ(reflected.resources.size(), 3u);
	const auto buffer = std::ranges::find_if(reflected.resources, [](const auto& resource) {
		return resource.storage == spv::StorageClass::Uniform;
	});
	ASSERT_NE(buffer, reflected.resources.end());
	EXPECT_EQ(buffer->descriptorSet, 2u);
	EXPECT_EQ(buffer->binding, 7u);
	ASSERT_EQ(buffer->layout.type, spv::Op::OpTypeStruct);
	ASSERT_EQ(buffer->layout.members.size(), 2u);
	const auto& matrix = buffer->layout.members[0];
	EXPECT_EQ(matrix.type, spv::Op::OpTypeMatrix);
	EXPECT_EQ(matrix.operands, std::vector<uint32_t>{2});
	EXPECT_TRUE(matrix.rowMajor);
	EXPECT_EQ(matrix.matrixStride, 16u);
	const auto& array = buffer->layout.members[1];
	EXPECT_EQ(array.type, spv::Op::OpTypeArray);
	EXPECT_EQ(array.offset, 64u);
	EXPECT_EQ(array.arrayStride, 16u);
	EXPECT_EQ(array.operands, std::vector<uint32_t>{2});
	const auto image = std::ranges::find_if(reflected.resources, [](const auto& resource) {
		return resource.storage == spv::StorageClass::UniformConstant;
	});
	ASSERT_NE(image, reflected.resources.end());
	EXPECT_EQ(image->descriptorSet, 3u);
	EXPECT_EQ(image->binding, 9u);
	EXPECT_TRUE(image->nonReadable);
	EXPECT_FALSE(image->nonWritable);
	ASSERT_EQ(image->layout.type, spv::Op::OpTypeImage);
	ASSERT_GE(image->layout.operands.size(), 6u);
	EXPECT_EQ(image->layout.operands[5], static_cast<uint32_t>(spv::ImageFormat::Rgba32f));
	const auto push = std::ranges::find_if(reflected.resources, [](const auto& resource) {
		return resource.storage == spv::StorageClass::PushConstant;
	});
	ASSERT_NE(push, reflected.resources.end());
	EXPECT_FALSE(push->binding.has_value());
	ASSERT_EQ(push->layout.members.size(), 1u);
	EXPECT_EQ(push->layout.members[0].type, spv::Op::OpTypeFloat);
	EXPECT_FALSE(neurus::ReflectShaderResources(words, neurus::ShaderType::VERTEX).hasEntryPoint);
}

TEST(ShaderInterface, IndependentlyCompiledStagesWithMissingOutputAreRejected)
{
	neurus::RenderShader shader("MissingOutput");
	shader.GetVertex().code = kMinimalVertex;
	shader.GetFragment().code =
		"#version 450\nlayout(location=0) in vec3 color;\n"
		"layout(location=0) out vec4 o;\nvoid main(){o=vec4(color,1);}";
	// Both modules are valid in isolation: only the cross-stage contract fails.
	shader.GetVertex().spv = neurus::ShaderLibrary::Compile(
		shader.GetVertex(), neurus::ShaderType::VERTEX, "MissingOutput.vert");
	shader.GetFragment().spv = neurus::ShaderLibrary::Compile(
		shader.GetFragment(), neurus::ShaderType::FRAGMENT, "MissingOutput.frag");
	ASSERT_FALSE(shader.GetVertex().spv.empty());
	ASSERT_FALSE(shader.GetFragment().spv.empty());
	std::string error;
	EXPECT_FALSE(shader.CompileToSpv(&error));
	EXPECT_NE(error.find("location 0"), std::string::npos);
	EXPECT_EQ(shader.GetErrorMessage(), error);
	EXPECT_TRUE(shader.GetVertex().spv.empty());
	EXPECT_TRUE(shader.GetFragment().spv.empty());
	EXPECT_FALSE(shader.IsValid());
}

TEST(ShaderInterface, ScalarTypeMismatchIsRejected)
{
	neurus::RenderShader shader("TypeMismatch");
	shader.GetVertex().code =
		"#version 450\nlayout(location=2) out vec3 color;\n"
		"void main(){gl_Position=vec4(0);color=vec3(1);}";
	shader.GetFragment().code =
		"#version 450\nlayout(location=2) flat in ivec3 color;\n"
		"layout(location=0) out vec4 o;\nvoid main(){o=vec4(color,1);}";
	std::string error;
	EXPECT_FALSE(shader.CompileToSpv(&error));
	EXPECT_NE(error.find("location 2"), std::string::npos);
	EXPECT_TRUE(shader.GetVertex().spv.empty());
	EXPECT_TRUE(shader.GetFragment().spv.empty());
}

TEST(ShaderInterface, BlocksArraysMatricesAndPackedComponentsMatch)
{
	neurus::RenderShader shader("ComplexInterface");
	shader.GetVertex().code =
		"#version 450\nlayout(location=0) out Data {mat2 m;vec3 colors[2];} data;\n"
		"layout(location=4,component=0) out vec2 first;\n"
		"layout(location=4,component=2) out vec2 second;\n"
		"layout(location=5) out vec3 unused;\n"
		"void main(){gl_Position=vec4(0);data.m=mat2(1);data.colors[0]=vec3(1);"
		"data.colors[1]=vec3(1);first=vec2(1);second=vec2(1);unused=vec3(1);}";
	shader.GetFragment().code =
		"#version 450\nlayout(location=0) in Data {mat2 m;vec3 colors[2];} data;\n"
		"layout(location=4,component=0) in vec2 first;\n"
		"layout(location=4,component=2) in vec2 second;\n"
		"layout(location=0) out vec4 o;\n"
		"void main(){o=vec4(data.colors[0]+data.colors[1],1)+vec4(data.m[0],first.x,second.y)"
		"+gl_FragCoord;}";
	std::string error;
	EXPECT_TRUE(shader.CompileToSpv(&error)) << error;
	EXPECT_TRUE(shader.IsValid());
	EXPECT_TRUE(error.empty());
}

TEST(ShaderDataPersistence, IncompatibleCompiledStagesAreDiscardedOnLoad)
{
	neurus::ResourceManager resources;
	auto shader = resources.Load<neurus::RenderShader>("Incompatible");
	shader->GetVertex().code = kMinimalVertex;
	shader->GetFragment().code =
		"#version 450\nlayout(location=0) in vec3 color;\n"
		"layout(location=0) out vec4 o;\nvoid main(){o=vec4(color,1);}";
	auto mesh = resources.Load<neurus::Mesh>();
	mesh->SetObjShader(shader);
	std::stringstream serialized;
	{
		cereal::JSONOutputArchive archive(serialized);
		neurus::project::ResourceComponent save(resources);
		save.Save(archive);
	}
	neurus::ResourceManager restored;
	neurus::project::ResourceComponent(restored).LoadJson(serialized.str());
	EXPECT_FALSE(restored.Get(shader->GetObjectID()));
	EXPECT_FALSE(restored.Contains(shader->GetObjectID()));
	const auto restoredMesh = restored.Get<neurus::Mesh>(mesh->GetObjectID());
	ASSERT_NE(restoredMesh, nullptr);
	EXPECT_FALSE(restoredMesh->o_shader);
	EXPECT_EQ(restoredMesh->o_shader.id(), 0);
	std::stringstream saved;
	{
		cereal::JSONOutputArchive archive(saved);
		neurus::project::ResourceComponent save(restored);
		save.Save(archive);
	}
	EXPECT_EQ(saved.str().find("Incompatible"), std::string::npos);
	EXPECT_EQ(saved.str().find("o_shaderId"), std::string::npos);
}

TEST(ShaderDataPersistence, ReopenComputeDispatchUsesCurrentEditableStructure)
{
	neurus::ComputeShader source("IndependentCompute");
	auto& unit = source.GetStage(neurus::ShaderType::COMPUTE);
	unit.code = "#version 450\nlayout(local_size_x=8, local_size_y=4, local_size_z=1) in;\nvoid main() {}\n";
	unit.parsed = neurus::ShaderParser::ParseShaderCode(unit.code, neurus::ShaderType::COMPUTE);
	ASSERT_TRUE(source.CompileToSpv());
	unit.parsed.local_size_x = 32;
	std::stringstream json;
	{
		cereal::JSONOutputArchive archive(json);
		archive(source);
	}
	neurus::ComputeShader restored;
	{
		cereal::JSONInputArchive archive(json);
		archive(restored);
	}
	ASSERT_TRUE(restored.IsValid());
	EXPECT_EQ(restored.GetStage(neurus::ShaderType::COMPUTE).parsed.local_size_x, 32u);
	uint32_t x = 0, y = 0, z = 0;
	restored.GetWorkgroupSize(x, y, z);
	EXPECT_EQ(x, 32u);
	EXPECT_EQ(y, 4u);
	EXPECT_EQ(z, 1u);
}
