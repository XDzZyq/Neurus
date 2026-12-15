#include "asset/Project.hpp"
#include "asset/AssetStore.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/render_graph/RenderGraphRecord.hpp"
#include "shader/ComputeShader.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <array>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

namespace
{
namespace fs = std::filesystem;
using namespace neurus;
using Json = nlohmann::ordered_json;

struct ExportDocuments
{
	fs::path root;
	ExportDocuments()
	{
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		for (int attempt = 0; attempt < 100; ++attempt)
		{
			root = fs::current_path() /
				("project-exports-" + std::to_string(stamp) + "-" + std::to_string(attempt));
			if (fs::create_directory(root)) return;
		}
		throw std::runtime_error("Could not reserve export test directory");
	}
	~ExportDocuments() { std::error_code error; fs::remove_all(root, error); }
	ExportDocuments(const ExportDocuments&) = delete;
	ExportDocuments& operator=(const ExportDocuments&) = delete;
};

Json ReadDocument(const fs::path& path)
{
	std::ifstream input(path);
	return Json::parse(input);
}

void WriteDocument(const fs::path& path, const Json& document)
{
	std::ofstream output(path);
	output << document.dump(2);
	ASSERT_TRUE(output);
}

// Use the real component registration and ordinary Project persistence, rather
// than a plugin-specific document parser or a second export serialization.
project::Project MakeLibrary(ResourceManager& resources, project::ExportComponent& exports)
{
	project::Project document;
	document.Register<project::ResourceComponent>(resources);
	document.Register<project::ExportComponent>(exports);
	return document;
}

void SetCameraDefinition(const std::shared_ptr<RenderGraphNodeData>& node)
{
	node->payload = DataNode{"Camera"};
	node->outputs.push_back({"camera", PortDirection::Output, "CameraUBO", 0, 0,
		GraphOutputTag{GraphFormat::None, GraphUsage::Logical}});
}

std::string ReadBytes(const fs::path& path)
{
	std::ifstream input(path, std::ios::binary);
	if (!input) throw std::runtime_error("Cannot read fixture asset: " + path.string());
	return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

struct TypedLibrary
{
	int shaderUid = 0;
	int producerUid = 0;
	int consumerUid = 0;
	int graphUid = 0;
	std::string shaderBytes = "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
	bool nestedIncludes = false;

	void Write(const fs::path& directory)
	{
		fs::create_directories(directory / "shaders");
		if (nestedIncludes)
		{
			fs::create_directories(directory / "shaders/nested");
			std::ofstream(directory / "shaders/outer.glsl") << "#include \"nested/inner.glsl\"\n";
			std::ofstream(directory / "shaders/nested/inner.glsl") << "const uint nestedValue = 1u;\n";
		}
		const auto source = directory / "shaders/custom.comp.glsl";
		std::ofstream(source) << shaderBytes;
		ResourceManager resources;
		const auto path = source.generic_u8string();
		const auto shader = resources.Load<ComputeShader>("Exported shader",
			std::string(path.begin(), path.end()));
		if (!shader->ParseAndGenerate() || !shader->CompileToSpv())
			throw std::runtime_error("Cannot prepare library fixture compute shader");
		shaderUid = shader->GetObjectID();
		const auto producer = resources.Load<RenderGraphNodeData>("producer");
		SetCameraDefinition(producer);
		producerUid = producer->GetObjectID();
		const auto consumer = resources.Load<RenderGraphNodeData>("consumer");
		consumer->payload = PassNode{"CustomComputePass", shader};
		consumer->inputs.push_back({"camera", PortDirection::Input, "CameraUBO"});
		consumerUid = consumer->GetObjectID();
		const auto graph = resources.Load<RenderGraphData>();
		auto* first = graph->Mount(producer);
		auto* last = graph->Mount(consumer);
		if (!first || !last || !graph->Connect(first->outputs.front().get(), last->inputs.front().get()))
			throw std::runtime_error("Cannot prepare connected library fixture");
		graphUid = graph->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(shaderUid, "shader");
		exports.Mark(consumerUid, "node");
		exports.Mark(graphUid, "graph");
		auto document = MakeLibrary(resources, exports);
		document.Save((directory / "library.neurus.json").string());
	}
};

TEST(ProjectExportsTest, OrdinaryLibraryLoadAgreesWithDirectProject)
{
	ExportDocuments files;
	const auto library = files.root / "source";
	TypedLibrary fixture;
	fixture.Write(library);
	const auto document = library / "library.neurus.json";
	ResourceManager direct, source;
	project::ExportComponent directExports(direct), sourceExports(source);
	auto ordinary = MakeLibrary(direct, directExports);
	auto provider = MakeLibrary(source, sourceExports);
	ordinary.Load(document.string());
	provider.Load(AssetStore::Open(library).Bind("library.neurus.json"));
	ASSERT_EQ(sourceExports.Entries(), directExports.Entries());
	ASSERT_EQ(sourceExports.Entries().size(), 3u);
	for (const auto& entry : sourceExports.Entries())
	{
		EXPECT_EQ(source.RegisteredTypeName(entry.uid), direct.RegisteredTypeName(entry.uid));
		EXPECT_EQ(source.ArchivedRecord(entry.uid) != nullptr,
		          direct.ArchivedRecord(entry.uid) != nullptr);
		EXPECT_FALSE(source.GetLive(entry.uid));
	}
	const auto shader = source.Get<ComputeShader>(fixture.shaderUid);
	const auto ordinaryShader = direct.Get<ComputeShader>(fixture.shaderUid);
	ASSERT_TRUE(shader && ordinaryShader);
	EXPECT_EQ(shader->GetObjectID(), ordinaryShader->GetObjectID());
	EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).path.Path(),
	          ordinaryShader->GetStage(ShaderType::COMPUTE).path.Path());
	EXPECT_TRUE(fs::path(shader->GetStage(ShaderType::COMPUTE).path.Path()).is_relative());
	EXPECT_EQ(ReadBytes(shader->GetStage(ShaderType::COMPUTE).path.Resolve()), fixture.shaderBytes);
	EXPECT_EQ(ReadBytes(ordinaryShader->GetStage(ShaderType::COMPUTE).path.Resolve()), fixture.shaderBytes);
	const auto sourceGraph = source.Get<RenderGraphData>(fixture.graphUid);
	const auto directGraph = direct.Get<RenderGraphData>(fixture.graphUid);
	ASSERT_TRUE(sourceGraph && directGraph);
	EXPECT_EQ(project::ToRecord(*sourceGraph), project::ToRecord(*directGraph));
}

TEST(ProjectExportsTest, ParsedOrdinaryProjectRetainsBoundSourceAfterDocumentRemoval)
{
	ExportDocuments files;
	const auto library = files.root / "source";
	TypedLibrary fixture;
	fixture.Write(library);
	const auto filename = library / "library.neurus.json";
	const Json parsed = ReadDocument(filename);
	const auto bound = AssetStore::Open(library).Bind("library.neurus.json");
	ResourceManager direct;
	project::ExportComponent directExports(direct);
	auto ordinary = MakeLibrary(direct, directExports);
	ordinary.Load(bound);
	ASSERT_EQ(directExports.Entries().size(), 3u);
	ASSERT_TRUE(direct.ArchivedRecord(fixture.shaderUid));
	// A catalog has already parsed this complete ordinary project. Only the
	// JSON file disappears; its document-relative asset bundle stays available.
	ASSERT_TRUE(fs::remove(filename));
	ASSERT_FALSE(fs::exists(filename));
	ResourceManager source;
	project::ExportComponent exports(source);
	auto provider = MakeLibrary(source, exports);
	ASSERT_NO_THROW(provider.Load(bound, parsed));
	EXPECT_EQ(exports.Entries(), directExports.Entries());
	for (const auto& entry : exports.Entries())
	{
		EXPECT_EQ(source.RegisteredTypeName(entry.uid), direct.RegisteredTypeName(entry.uid));
		EXPECT_EQ(source.RegisteredName(entry.uid), direct.RegisteredName(entry.uid));
		EXPECT_TRUE(source.ArchivedRecord(entry.uid));
		EXPECT_FALSE(source.GetLive(entry.uid)) << "parsed indexing must remain deferred";
	}
	const auto sourceShader = source.Get<ComputeShader>(fixture.shaderUid);
	const auto directShader = direct.Get<ComputeShader>(fixture.shaderUid);
	ASSERT_TRUE(sourceShader && directShader);
	EXPECT_EQ(sourceShader->GetObjectID(), fixture.shaderUid);
	EXPECT_EQ(sourceShader->GetStage(ShaderType::COMPUTE).path.Path(),
	          directShader->GetStage(ShaderType::COMPUTE).path.Path());
	EXPECT_TRUE(fs::path(sourceShader->GetStage(ShaderType::COMPUTE).path.Path()).is_relative());
	EXPECT_EQ(ReadBytes(sourceShader->GetStage(ShaderType::COMPUTE).path.Resolve()), fixture.shaderBytes);
	const auto sourceGraph = source.Get<RenderGraphData>(fixture.graphUid);
	const auto directGraph = direct.Get<RenderGraphData>(fixture.graphUid);
	ASSERT_TRUE(sourceGraph && directGraph);
	EXPECT_EQ(project::ToRecord(*sourceGraph), project::ToRecord(*directGraph));
	ResourceManager destination;
	const auto appended = ImportResources(destination, source, fixture.consumerUid);
	ASSERT_EQ(appended.uidMap.size(), 2u);
	EXPECT_FALSE(appended.uidMap.contains(fixture.producerUid));
	const auto copied = destination.Get<RenderGraphNodeData>(appended.rootUid);
	ASSERT_TRUE(copied && copied->Pass() && copied->Pass()->shader);
	EXPECT_EQ(copied->Pass()->shader->GetObjectID(), appended.uidMap.at(fixture.shaderUid));
	const auto importedShader = destination.Get<ComputeShader>(appended.uidMap.at(fixture.shaderUid));
	ASSERT_TRUE(importedShader);
	EXPECT_EQ(ReadBytes(importedShader->GetStage(ShaderType::COMPUTE).path.Resolve()), fixture.shaderBytes);
}

TEST(ProjectExportsTest, AppendNodeExcludesNeighborAndGraphIncludesSharedDependencyOnce)
{
	ExportDocuments files;
	const auto library = files.root / "source";
	TypedLibrary fixture;
	fixture.Write(library);
	ResourceManager source;
	project::ExportComponent exports(source);
	auto provider = MakeLibrary(source, exports);
	provider.Load((library / "library.neurus.json").string());
	ResourceManager destination;
	// Force source and destination UIDs to overlap: append must use the mapping,
	// never treat a foreign UID as a destination identity.
	destination.Load<UID>();
	const auto node = ImportResources(destination, source, fixture.consumerUid);
	EXPECT_EQ(node.uidMap.size(), 2u);
	EXPECT_TRUE(node.uidMap.contains(fixture.consumerUid));
	EXPECT_TRUE(node.uidMap.contains(fixture.shaderUid));
	EXPECT_FALSE(node.uidMap.contains(fixture.producerUid));
	EXPECT_FALSE(node.uidMap.contains(fixture.graphUid));
	const auto copiedNode = destination.Get<RenderGraphNodeData>(node.rootUid);
	ASSERT_TRUE(copiedNode && copiedNode->Pass());
	ASSERT_TRUE(copiedNode->Pass()->shader);
	EXPECT_EQ(copiedNode->Pass()->shader->GetObjectID(), node.uidMap.at(fixture.shaderUid));
	EXPECT_EQ(copiedNode->name, "consumer");

	const auto graph = ImportResources(destination, source, fixture.graphUid);
	EXPECT_EQ(graph.uidMap.size(), 4u);
	for (int uid : {fixture.shaderUid, fixture.producerUid, fixture.consumerUid, fixture.graphUid})
		EXPECT_TRUE(graph.uidMap.contains(uid)) << uid;
	EXPECT_NE(graph.uidMap.at(fixture.shaderUid), node.uidMap.at(fixture.shaderUid));
	const auto copiedGraph = destination.Get<RenderGraphData>(graph.rootUid);
	ASSERT_TRUE(copiedGraph);
	ASSERT_EQ(copiedGraph->members.size(), 2u);
	EXPECT_EQ(copiedGraph->members.front().shared(),
	          destination.Get<RenderGraphNodeData>(graph.uidMap.at(fixture.producerUid)));
	std::set<int> members;
	for (const auto& member : copiedGraph->members) members.insert(member.id());
	EXPECT_EQ(members, (std::set<int>{graph.uidMap.at(fixture.producerUid),
	                                  graph.uidMap.at(fixture.consumerUid)}));
	const auto graphNode = destination.Get<RenderGraphNodeData>(graph.uidMap.at(fixture.consumerUid));
	ASSERT_TRUE(graphNode && graphNode->Pass());
	ASSERT_TRUE(graphNode->Pass()->shader);
	EXPECT_EQ(graphNode->Pass()->shader->GetObjectID(), graph.uidMap.at(fixture.shaderUid));
	ASSERT_EQ(copiedGraph->nodes.size(), 2u);
	ASSERT_EQ(copiedGraph->nodes.front()->outputs.size(), 1u);
	ASSERT_EQ(copiedGraph->nodes.back()->inputs.size(), 1u);
	EXPECT_EQ(copiedGraph->nodes.back()->inputs.front()->incoming.from,
	          copiedGraph->nodes.front()->outputs.front().get());
	EXPECT_EQ(destination.Size(), 1u + node.uidMap.size() + graph.uidMap.size());
}

TEST(ProjectExportsTest, TwoIndependentShaderAppendsSurviveProviderRemovalAndSaveReopen)
{
	ExportDocuments files;
	const auto library = files.root / "source";
	const auto target = files.root / "destination";
	ASSERT_TRUE(fs::create_directory(target));
	TypedLibrary fixture;
	fixture.Write(library);
	ResourceManager destination;
	int firstUid = 0, secondUid = 0;
	{
		ResourceManager source;
		project::ExportComponent exports(source);
		auto provider = MakeLibrary(source, exports);
		provider.Load((library / "library.neurus.json").string());
		const auto first = ImportResources(destination, source, fixture.shaderUid);
		const auto second = ImportResources(destination, source, fixture.shaderUid);
		ASSERT_EQ(first.uidMap.size(), 1u);
		ASSERT_EQ(second.uidMap.size(), 1u);
		firstUid = first.rootUid;
		secondUid = second.rootUid;
		ASSERT_NE(firstUid, secondUid);
	}
	fs::remove_all(library);
	for (int uid : {firstUid, secondUid})
	{
		const auto shader = destination.Get<ComputeShader>(uid);
		ASSERT_TRUE(shader);
		EXPECT_EQ(ReadBytes(shader->GetStage(ShaderType::COMPUTE).path.Resolve()), fixture.shaderBytes);
	}
	const auto saved = target / "appended.neurus.json";
	project::Project output;
	output.Register<project::ResourceComponent>(destination);
	output.Save(saved.string());
	ResourceManager reopened;
	project::Project input;
	input.Register<project::ResourceComponent>(reopened);
	input.Load(saved.string());
	for (int uid : {firstUid, secondUid})
	{
		const auto shader = reopened.Get<ComputeShader>(uid);
		ASSERT_TRUE(shader);
		EXPECT_EQ(shader->GetObjectID(), uid);
		EXPECT_EQ(ReadBytes(shader->GetStage(ShaderType::COMPUTE).path.Resolve()), fixture.shaderBytes);
	}
}

TEST(ProjectExportsTest, NestedIncludeAppendPreservesStorageAcrossRepeatedSavesWithoutProvider)
{
	ExportDocuments files;
	const auto library = files.root / "source";
	const auto target = files.root / "destination";
	ASSERT_TRUE(fs::create_directory(target));
	TypedLibrary fixture;
	fixture.nestedIncludes = true;
	fixture.shaderBytes = "#version 450\n#include \"outer.glsl\"\n"
		"layout(local_size_x=1) in; void main() { uint value = nestedValue; }\n";
	fixture.Write(library);
	const auto sourceOuter = ReadBytes(library / "shaders/outer.glsl");
	const auto sourceInner = ReadBytes(library / "shaders/nested/inner.glsl");
	const std::array<std::string, 3> expectedBytes{fixture.shaderBytes, sourceOuter, sourceInner};
	const std::array<std::string, 3> expectedPaths{
		"custom.comp.glsl", "outer.glsl", "nested/inner.glsl"};
	ResourceManager destination;
	int firstUid = 0, secondUid = 0;
	{
		ResourceManager source;
		project::ExportComponent exports(source);
		auto provider = MakeLibrary(source, exports);
		provider.Load((library / "library.neurus.json").string());
		const auto first = ImportResources(destination, source, fixture.shaderUid);
		const auto second = ImportResources(destination, source, fixture.shaderUid);
		ASSERT_EQ(first.createdUids.size(), 1u);
		ASSERT_EQ(second.createdUids.size(), 1u);
		firstUid = first.rootUid;
		secondUid = second.rootUid;
		ASSERT_NE(firstUid, secondUid);
	}
	fs::remove_all(library);
	const auto collect = [&](ResourceManager& resources) {
		std::vector<fs::path> paths;
		for (int uid : {firstUid, secondUid})
		{
			const auto shader = resources.Get<ComputeShader>(uid);
			EXPECT_TRUE(shader);
			if (shader) paths.push_back(shader->GetStage(ShaderType::COMPUTE).path.Resolve());
		}
		return paths;
	};
	const auto verify = [&](const std::vector<fs::path>& paths) {
		ASSERT_EQ(paths.size(), 2u);
		EXPECT_NE(paths[0], paths[1]);
		std::set<fs::path> filesOnDisk;
		for (const auto& path : paths)
		{
			const auto group = path.parent_path();
			EXPECT_EQ(path.filename(), fs::path(expectedPaths[0]));
			EXPECT_NE(group.generic_string().find("source-"), std::string::npos);
			for (std::size_t index = 0; index < expectedPaths.size(); ++index)
			{
				const auto asset = group / expectedPaths[index];
				ASSERT_TRUE(fs::is_regular_file(asset)) << asset;
				const auto actual = ReadBytes(asset);
				EXPECT_EQ(actual.size(), expectedBytes[index].size());
				EXPECT_EQ(std::hash<std::string>{}(actual), std::hash<std::string>{}(expectedBytes[index]));
				EXPECT_EQ(actual, expectedBytes[index]);
				EXPECT_EQ(asset.lexically_relative(group), fs::path(expectedPaths[index]));
				filesOnDisk.insert(asset);
			}
		}
		EXPECT_EQ(filesOnDisk.size(), 6u) << "Each append owns exactly one three-file include group";
		for (const auto& group : {paths[0].parent_path(), paths[1].parent_path()})
		{
			std::size_t count = 0;
			for (const auto& entry : fs::recursive_directory_iterator(group))
				if (entry.is_regular_file()) ++count;
			EXPECT_EQ(count, 3u);
		}
	};
	verify(collect(destination));
	const auto firstSave = target / "first.neurus.json";
	{
		project::Project project;
		project.Register<project::ResourceComponent>(destination);
		project.Save(firstSave.string());
	}
	ResourceManager reopened;
	{
		project::Project project;
		project.Register<project::ResourceComponent>(reopened);
		project.Load(firstSave.string());
	}
	const auto firstPaths = collect(reopened);
	verify(firstPaths);
	const auto storageSnapshot = [&] {
		std::map<fs::path, std::string> snapshot;
		const auto storage = fs::path(firstSave.string() + ".assets");
		for (const auto& entry : fs::recursive_directory_iterator(storage))
			if (entry.is_regular_file())
				snapshot.emplace(entry.path().lexically_relative(storage), ReadBytes(entry.path()));
		return snapshot;
	};
	const auto beforeUnchangedSave = storageSnapshot();
	{
		project::Project project;
		project.Register<project::ResourceComponent>(reopened);
		project.Save(firstSave.string());
	}
	const auto afterUnchangedSave = collect(reopened);
	EXPECT_EQ(afterUnchangedSave, firstPaths);
	verify(afterUnchangedSave);
	EXPECT_EQ(storageSnapshot(), beforeUnchangedSave);
	ResourceManager unchangedReopened;
	{
		project::Project project;
		project.Register<project::ResourceComponent>(unchangedReopened);
		project.Load(firstSave.string());
	}
	const auto afterUnchangedReopen = collect(unchangedReopened);
	EXPECT_EQ(afterUnchangedReopen, firstPaths);
	verify(afterUnchangedReopen);
	EXPECT_EQ(storageSnapshot(), beforeUnchangedSave);
	{
		project::Project project;
		project.Register<project::ResourceComponent>(unchangedReopened);
		project.Save(firstSave.string());
	}
	const auto afterRepeatedSave = collect(unchangedReopened);
	EXPECT_EQ(afterRepeatedSave, firstPaths);
	verify(afterRepeatedSave);
	EXPECT_EQ(storageSnapshot(), beforeUnchangedSave);
	const auto secondSave = target / "second.neurus.json";
	{
		project::Project project;
		project.Register<project::ResourceComponent>(unchangedReopened);
		project.Save(secondSave.string());
	}
	ResourceManager finalResources;
	{
		project::Project project;
		project.Register<project::ResourceComponent>(finalResources);
		project.Load(secondSave.string());
	}
	const auto finalPaths = collect(finalResources);
	verify(finalPaths);
	ASSERT_EQ(firstPaths.size(), finalPaths.size());
	for (std::size_t index = 0; index < firstPaths.size(); ++index)
		EXPECT_NE(firstPaths[index], finalPaths[index])
			<< "Save As must publish to its own document storage";
}

TEST(ProjectExportsTest, OptionalExportsInOrdinaryProject)
{
	ExportDocuments files;
	const auto path = files.root / "ordinary.neurus.json";
	ResourceManager original;
	const auto node = original.Load<RenderGraphNodeData>("standalone");
	SetCameraDefinition(node);
	project::Project writer;
	writer.Register<project::ResourceComponent>(original);
	writer.Save(path.string());
	EXPECT_FALSE(ReadDocument(path).at("project").contains("proj_exports"));

	ResourceManager restored;
	project::ExportComponent exports(restored);
	auto reader = MakeLibrary(restored, exports);
	ASSERT_NO_THROW(reader.Load(path.string()));
	EXPECT_TRUE(exports.Entries().empty());
	EXPECT_TRUE(restored.Contains(node->GetObjectID()));
	EXPECT_FALSE(restored.GetLive(node->GetObjectID()));
}

TEST(ProjectExportsTest, TwoLibrariesShareOneTypedIdSpace)
{
	ExportDocuments files;
	const auto first = files.root / "first.neurus.json";
	const auto second = files.root / "second.neurus.json";
	int shaderUid = 0, nodeUid = 0, graphUid = 0;
	{
		ASSERT_TRUE(fs::create_directory(files.root / "shaders"));
		const std::string shaderSource =
			"#version 450\nlayout(local_size_x=1) in; void main() {}\n";
		{
			std::ofstream shaderFile(files.root / "shaders/tint.comp.glsl");
			shaderFile << shaderSource;
			ASSERT_TRUE(shaderFile);
		}
		ResourceManager resources;
		// The constructor accepts a string rather than an AssetPath. Supply an
		// absolute source; Save relocates it into document-relative managed storage.
		const auto sourcePath = (files.root / "shaders/tint.comp.glsl").generic_u8string();
		const auto shader = resources.Load<ComputeShader>("Tint",
			std::string(sourcePath.begin(), sourcePath.end()));
		shaderUid = shader->GetObjectID();
		const auto node = resources.Load<RenderGraphNodeData>("standalone");
		SetCameraDefinition(node);
		nodeUid = node->GetObjectID();
		const auto graph = resources.Load<RenderGraphData>();
		ASSERT_NE(graph->Mount(node), nullptr);
		graphUid = graph->GetObjectID();
		const auto unused = resources.Load<RenderGraphNodeData>("unexported");
		SetCameraDefinition(unused);
		project::ExportComponent exports(resources);
		exports.Mark(shaderUid, "tint");
		exports.Mark(nodeUid, "standalone");
		exports.Mark(graphUid, "main");
		auto writer = MakeLibrary(resources, exports);
		writer.Save(first.string());
	}
	const Json firstDocument = ReadDocument(first);
	const auto& saved = firstDocument.at("project");
	ASSERT_TRUE(saved.contains("proj_exports"));
	const auto& entries = saved.at("proj_exports").at("exports");
	ASSERT_TRUE(entries.is_array());
	ASSERT_EQ(entries.size(), 3u);
	EXPECT_EQ(entries.at(0), (Json{{"id", "tint"}, {"uid", shaderUid}, {"type", "neurus::ComputeShader"}}));
	EXPECT_EQ(entries.at(1), (Json{{"id", "standalone"}, {"uid", nodeUid}, {"type", "neurus::RenderGraphNodeData"}}));
	EXPECT_EQ(entries.at(2), (Json{{"id", "main"}, {"uid", graphUid}, {"type", "neurus::RenderGraphData"}}));

	ResourceManager reopened;
	project::ExportComponent restored(reopened);
	auto library = MakeLibrary(reopened, restored);
	ASSERT_NO_THROW(library.Load(first.string()));
	ASSERT_EQ(restored.Entries().size(), 3u);
	for (int uid : {shaderUid, nodeUid, graphUid})
		EXPECT_FALSE(reopened.GetLive(uid)) << "index must not construct exports";
	const auto shaderRecord = reopened.ArchivedRecord(shaderUid);
	ASSERT_TRUE(shaderRecord);
	// Inspect saved metadata without touching the deferred shader. Its source
	// must be document-relative and resolve to the authored shader bytes.
	const auto& records = saved.at("m_resources").at("resources_");
	bool foundShader = false;
	for (const auto& resource : records)
	{
		if (resource.at("key") != shaderUid) continue;
		foundShader = true;
		const auto relative = resource.at("data").at("m_compPath").get<std::string>();
		EXPECT_TRUE(fs::path(relative).is_relative());
		EXPECT_FALSE(relative.empty());
		EXPECT_EQ(relative.find("first.neurus.json.assets/"), 0u);
		const auto resolved = AssetStore::Open(first.parent_path()).Bind(relative).Resolve();
		std::ifstream source(resolved);
		ASSERT_TRUE(source) << resolved;
		EXPECT_EQ(std::string(std::istreambuf_iterator<char>(source), std::istreambuf_iterator<char>()),
		          "#version 450\nlayout(local_size_x=1) in; void main() {}\n");
		break;
	}
	EXPECT_TRUE(foundShader) << "saved project must retain the exported shader record";
	// An independently saved library is another ordinary project; its local UID
	// may overlap, but its public ID is scoped to its provider, not the file.
	ResourceManager other;
	const auto secondNode = other.Load<RenderGraphNodeData>("second");
	SetCameraDefinition(secondNode);
	project::ExportComponent otherExports(other);
	otherExports.Mark(secondNode->GetObjectID(), "secondary");
	auto otherLibrary = MakeLibrary(other, otherExports);
	otherLibrary.Save(second.string());
	EXPECT_EQ(ReadDocument(second).at("project").at("proj_exports").at("exports").at(0).at("id"), "secondary");
}

TEST(ProjectExportsTest, RenameDoesNotChangePublicId)
{
	ExportDocuments files;
	const auto path = files.root / "renamed.neurus.json";
	ResourceManager resources;
	const auto node = resources.Load<RenderGraphNodeData>("Original name");
	SetCameraDefinition(node);
	const int uid = node->GetObjectID();
	project::ExportComponent exports(resources);
	exports.Mark(uid, "stable_public_id");
	auto writer = MakeLibrary(resources, exports);
	writer.Save(path.string());
	// The pool indexes names, while the node owns its serializable label. Mirror
	// the unique registered name as ResourceManager::Load does on creation.
	node->SetName(resources.SetName(uid, "Renamed display name"));
	EXPECT_EQ(node->GetName(), "Renamed display name");
	EXPECT_EQ(resources.RegisteredName(uid), "Renamed display name");
	writer.Save(path.string());
	const Json saved = ReadDocument(path);
	const auto& record = saved.at("project").at("proj_exports").at("exports").at(0);
	EXPECT_EQ(record.at("id"), "stable_public_id");
	EXPECT_EQ(record.at("uid"), uid);
	EXPECT_EQ(record.at("type"), "neurus::RenderGraphNodeData");

	ResourceManager restored;
	project::ExportComponent reopened(restored);
	auto reader = MakeLibrary(restored, reopened);
	reader.Load(path.string());
	ASSERT_EQ(reopened.Entries().size(), 1u);
	EXPECT_EQ(reopened.Entries().front().id, "stable_public_id");
	EXPECT_EQ(reopened.Entries().front().uid, uid);
	EXPECT_EQ(restored.RegisteredName(uid), "Renamed display name");
}

TEST(ProjectExportsTest, PublicRemovalRejectsExportedShaderAndStandaloneNodeWithoutBreakingSave)
{
	ExportDocuments files;
	const auto library = files.root / "source";
	TypedLibrary fixture;
	fixture.Write(library);
	ResourceManager resources;
	project::ExportComponent exports(resources);
	auto document = MakeLibrary(resources, exports);
	document.Load((library / "library.neurus.json").string());
	const auto standalone = resources.Load<RenderGraphNodeData>("standalone");
	SetCameraDefinition(standalone);
	const int nodeUid = standalone->GetObjectID();
	exports.Mark(nodeUid, "standalone");
	const auto indexed = library / "with-standalone.neurus.json";
	document.Save(indexed.string());
	ResourceManager deferred;
	project::ExportComponent deferredExports(deferred);
	auto provider = MakeLibrary(deferred, deferredExports);
	provider.Load(indexed.string());
	ASSERT_FALSE(deferred.GetLive(fixture.shaderUid));
	ASSERT_FALSE(deferred.GetLive(nodeUid));
	ASSERT_TRUE(deferred.ArchivedRecord(fixture.shaderUid));
	ASSERT_TRUE(deferred.ArchivedRecord(nodeUid));
	EXPECT_FALSE(deferred.Remove(fixture.shaderUid));
	EXPECT_FALSE(deferred.Remove(nodeUid));
	EXPECT_TRUE(deferred.Contains(fixture.shaderUid));
	EXPECT_TRUE(deferred.Contains(nodeUid));
	EXPECT_FALSE(deferred.GetLive(fixture.shaderUid));
	EXPECT_FALSE(deferred.GetLive(nodeUid));

	const auto shader = deferred.Get<ComputeShader>(fixture.shaderUid);
	const auto node = deferred.Get<RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(shader && node);
	EXPECT_TRUE(node->graphOwner.expired());
	EXPECT_FALSE(deferred.Remove(fixture.shaderUid));
	EXPECT_FALSE(deferred.Remove(nodeUid));
	EXPECT_EQ(deferred.GetLive(fixture.shaderUid), shader);
	EXPECT_EQ(deferred.GetLive(nodeUid), node);

	const auto saved = library / "retained.neurus.json";
	ASSERT_NO_THROW(provider.Save(saved.string()));
	ResourceManager restored;
	project::ExportComponent restoredExports(restored);
	auto reopened = MakeLibrary(restored, restoredExports);
	ASSERT_NO_THROW(reopened.Load(saved.string()));
	EXPECT_EQ(restoredExports.Entries(), deferredExports.Entries());
	EXPECT_TRUE(restored.Contains(fixture.shaderUid));
	EXPECT_TRUE(restored.Contains(nodeUid));
}

TEST(ProjectExportsTest, RetargetAndUnmarkMoveRemovalProtection)
{
	ResourceManager resources;
	const auto first = resources.Load<RenderGraphNodeData>("first");
	const auto second = resources.Load<RenderGraphNodeData>("second");
	const auto third = resources.Load<RenderGraphNodeData>("third");
	SetCameraDefinition(first);
	SetCameraDefinition(second);
	SetCameraDefinition(third);
	const int firstUid = first->GetObjectID();
	const int secondUid = second->GetObjectID();
	const int thirdUid = third->GetObjectID();
	project::ExportComponent exports(resources);
	exports.Mark(firstUid, "public_node");
	exports.Mark(firstUid, "alias");
	EXPECT_FALSE(resources.Remove(firstUid));
	exports.Retarget("public_node", secondUid);
	EXPECT_FALSE(resources.Remove(firstUid)) << "the alias still exports the old target";
	EXPECT_FALSE(resources.Remove(secondUid));
	ASSERT_TRUE(exports.Unmark("alias"));
	EXPECT_TRUE(resources.Remove(firstUid));
	EXPECT_FALSE(resources.Contains(firstUid));
	EXPECT_FALSE(resources.Remove(secondUid));
	exports.Retarget("public_node", thirdUid);
	EXPECT_TRUE(resources.Remove(secondUid));
	EXPECT_FALSE(resources.Remove(thirdUid));
	ASSERT_TRUE(exports.Unmark("public_node"));
	EXPECT_TRUE(resources.Remove(thirdUid));
	EXPECT_TRUE(exports.Entries().empty());
}

TEST(ProjectExportsTest, ValidationCopiesDoNotChangeRemovalProtectionAndClearResetsIt)
{
	ResourceManager resources;
	project::ExportState state;
	project::ExportComponent exports(resources, state);
	const int protectedUid = resources.Load<RenderGraphNodeData>("protected")->GetObjectID();
	const int candidateUid = resources.Load<RenderGraphNodeData>("candidate")->GetObjectID();
	exports.Mark(protectedUid, "public");
	{
		project::ExportState scratch = state;
		project::ExportComponent validation(resources, scratch);
		validation.Retarget("public", candidateUid);
		EXPECT_FALSE(resources.Remove(protectedUid));
		EXPECT_TRUE(resources.Remove(candidateUid));
	}
	resources.Clear();
	EXPECT_TRUE(state.guard->ids.empty());
	EXPECT_FALSE(resources.Contains(protectedUid));
	const int newUid = resources.Load<RenderGraphNodeData>("new document")->GetObjectID();
	EXPECT_TRUE(resources.Remove(newUid));
}

TEST(ProjectExportsTest, DestroyedExportStateDoesNotLeaveDanglingRemovalProtection)
{
	ResourceManager resources;
	const int uid = resources.Load<RenderGraphNodeData>("temporary")->GetObjectID();
	{
		project::ExportComponent exports(resources);
		exports.Mark(uid, "temporary");
		EXPECT_FALSE(resources.Remove(uid));
	}
	EXPECT_TRUE(resources.Remove(uid));
}

TEST(ProjectExportsTest, FailedDeferredMaterializationDoesNotOrphanExport)
{
	ExportDocuments files;
	const auto path = files.root / "unreadable.neurus.json";
	int uid = 0;
	{
		ResourceManager authored;
		const auto node = authored.Load<RenderGraphNodeData>("unreadable");
		SetCameraDefinition(node);
		uid = node->GetObjectID();
		project::ExportComponent exports(authored);
		exports.Mark(uid, "unreadable_node");
		auto document = MakeLibrary(authored, exports);
		document.Save(path.string());
	}
	Json broken = ReadDocument(path);
	for (auto& record : broken["project"]["m_resources"]["resources_"])
		if (record.at("key") == uid)
			record["data"]["data"] = "NotADataKind";
	WriteDocument(path, broken);
	ResourceManager resources;
	project::ExportComponent exports(resources);
	auto document = MakeLibrary(resources, exports);
	ASSERT_NO_THROW(document.Load(path.string()));
	ASSERT_EQ(exports.Entries().size(), 1u);
	ASSERT_TRUE(resources.ArchivedRecord(uid));
	EXPECT_EQ(resources.Get<RenderGraphNodeData>(uid), nullptr);
	EXPECT_TRUE(resources.Contains(uid));
	EXPECT_TRUE(resources.ArchivedRecord(uid));
	EXPECT_FALSE(resources.Remove(uid));
	EXPECT_EQ(exports.Entries().front().uid, uid);
	EXPECT_NO_THROW(document.Save(path.string()));
	const auto saved = ReadDocument(path);
	EXPECT_EQ(saved.at("project").at("proj_exports").at("exports").at(0).at("uid"), uid);
}

TEST(ProjectExportsTest, MissingMismatchedAndDuplicateTargetsAreRejected)
{
	ExportDocuments files;
	const auto path = files.root / "invalid.neurus.json";
	ResourceManager resources;
	const auto node = resources.Load<RenderGraphNodeData>("target");
	SetCameraDefinition(node);
	project::ExportComponent exports(resources);
	exports.Mark(node->GetObjectID(), "public");
	auto writer = MakeLibrary(resources, exports);
	writer.Save(path.string());
	const Json valid = ReadDocument(path);
	const auto checkInvalid = [&](Json broken, const std::string& diagnostic)
	{
		WriteDocument(path, broken);
		ResourceManager fresh;
		project::ExportComponent indexed(fresh);
		auto reader = MakeLibrary(fresh, indexed);
		try
		{
			reader.Load(path.string());
			FAIL() << "Invalid typed export was accepted: " << diagnostic;
		}
		catch (const std::exception& error)
		{
			EXPECT_NE(std::string(error.what()).find(diagnostic), std::string::npos) << error.what();
		}
	};
	auto missing = valid;
	missing["project"]["proj_exports"]["exports"][0]["uid"] = resources.NextId();
	checkInvalid(missing, "public");
	auto mismatch = valid;
	mismatch["project"]["proj_exports"]["exports"][0]["type"] = "neurus::RenderGraphData";
	checkInvalid(mismatch, "public");
	auto unknown = valid;
	unknown["project"]["proj_exports"]["exports"][0]["type"] = "neurus::UnknownType";
	checkInvalid(unknown, "neurus::UnknownType");
	auto duplicate = valid;
	duplicate["project"]["proj_exports"]["exports"].push_back(duplicate["project"]["proj_exports"]["exports"][0]);
	checkInvalid(duplicate, "public");
	auto caseAmbiguous = valid;
	caseAmbiguous["project"]["proj_exports"]["exports"].push_back(caseAmbiguous["project"]["proj_exports"]["exports"][0]);
	caseAmbiguous["project"]["proj_exports"]["exports"][1]["id"] = "PUBLIC";
	checkInvalid(caseAmbiguous, "PUBLIC");
	const auto graph = resources.Load<RenderGraphData>();
	// Source pool changed after the original save: write the graph as a second
	// ordinary resource first, then corrupt its public ID to collide with node.
	exports.Mark(graph->GetObjectID(), "graph");
	writer.Save(path.string());
	auto differentType = ReadDocument(path);
	differentType["project"]["proj_exports"]["exports"][1]["id"] = "public";
	checkInvalid(differentType, "public");
}
} // namespace
