#include "asset/Project.hpp"
#include "asset/PinnedResourceSession.hpp"
#include "asset/AssetStore.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/ResourceImport.hpp"
#include "asset/ResourceManager.hpp"
#include "asset/ReferenceArchive.hpp"
#include "asset/components/ExportComponent.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/RenderGraphNodeData.hpp"
#include "asset/data/RenderGraphData.hpp"
#include "shader/ComputeShader.hpp"
#include "scene/Mesh.hpp"
#include "scene/DebugMesh.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/data/ImageData.hpp"

#include <gtest/gtest.h>
#include <cereal/archives/json.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <typeindex>
#include <utility>

namespace
{
namespace fs = std::filesystem;
using namespace neurus;
using Json = nlohmann::ordered_json;

struct ImportDocuments
{
	fs::path root;
	ImportDocuments()
	{
		const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
		for (int attempt = 0; attempt < 100; ++attempt)
		{
			root = fs::current_path() /
				("resource-import-" + std::to_string(stamp) + "-" + std::to_string(attempt));
			if (fs::create_directory(root)) return;
		}
		throw std::runtime_error("Could not reserve import test directory");
	}
	~ImportDocuments() { std::error_code error; fs::remove_all(root, error); }
};

Json Read(const fs::path& path)
{
	std::ifstream input(path);
	return Json::parse(input);
}

void Write(const fs::path& path, const Json& value)
{
	std::ofstream output(path);
	output << value.dump(2);
	ASSERT_TRUE(output);
}

project::Project Library(ResourceManager& resources, project::ExportComponent& exports)
{
	project::Project document;
	document.Register<project::ResourceComponent>(resources);
	document.Register<project::ExportComponent>(exports);
	return document;
}

// The only public root is locally defined in the provider. A consumer's
// external record is never itself an export definition.
struct ExternalFixture
{
	ImportDocuments files;
	fs::path provider = files.root / "provider.neurus.json";
	fs::path consumer = files.root / "consumer.neurus.json";
	int uid = 0;
	Json local;

	ExternalFixture()
	{
		ResourceManager resources;
		auto node = resources.Load<RenderGraphNodeData>("source node");
		node->payload = DataNode{"Camera"};
		uid = node->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(uid, "camera");
		Library(resources, exports).Save(provider.string());
		project::Project project;
		project.Register<project::ResourceComponent>(resources);
		project.Save(consumer.string());
		local = Read(consumer);
	}

	Json External(std::string id = "common:camera") const
	{
		Json document = local;
		auto& record = document["project"]["m_resources"]["resources_"][0];
		record.erase("data");
		record["external"] = std::move(id);
		return document;
	}
};

TEST(ResourceImportTest, ReferenceArchiveJsonRoundtripPreservesBinaryImageAndProviderFreeRestore)
{
	ImportDocuments files;
	const auto provider = files.root / "provider";
	ASSERT_TRUE(fs::create_directory(provider));
	const auto imagePath = provider / "image.png";
	{
		std::ifstream input("res/tex/rough.png", std::ios::binary);
		ASSERT_TRUE(input);
		std::ofstream output(imagePath, std::ios::binary);
		output << input.rdbuf();
		ASSERT_TRUE(output);
	}
	ResourceManager source;
	const auto image = source.Load<ImageData>(AssetStore::Open(provider).Bind("image.png"));
	ASSERT_TRUE(image->IsValid());
	const auto captured = CaptureReference(source, image->GetObjectID(), {image->GetObjectID()});
	ASSERT_EQ(captured.files.size(), 1u);
	EXPECT_EQ(captured.files.front().contents.substr(1, 3), "PNG");
	EXPECT_NE(captured.files.front().contents.find('\0'), std::string::npos);
	// PNG payload bytes include invalid UTF-8. A file with only ASCII bytes
	// would not exercise cereal's JSON string encoding for binary content.
	EXPECT_NE(captured.files.front().contents.find(static_cast<char>(0x89)), std::string::npos);
	std::ostringstream stream;
	{
		cereal::JSONOutputArchive output(stream);
		output(cereal::make_nvp("reference", captured));
	}
	ASSERT_NO_THROW((void)Json::parse(stream.str()));
	const auto encodedFile = Json::parse(stream.str()).at("reference").at("files").at(0);
	EXPECT_EQ(encodedFile.at("size"), captured.files.front().contents.size());
	EXPECT_EQ(encodedFile.at("encoded").get<std::string>().size(), captured.files.front().contents.size() * 2);
	ReferenceArchive decoded;
	{
		std::istringstream input(stream.str());
		cereal::JSONInputArchive archive(input);
		archive(cereal::make_nvp("reference", decoded));
	}
	ASSERT_EQ(decoded.files.size(), 1u);
	EXPECT_EQ(decoded.files.front().contents, captured.files.front().contents);
	EXPECT_EQ(decoded.uids, captured.uids);
	const auto malformed = [&stream](const std::string& encoded, std::size_t size)
	{
		auto json = Json::parse(stream.str());
		auto& file = json["reference"]["files"][0];
		file["encoded"] = encoded;
		file["size"] = size;
		ReferenceArchive rejected;
		std::istringstream input(json.dump());
		cereal::JSONInputArchive archive(input);
		EXPECT_THROW(archive(cereal::make_nvp("reference", rejected)), std::exception);
	};
	malformed("g0", 1); // invalid digit
	malformed("00", 2); // truncated payload
	ASSERT_GT(fs::remove_all(provider), 0u);
	ResourceManager destination;
	ASSERT_NO_THROW(RestoreReference(destination, decoded, "images:rough"));
	EXPECT_EQ(destination.ExternalId(image->GetObjectID()), "images:rough");
	const auto restored = destination.Get<ImageData>(image->GetObjectID());
	ASSERT_TRUE(restored);
	EXPECT_EQ(restored->GetPixelData(), image->GetPixelData());
	EXPECT_EQ(restored->GetWidth(), image->GetWidth());
	EXPECT_EQ(restored->GetHeight(), image->GetHeight());
	ASSERT_EQ(decoded.files.front().path, restored->GetPath());
	// Read the restored backing file via the owned asset path serialized on
	// Save As below; compare bytes rather than relying on decoded pixels alone.
	project::Project saved;
	saved.Register<project::ResourceComponent>(destination);
	const auto localized = files.root / "localized.neurus.json";
	ASSERT_NO_THROW(destination.SetExternalIdentity(image->GetObjectID(), {}));
	ASSERT_NO_THROW(saved.Save(localized.string()));
	const auto backing = files.root / restored->GetPath();
	ASSERT_TRUE(fs::is_regular_file(backing)) << backing;
	std::ifstream input(backing, std::ios::binary);
	ASSERT_TRUE(input);
	const std::string bytes(std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{});
	EXPECT_EQ(bytes, captured.files.front().contents);
}

TEST(ResourceImportTest, LocalArchiveRemovalRejectsMismatchedRegisteredTypeBeforeMutation)
{
	ResourceManager resources;
	const auto node = resources.Load<RenderGraphNodeData>("local node");
	node->payload = DataNode{"Camera"};
	const int uid = node->GetObjectID();
	const auto original = CaptureReference(resources, uid, {uid});
	ASSERT_EQ(original.records.size(), 1u);
	ASSERT_EQ(resources.RegisteredTypeName(uid), original.records.front().type);
	ReferenceArchive wrongType = original;
	wrongType.records.front().type = "neurus::MeshData";
	try
	{
		RemoveLocalAsset(resources, wrongType);
		FAIL() << "Mismatched archive type must reject removal";
	}
	catch (const LocalAssetRemovalBlocked&)
	{
		FAIL() << "A mismatched archive type is not a retryable ownership conflict";
	}
	catch (const std::invalid_argument&) {}
	EXPECT_TRUE(resources.Contains(uid));
	EXPECT_EQ(resources.Get<RenderGraphNodeData>(uid).get(), node.get());
	EXPECT_EQ(resources.RegisteredTypeName(uid), original.records.front().type);
	EXPECT_NO_THROW(RemoveLocalAsset(resources, original));
	EXPECT_FALSE(resources.Contains(uid));
}

TEST(ResourceImportTest, ExternalRecordRejectsBodyOrBadId)
{
	ExternalFixture fixture;
	{
		ResourceManager local;
		project::Project reader;
		reader.Register<project::ResourceComponent>(local);
		ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
		EXPECT_TRUE(local.Contains(fixture.uid));
	}
	const auto rejected = [&](const Json& document)
	{
		Write(fixture.consumer, document);
		ResourceManager resources;
		project::Project reader;
		reader.Register<project::ResourceComponent>(resources);
		EXPECT_THROW(reader.Load(fixture.consumer.string()), std::exception);
	};
	Json both = fixture.External();
	both["project"]["m_resources"]["resources_"][0]["data"] =
		fixture.local["project"]["m_resources"]["resources_"][0]["data"];
	rejected(both);
	Json neither = fixture.External();
	neither["project"]["m_resources"]["resources_"][0].erase("external");
	rejected(neither);
	for (const std::string& id : {"", "camera", ":camera", "common:", "common:camera:other"})
		rejected(fixture.External(id));
	rejected(fixture.External("provider:_noise"));
	Write(fixture.consumer, fixture.External("_provider:noise"));
	ResourceManager valid;
	project::Project reader;
	reader.Register<project::ResourceComponent>(valid);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	EXPECT_EQ(valid.ExternalId(fixture.uid), "_provider:noise");
}

TEST(ResourceImportTest, UnusedMissingExternalRemainsDeferred)
{
	ExternalFixture fixture;
	Write(fixture.consumer, fixture.External("missing:camera"));
	ResourceManager resources;
	project::Project reader;
	reader.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	EXPECT_TRUE(resources.Contains(fixture.uid));
	EXPECT_FALSE(resources.GetLive(fixture.uid));
	EXPECT_EQ(resources.RegisteredTypeName(fixture.uid), "neurus::RenderGraphNodeData");
}

TEST(ResourceImportTest, ResolvedExternalSavesAsReference)
{
	ExternalFixture fixture;
	Write(fixture.consumer, fixture.External("missing:camera"));
	ResourceManager resources;
	project::Project reader;
	reader.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	const auto saved = fixture.files.root / "saved.neurus.json";
	ASSERT_NO_THROW(reader.Save(saved.string()));
	const auto records = Read(saved).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 1u);
	EXPECT_EQ(records.at(0).at("external"), "missing:camera");
	EXPECT_FALSE(records.at(0).contains("data"));
	EXPECT_FALSE(resources.GetLive(fixture.uid));
	ResourceManager reopened;
	project::Project reload;
	reload.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reload.Load(saved.string()));
	EXPECT_TRUE(reopened.Contains(fixture.uid));
	EXPECT_FALSE(reopened.GetLive(fixture.uid));
}

TEST(ResourceImportTest, MaterializedExternalSavesAndReopensOnlyQualifiedReference)
{
	ExternalFixture fixture;
	Write(fixture.consumer, fixture.External("common:camera"));
	ResourceManager resources;
	project::Project reader;
	reader.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	int calls = 0;
	resources.SetExternalResolver([&](int uid, std::type_index type, const std::string& id) -> std::shared_ptr<UID>
	{
		++calls;
		EXPECT_EQ(uid, fixture.uid);
		EXPECT_EQ(type, std::type_index(typeid(RenderGraphNodeData)));
		EXPECT_EQ(id, "common:camera");
		auto node = std::make_shared<RenderGraphNodeData>("resolved");
		node->payload = DataNode{"Camera"};
		return node;
	});
	const auto materialized = resources.Get<RenderGraphNodeData>(fixture.uid);
	ASSERT_TRUE(materialized);
	EXPECT_EQ(materialized->GetObjectID(), fixture.uid);
	EXPECT_EQ(resources.Get<RenderGraphNodeData>(fixture.uid), materialized);
	EXPECT_EQ(calls, 1);
	EXPECT_EQ(resources.ExternalId(fixture.uid), "common:camera");
	const auto saved = fixture.files.root / "resolved.neurus.json";
	ASSERT_NO_THROW(reader.Save(saved.string()));
	EXPECT_EQ(calls, 1) << "saving an inspected reference must not resolve it again";
	const auto records = Read(saved).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 1u);
	EXPECT_EQ(records.at(0).at("external"), "common:camera");
	EXPECT_FALSE(records.at(0).contains("data"));
	ResourceManager reopened;
	project::Project reload;
	reload.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reload.Load(saved.string()));
	EXPECT_EQ(reopened.ExternalId(fixture.uid), "common:camera");
	EXPECT_FALSE(reopened.GetLive(fixture.uid));
	EXPECT_EQ(calls, 1);
}

TEST(ResourceImportTest, ImportedReferenceClosureSkipsTransientDependenciesUntilLocalized)
{
	ImportDocuments files;
	const auto sourcePath = files.root / "reference.comp.glsl";
	{
		std::ofstream output(sourcePath);
		output << "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
		ASSERT_TRUE(output);
	}
	ResourceManager provider;
	const auto shader = provider.Load<ComputeShader>("shader", sourcePath.string());
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	const auto node = provider.Load<RenderGraphNodeData>("node");
	node->payload = PassNode{"CustomComputePass", shader};
	ResourceManager destination;
	const auto imported = ImportResources(destination, provider, node->GetObjectID());
	ASSERT_EQ(imported.createdUids.size(), 2u);
	const int nodeUid = imported.rootUid;
	const auto ownedNode = destination.Get<RenderGraphNodeData>(nodeUid);
	ASSERT_TRUE(ownedNode && ownedNode->Pass() && ownedNode->Pass()->shader);
	const int shaderUid = ownedNode->Pass()->shader.id();
	ASSERT_NE(nodeUid, shaderUid);
	ASSERT_NO_THROW(destination.SetExternalIdentity(nodeUid, "provider:node"));
	ASSERT_NO_THROW(destination.MarkReferenceClosure(nodeUid, "provider:node", imported.createdUids));
	EXPECT_TRUE(destination.IsReadOnly(nodeUid));
	EXPECT_TRUE(destination.IsReadOnly(shaderUid));
	project::ExportComponent exports(destination);
	EXPECT_THROW(exports.Mark(shaderUid, "transient"), std::invalid_argument);
	const auto referenced = files.root / "referenced.neurus.json";
	project::Project document;
	document.Register<project::ResourceComponent>(destination);
	ASSERT_NO_THROW(document.Save(referenced.string()));
	const auto records = Read(referenced).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 1u);
	EXPECT_EQ(records.at(0).at("key"), nodeUid);
	EXPECT_EQ(records.at(0).at("external"), "provider:node");
	ASSERT_NO_THROW(destination.SetExternalIdentity(nodeUid, {}));
	EXPECT_EQ(destination.GetLive(nodeUid), ownedNode);
	EXPECT_EQ(ownedNode->Pass()->shader.id(), shaderUid);
	EXPECT_FALSE(destination.IsReadOnly(nodeUid));
	EXPECT_FALSE(destination.IsReadOnly(shaderUid));
	const auto localized = files.root / "localized.neurus.json";
	ASSERT_NO_THROW(document.Save(localized.string()));
	const auto localRecords = Read(localized).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(localRecords.size(), 2u);
	for (const auto& record : localRecords) EXPECT_FALSE(record.contains("external"));
	ASSERT_NO_THROW(destination.SetExternalIdentity(nodeUid, "provider:node"));
	EXPECT_EQ(destination.GetLive(nodeUid), ownedNode);
	EXPECT_EQ(ownedNode->Pass()->shader.id(), shaderUid);
	EXPECT_TRUE(destination.IsReadOnly(shaderUid));
	EXPECT_THROW(destination.SetExternalIdentity(nodeUid, "other:node"), std::invalid_argument);
	EXPECT_EQ(destination.ExternalId(nodeUid), "provider:node");
	ASSERT_NO_THROW(document.Save(referenced.string()));
	EXPECT_EQ(Read(referenced).at("project").at("m_resources").at("resources_").size(), 1u);
	EXPECT_TRUE(destination.Remove(nodeUid));
	EXPECT_FALSE(destination.Contains(shaderUid));
}

TEST(ResourceImportTest, InvalidReferenceClosureDoesNotChangeIdentityOrTracking)
{
	ResourceManager resources;
	const auto root = resources.Load<RenderGraphNodeData>("root");
	root->payload = DataNode{"Camera"};
	const auto dependent = resources.Load<RenderGraphNodeData>("dependent");
	dependent->payload = DataNode{"Camera"};
	const int rootUid = root->GetObjectID();
	const int dependentUid = dependent->GetObjectID();
	resources.SetExternalIdentity(rootUid, "provider:node");
	EXPECT_THROW(resources.MarkReferenceClosure(rootUid, "provider:node", {rootUid, dependentUid, 99999}),
		std::invalid_argument);
	EXPECT_EQ(resources.ExternalId(rootUid), "provider:node");
	EXPECT_FALSE(resources.IsReadOnly(dependentUid));
	EXPECT_TRUE(resources.Contains(dependentUid));
	EXPECT_THROW(resources.MarkReferenceClosure(rootUid, "other:node", {rootUid, dependentUid}),
		std::invalid_argument);
	EXPECT_FALSE(resources.IsReadOnly(dependentUid));
	ASSERT_NO_THROW(resources.MarkReferenceClosure(rootUid, "provider:node", {rootUid, dependentUid}));
	EXPECT_TRUE(resources.IsReadOnly(dependentUid));
	resources.Clear();
	EXPECT_FALSE(resources.IsReadOnly(dependentUid));
}

TEST(ResourceImportTest, LiveExternalIdentitySwitchKeepsPointerAndPersistsLocalBody)
{
	ExternalFixture fixture;
	Write(fixture.consumer, fixture.External("common:camera"));
	ResourceManager resources;
	project::Project reader;
	reader.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	resources.SetExternalResolver([](int, std::type_index, const std::string&) -> std::shared_ptr<UID>
	{
		auto node = std::make_shared<RenderGraphNodeData>("resolved node");
		node->payload = DataNode{"Camera"};
		return node;
	});
	const auto node = resources.Get<RenderGraphNodeData>(fixture.uid);
	ASSERT_TRUE(node);
	EXPECT_THROW(resources.SetExternalIdentity(fixture.uid, "provider:_bad"), std::invalid_argument);
	EXPECT_EQ(resources.ExternalId(fixture.uid), "common:camera");
	ASSERT_NO_THROW(resources.SetExternalIdentity(fixture.uid, {}));
	EXPECT_EQ(resources.GetLive(fixture.uid), node);
	EXPECT_TRUE(resources.ExternalId(fixture.uid).empty());
	const auto localPath = fixture.files.root / "localized.neurus.json";
	ASSERT_NO_THROW(reader.Save(localPath.string()));
	const auto localRecords = Read(localPath).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(localRecords.size(), 1u);
	EXPECT_TRUE(localRecords.at(0).contains("data"));
	EXPECT_FALSE(localRecords.at(0).contains("external"));
	ASSERT_NO_THROW(resources.SetExternalIdentity(fixture.uid, "common:camera"));
	EXPECT_EQ(resources.GetLive(fixture.uid), node);
	EXPECT_EQ(resources.ExternalId(fixture.uid), "common:camera");
	const auto referencePath = fixture.files.root / "restored-reference.neurus.json";
	ASSERT_NO_THROW(reader.Save(referencePath.string()));
	const auto referenceRecords = Read(referencePath).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(referenceRecords.size(), 1u);
	EXPECT_EQ(referenceRecords.at(0).at("external"), "common:camera");
	EXPECT_FALSE(referenceRecords.at(0).contains("data"));
}

TEST(ResourceImportTest, PinnedSessionBindResolvesOrdinaryProjectExternalRecord)
{
	ExternalFixture fixture;
	Write(fixture.consumer, fixture.External("common:camera"));
	auto session = std::make_shared<PinnedResourceSession>(
		std::vector<PinnedResourceDocument>{{"provider-rev",
			AssetStore::Open(fixture.files.root).Bind("provider.neurus.json"),
			std::make_shared<const Json>(Read(fixture.provider))}},
		std::vector<PinnedResourceExport>{{"common:camera", "neurus::RenderGraphNodeData",
			fixture.uid, "provider-rev"}});
	ResourceManager resources;
	project::Project reader;
	reader.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	session->Bind(resources);
	const auto node = resources.Get<RenderGraphNodeData>(fixture.uid);
	ASSERT_TRUE(node);
	EXPECT_EQ(node->GetObjectID(), fixture.uid);
	EXPECT_EQ(resources.ExternalId(fixture.uid), "common:camera");
	const auto canonical = resources.ImportSource(fixture.uid);
	ASSERT_TRUE(canonical.pool);
	EXPECT_EQ(canonical.uid, fixture.uid);
	EXPECT_NE(canonical.pool.get(), &resources);
	const auto saved = fixture.files.root / "pinned-reference.neurus.json";
	ASSERT_NO_THROW(reader.Save(saved.string()));
	const auto records = Read(saved).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 1u);
	EXPECT_EQ(records.at(0).at("external"), "common:camera");
	EXPECT_FALSE(records.at(0).contains("data"));
}

TEST(ResourceImportTest, RequestedUnavailableReferenceFailsWithoutErasureAndCanRetry)
{
	ExternalFixture fixture;
	Write(fixture.consumer, fixture.External("missing:camera"));
	ResourceManager resources;
	project::Project reader;
	reader.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(reader.Load(fixture.consumer.string()));
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		EXPECT_THROW((void)resources.Get<RenderGraphNodeData>(fixture.uid), std::exception)
			<< "each failed request must remain retryable";
		EXPECT_TRUE(resources.Contains(fixture.uid));
		EXPECT_FALSE(resources.GetLive(fixture.uid));
		EXPECT_EQ(resources.RegisteredTypeName(fixture.uid), "neurus::RenderGraphNodeData");
	}
	const auto saved = fixture.files.root / "failed-request.neurus.json";
	ASSERT_NO_THROW(reader.Save(saved.string()));
	EXPECT_EQ(Read(saved).at("project").at("m_resources").at("resources_").at(0).at("external"),
		"missing:camera");
}

TEST(ResourceImportTest, DiamondDedupAndUidCollision)
{
	ImportDocuments files;
	const auto path = files.root / "shared.comp.glsl";
	{
		std::ofstream source(path);
		source << "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
		ASSERT_TRUE(source);
	}
	ResourceManager source;
	const auto shader = source.Load<ComputeShader>("shared", path.string());
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	const auto producer = source.Load<RenderGraphNodeData>("producer");
	producer->payload = DataNode{"Camera"};
	producer->outputs.push_back({"camera", PortDirection::Output, "CameraUBO", 0, 0,
		GraphOutputTag{GraphFormat::None, GraphUsage::Logical}});
	const auto first = source.Load<RenderGraphNodeData>("first");
	first->payload = PassNode{"CustomComputePass", shader};
	first->inputs.push_back({"camera", PortDirection::Input, "CameraUBO"});
	const auto second = source.Load<RenderGraphNodeData>("second");
	second->payload = PassNode{"CustomComputePass", shader};
	second->inputs.push_back({"camera", PortDirection::Input, "CameraUBO"});
	const auto graph = source.Load<RenderGraphData>();
	const auto* start = graph->Mount(producer);
	const auto* left = graph->Mount(first);
	const auto* right = graph->Mount(second);
	ASSERT_TRUE(start && left && right);
	ASSERT_TRUE(graph->Connect(start->outputs.front().get(), left->inputs.front().get()));
	ASSERT_TRUE(graph->Connect(start->outputs.front().get(), right->inputs.front().get()));
	ResourceManager destination;
	destination.Load<UID>(); // Its UID overlaps the source shader's UID.
	const auto one = ImportResources(destination, source, graph->GetObjectID());
	ASSERT_EQ(one.uidMap.size(), 5u);
	EXPECT_EQ(one.uidMap.at(shader->GetObjectID()),
		destination.Get<RenderGraphNodeData>(one.uidMap.at(first->GetObjectID()))->Pass()->shader->GetObjectID());
	EXPECT_EQ(one.uidMap.at(shader->GetObjectID()),
		destination.Get<RenderGraphNodeData>(one.uidMap.at(second->GetObjectID()))->Pass()->shader->GetObjectID());
	EXPECT_NE(one.uidMap.at(shader->GetObjectID()), shader->GetObjectID());
	const auto two = ImportResources(destination, source, graph->GetObjectID());
	ASSERT_EQ(two.uidMap.size(), 5u);
	for (int uid : {shader->GetObjectID(), producer->GetObjectID(), first->GetObjectID(),
		second->GetObjectID(), graph->GetObjectID()})
		EXPECT_NE(one.uidMap.at(uid), two.uidMap.at(uid));
	EXPECT_EQ(destination.Size(), 11u);
}

TEST(ResourceImportTest, MultiDocumentDiamondDeduplicatesSharedExportAcrossOverlappingUids)
{
	ImportDocuments files;
	const auto shaderSource = files.root / "shared.comp.glsl";
	{
		std::ofstream output(shaderSource);
		output << "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
		ASSERT_TRUE(output);
	}
	const auto shaderPath = files.root / "shader.neurus.json";
	const auto leftPath = files.root / "left.neurus.json";
	const auto rightPath = files.root / "right.neurus.json";
	const auto graphPath = files.root / "graph.neurus.json";
	int shaderUid = 0;
	{
		ResourceManager resources;
		const auto shader = resources.Load<ComputeShader>("shared", shaderSource.string());
		ASSERT_TRUE(shader->ParseAndGenerate());
		ASSERT_TRUE(shader->CompileToSpv());
		shaderUid = shader->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(shaderUid, "shader");
		Library(resources, exports).Save(shaderPath.string());
	}
	const auto writeNode = [&](const fs::path& path, const std::string& name,
		const std::string& publicId) -> int
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>(name);
		const auto shader = resources.Load<ComputeShader>("placeholder", shaderSource.string());
		node->payload = PassNode{"CustomComputePass", shader};
		const int nodeUid = node->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(nodeUid, publicId);
		Library(resources, exports).Save(path.string());
		auto document = Read(path);
		for (auto& record : document["project"]["m_resources"]["resources_"])
			if (record.at("key") == shader->GetObjectID())
			{
				record.erase("data");
				record["external"] = "shared:shader";
			}
		Write(path, document);
		return nodeUid;
	};
	const int leftUid = writeNode(leftPath, "left", "left");
	const int rightUid = writeNode(rightPath, "right", "right");
	ASSERT_EQ(leftUid, rightUid) << "provider document UIDs must overlap";
	int graphUid = 0;
	{
		ResourceManager resources;
		const auto left = resources.Load<RenderGraphNodeData>("left");
		const auto right = resources.Load<RenderGraphNodeData>("right");
		const auto placeholderShader = resources.Load<ComputeShader>("placeholder", shaderSource.string());
		left->payload = PassNode{"CustomComputePass", placeholderShader};
		right->payload = PassNode{"CustomComputePass", placeholderShader};
		const auto graph = resources.Load<RenderGraphData>();
		ASSERT_TRUE(graph->Mount(left));
		ASSERT_TRUE(graph->Mount(right));
		graphUid = graph->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(graphUid, "graph");
		Library(resources, exports).Save(graphPath.string());
		auto document = Read(graphPath);
		for (auto& record : document["project"]["m_resources"]["resources_"])
		{
			if (record.at("key") == left->GetObjectID() || record.at("key") == right->GetObjectID())
			{
				const bool isLeft = record.at("key") == left->GetObjectID();
				record.erase("data");
				record["external"] = isLeft ? "nodes:left" : "nodes:right";
			}
		}
		// The graph's node definitions are external, so the temporary authored
		// shader is not part of this consumer's reachable resource closure.
		auto& records = document["project"]["m_resources"]["resources_"];
		for (auto it = records.begin(); it != records.end(); ++it)
			if (it->at("key") == placeholderShader->GetObjectID())
			{
				records.erase(it);
				break;
			}
		Write(graphPath, document);
	}
	const auto document = [&](const fs::path& path, const std::string& revision)
	{
		const auto filename = path.filename().generic_string();
		return PinnedResourceDocument{revision, AssetStore::Open(files.root).Bind(filename),
			std::make_shared<const Json>(Read(path))};
	};
	auto session = std::make_shared<PinnedResourceSession>(
		std::vector<PinnedResourceDocument>{document(shaderPath, "shader-rev"),
			document(leftPath, "left-rev"), document(rightPath, "right-rev"),
			document(graphPath, "graph-rev")},
		std::vector<PinnedResourceExport>{{"shared:shader", "neurus::ComputeShader", shaderUid, "shader-rev"},
			{"nodes:left", "neurus::RenderGraphNodeData", leftUid, "left-rev"},
			{"nodes:right", "neurus::RenderGraphNodeData", rightUid, "right-rev"},
			{"consumer:graph", "neurus::RenderGraphData", graphUid, "graph-rev"}});
	const auto root = session->Open("consumer:graph", "neurus::RenderGraphData");
	ResourceManager target;
	target.Load<UID>(); // Collides with the shader and both provider node UIDs.
	const auto initialSize = target.Size();
	const auto first = ImportResources(target, *root.resources, root.uid);
	EXPECT_EQ(target.Size(), initialSize + 4u) << "one graph, two nodes and one shared shader";
	const auto graph = target.Get<RenderGraphData>(first.rootUid);
	ASSERT_TRUE(graph);
	ASSERT_EQ(graph->members.size(), 2u);
	const auto copiedLeft = graph->members[0].shared();
	const auto copiedRight = graph->members[1].shared();
	ASSERT_TRUE(copiedLeft && copiedRight);
	ASSERT_TRUE(copiedLeft->Pass() && copiedRight->Pass());
	ASSERT_TRUE(copiedLeft->Pass()->shader && copiedRight->Pass()->shader);
	EXPECT_EQ(copiedLeft->Pass()->shader, copiedRight->Pass()->shader);
	EXPECT_EQ(copiedLeft->Pass()->shader, target.Get<ComputeShader>(copiedLeft->Pass()->shader->GetObjectID()));
	EXPECT_NE(copiedLeft, root.resources->GetLive(leftUid));
	const auto afterFirst = target.Size();
	const auto second = ImportResources(target, *root.resources, root.uid);
	EXPECT_EQ(target.Size(), afterFirst + 4u);
	const auto nextGraph = target.Get<RenderGraphData>(second.rootUid);
	ASSERT_TRUE(nextGraph);
	ASSERT_EQ(nextGraph->members.size(), 2u);
	ASSERT_TRUE(nextGraph->members[0].shared()->Pass());
	EXPECT_NE(copiedLeft->Pass()->shader, nextGraph->members[0].shared()->Pass()->shader);

	// Canonical import reads the defining provider pool, not the graph's cached
	// external node. Break only that provider's second branch after the first
	// branch and its shader can be registered/copied.
	const auto rightSource = session->Open("nodes:right", "neurus::RenderGraphNodeData");
	const auto definingRight = rightSource.resources->Get<RenderGraphNodeData>(rightSource.uid);
	ASSERT_TRUE(definingRight && definingRight->Pass());
	const auto healthyShader = definingRight->Pass()->shader;
	ASSERT_TRUE(healthyShader);
	const auto missing = files.root / "absent-second-branch.comp.glsl";
	ASSERT_FALSE(fs::exists(missing));
	const auto broken = rightSource.resources->Load<ComputeShader>("unavailable branch", missing.string());
	definingRight->Pass()->shader = broken;
	const ResourceImportCanonical canonical = [session](const ResourceManager& pool, int uid)
	{
		return session->Canonical(pool, uid);
	};
	const auto beforeFailedAppend = target.Size();
	const auto destination = AssetStore::CreateTransient();
	AssetCopyContext copying(destination, {}, true);
	try
	{
		(void)ImportResources(target, *root.resources, root.uid, copying, canonical);
		FAIL() << "The second branch's missing source was accepted";
	}
	catch (const std::exception& error)
	{
		EXPECT_NE(std::string(error.what()).find(missing.filename().string()), std::string::npos)
			<< error.what();
	}
	EXPECT_EQ(target.Size(), beforeFailedAppend) << "partial recursive registrations must roll back";
	for (const auto& entry : fs::recursive_directory_iterator(destination.Root()))
		EXPECT_FALSE(entry.is_regular_file()) << entry.path();
	EXPECT_TRUE(fs::is_regular_file(shaderSource)) << "source files must survive rollback";
	definingRight->Pass()->shader = healthyShader;
	const auto retried = ImportResources(target, *root.resources, root.uid, canonical);
	EXPECT_EQ(target.Size(), beforeFailedAppend + 4u);
	const auto retriedGraph = target.Get<RenderGraphData>(retried.rootUid);
	ASSERT_TRUE(retriedGraph);
	ASSERT_EQ(retriedGraph->members.size(), 2u);
	ASSERT_TRUE(retriedGraph->members[0].shared()->Pass());
	ASSERT_TRUE(retriedGraph->members[1].shared()->Pass());
	EXPECT_EQ(retriedGraph->members[0].shared()->Pass()->shader,
		retriedGraph->members[1].shared()->Pass()->shader);
}

TEST(ResourceImportTest, LocalizingOrdinaryExternalDiamondGraphKeepsRootAndOwnsSharedClosure)
{
	ImportDocuments files;
	const auto provider = files.root / "provider";
	const auto consumer = files.root / "consumer";
	ASSERT_TRUE(fs::create_directory(provider));
	ASSERT_TRUE(fs::create_directory(consumer));
	const auto sourcePath = provider / "shared.comp.glsl";
	{
		std::ofstream source(sourcePath);
		source << "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
		ASSERT_TRUE(source);
	}
	const auto shaderPath = provider / "shader.neurus.json";
	const auto leftPath = provider / "left.neurus.json";
	const auto rightPath = provider / "right.neurus.json";
	const auto graphPath = provider / "graph.neurus.json";
	int shaderUid = 0;
	{
		ResourceManager resources;
		const auto shader = resources.Load<ComputeShader>("shared", sourcePath.string());
		ASSERT_TRUE(shader->ParseAndGenerate());
		ASSERT_TRUE(shader->CompileToSpv());
		shaderUid = shader->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(shaderUid, "shader");
		Library(resources, exports).Save(shaderPath.string());
	}
	const auto writeNode = [&](const fs::path& path, const std::string& name) -> int
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>(name);
		const auto shader = resources.Load<ComputeShader>("placeholder", sourcePath.string());
		node->payload = PassNode{"CustomComputePass", shader};
		const int uid = node->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(uid, name);
		Library(resources, exports).Save(path.string());
		auto document = Read(path);
		for (auto& record : document["project"]["m_resources"]["resources_"])
			if (record.at("key") == shader->GetObjectID())
			{
				record.erase("data");
				record["external"] = "shared:shader";
			}
		Write(path, document);
		return uid;
	};
	const int leftUid = writeNode(leftPath, "left");
	const int rightUid = writeNode(rightPath, "right");
	ASSERT_EQ(leftUid, rightUid);
	int graphUid = 0;
	{
		ResourceManager resources;
		const auto left = resources.Load<RenderGraphNodeData>("left");
		const auto right = resources.Load<RenderGraphNodeData>("right");
		const auto placeholder = resources.Load<ComputeShader>("placeholder", sourcePath.string());
		left->payload = PassNode{"CustomComputePass", placeholder};
		right->payload = PassNode{"CustomComputePass", placeholder};
		const auto graph = resources.Load<RenderGraphData>();
		ASSERT_TRUE(graph->Mount(left));
		ASSERT_TRUE(graph->Mount(right));
		graph->selections.Select("right", false);
		graphUid = graph->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(graphUid, "graph");
		Library(resources, exports).Save(graphPath.string());
		auto document = Read(graphPath);
		auto& records = document["project"]["m_resources"]["resources_"];
		for (auto& record : records)
			if (record.at("key") == left->GetObjectID() || record.at("key") == right->GetObjectID())
			{
				const bool isLeft = record.at("key") == left->GetObjectID();
				record.erase("data");
				record["external"] = isLeft ? "nodes:left" : "nodes:right";
			}
		for (auto it = records.begin(); it != records.end(); ++it)
			if (it->at("key") == placeholder->GetObjectID())
			{
				records.erase(it);
				break;
			}
		Write(graphPath, document);
	}
	const auto pinned = [&](const fs::path& path, const std::string& revision)
	{
		return PinnedResourceDocument{revision, AssetStore::Open(provider).Bind(path.filename().string()),
			std::make_shared<const Json>(Read(path))};
	};
	auto session = std::make_shared<PinnedResourceSession>(
		std::vector<PinnedResourceDocument>{pinned(shaderPath, "shader-rev"),
			pinned(leftPath, "left-rev"), pinned(rightPath, "right-rev"), pinned(graphPath, "graph-rev")},
		std::vector<PinnedResourceExport>{{"shared:shader", "neurus::ComputeShader", shaderUid, "shader-rev"},
			{"nodes:left", "neurus::RenderGraphNodeData", leftUid, "left-rev"},
			{"nodes:right", "neurus::RenderGraphNodeData", rightUid, "right-rev"},
			{"consumer:graph", "neurus::RenderGraphData", graphUid, "graph-rev"}});
	const auto consumerPath = consumer / "consumer.neurus.json";
	int localUid = 0;
	{
		ResourceManager resources;
		resources.Load<UID>(); // Force destination UID collisions with the provider shader and nodes.
		localUid = resources.Load<RenderGraphData>()->GetObjectID();
		project::Project project;
		project.Register<project::ResourceComponent>(resources);
		project.Save(consumerPath.string());
		auto saved = Read(consumerPath);
		for (auto& record : saved["project"]["m_resources"]["resources_"])
			if (record.at("key") == localUid)
			{
				record.erase("data");
				record["external"] = "consumer:graph";
			}
		Write(consumerPath, saved);
	}
	ResourceManager resources;
	project::Project document;
	document.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(document.Load(consumerPath.string()));
	session->Bind(resources);
	const auto graph = resources.Get<RenderGraphData>(localUid);
	ASSERT_TRUE(graph);
	ASSERT_EQ(graph->members.size(), 2u);
	EXPECT_EQ(graph->GetObjectID(), localUid);
	EXPECT_EQ(resources.ExternalId(localUid), "consumer:graph");
	const auto referencePath = consumer / "still-referenced.neurus.json";
	ASSERT_NO_THROW(document.Save(referencePath.string()));
	const auto referenceRecords = Read(referencePath).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(referenceRecords.size(), 2u) << "transient nodes and shader must not be persisted";
	for (const auto& record : referenceRecords)
		if (record.at("key") == localUid)
		{
			EXPECT_EQ(record.at("external"), "consumer:graph");
			EXPECT_FALSE(record.contains("data"));
		}
	for (const auto& member : graph->members)
	{
		ASSERT_TRUE(member && member->Pass() && member->Pass()->shader);
		EXPECT_TRUE(resources.IsReadOnly(member.id()));
		EXPECT_TRUE(resources.IsReadOnly(member->Pass()->shader.id()));
	}
	ASSERT_NO_THROW(resources.SetExternalIdentity(localUid, {}));
	EXPECT_EQ(resources.GetLive(localUid), graph);
	EXPECT_EQ(graph->GetObjectID(), localUid);
	EXPECT_TRUE(resources.ExternalId(localUid).empty());
	ASSERT_EQ(graph->members.size(), 2u);
	const auto left = graph->members[0].shared();
	const auto right = graph->members[1].shared();
	ASSERT_TRUE(left && right && left->Pass() && right->Pass());
	ASSERT_TRUE(left->Pass()->shader && right->Pass()->shader);
	EXPECT_NE(left, right);
	EXPECT_EQ(left->Pass()->shader, right->Pass()->shader);
	EXPECT_EQ(resources.GetLive(left->GetObjectID()), left);
	EXPECT_EQ(resources.GetLive(right->GetObjectID()), right);
	const int ownedShaderUid = left->Pass()->shader.id();
	EXPECT_EQ(resources.GetLive(ownedShaderUid), left->Pass()->shader.shared());
	ASSERT_TRUE(graph->FindNode("right"));
	EXPECT_EQ(graph->NodeUid(*graph->FindNode("right")), right->GetObjectID());
	EXPECT_EQ(graph->selections.GetActiveObject(), "right");
	const auto savedPath = consumer / "localized.neurus.json";
	ASSERT_NO_THROW(document.Save(savedPath.string()));
	const auto records = Read(savedPath).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 5u) << "consumer sentinel, graph, two nodes and one shared shader";
	for (const auto& record : records) EXPECT_FALSE(record.contains("external"));
	session.reset();
	ASSERT_GT(fs::remove_all(provider), 0u);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(savedPath.string()));
	const auto restored = reopened.Get<RenderGraphData>(localUid);
	ASSERT_TRUE(restored);
	ASSERT_EQ(restored->members.size(), 2u);
	EXPECT_EQ(reopened.ExternalId(localUid), "");
	EXPECT_EQ(restored->selections.GetActiveObject(), "right");
	const auto restoredLeft = restored->members[0].shared();
	const auto restoredRight = restored->members[1].shared();
	ASSERT_TRUE(restoredLeft && restoredRight && restoredLeft->Pass() && restoredRight->Pass());
	ASSERT_TRUE(restoredLeft->Pass()->shader && restoredRight->Pass()->shader);
	EXPECT_EQ(restoredLeft->Pass()->shader, restoredRight->Pass()->shader);
	EXPECT_EQ(restoredLeft->Pass()->shader.id(), ownedShaderUid);
	EXPECT_EQ(reopened.GetLive(ownedShaderUid), restoredLeft->Pass()->shader.shared());
	const auto* restoredRightNode = restored->FindNode("right");
	ASSERT_TRUE(restoredRightNode);
	EXPECT_EQ(restored->NodeUid(*restoredRightNode), restoredRight->GetObjectID());
	const auto stage = reopened.Get<ComputeShader>(ownedShaderUid)->GetStage(ShaderType::COMPUTE);
	ASSERT_TRUE(stage.path.IsBound());
	EXPECT_TRUE(fs::is_regular_file(stage.path.Resolve()));
}

TEST(ResourceImportTest, LocalizingExternalNodeOwnsNestedShaderAfterProviderRemoval)
{
	ImportDocuments files;
	const auto provider = files.root / "provider";
	const auto consumer = files.root / "consumer";
	ASSERT_TRUE(fs::create_directory(provider));
	ASSERT_TRUE(fs::create_directory(consumer));
	const auto source = provider / "shared.comp.glsl";
	const std::string sourceBytes = "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
	{
		std::ofstream shaderFile(source);
		shaderFile << sourceBytes;
		ASSERT_TRUE(shaderFile);
	}
	const auto shaderPath = provider / "shader.neurus.json";
	const auto nodePath = provider / "node.neurus.json";
	const auto consumerPath = consumer / "consumer.neurus.json";
	int shaderUid = 0, providerNodeUid = 0, localUid = 0;
	{
		ResourceManager resources;
		const auto shader = resources.Load<ComputeShader>("shared", source.string());
		ASSERT_TRUE(shader->ParseAndGenerate());
		ASSERT_TRUE(shader->CompileToSpv());
		shaderUid = shader->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(shaderUid, "shader");
		Library(resources, exports).Save(shaderPath.string());
	}
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>("provider node");
		const auto shader = resources.Load<ComputeShader>("placeholder", source.string());
		node->payload = PassNode{"CustomComputePass", shader};
		providerNodeUid = node->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(providerNodeUid, "node");
		Library(resources, exports).Save(nodePath.string());
		auto document = Read(nodePath);
		for (auto& record : document["project"]["m_resources"]["resources_"])
			if (record.at("key") == shader->GetObjectID())
			{
				record.erase("data");
				record["external"] = "shared:shader";
			}
		Write(nodePath, document);
	}
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>("consumer placeholder");
		node->payload = DataNode{"Camera"};
		localUid = node->GetObjectID();
		project::Project document;
		document.Register<project::ResourceComponent>(resources);
		document.Save(consumerPath.string());
		auto saved = Read(consumerPath);
		auto& record = saved["project"]["m_resources"]["resources_"][0];
		record.erase("data");
		record["external"] = "nodes:node";
		Write(consumerPath, saved);
	}
	const auto pinned = [&](const fs::path& path, const std::string& revision)
	{
		return PinnedResourceDocument{revision, AssetStore::Open(provider).Bind(path.filename().string()),
			std::make_shared<const Json>(Read(path))};
	};
	auto session = std::make_shared<PinnedResourceSession>(
		std::vector<PinnedResourceDocument>{pinned(shaderPath, "shader-rev"), pinned(nodePath, "node-rev")},
		std::vector<PinnedResourceExport>{{"shared:shader", "neurus::ComputeShader", shaderUid, "shader-rev"},
			{"nodes:node", "neurus::RenderGraphNodeData", providerNodeUid, "node-rev"}});
	ResourceManager resources;
	project::Project document;
	document.Register<project::ResourceComponent>(resources);
	document.Load(consumerPath.string());
	session->Bind(resources);
	const auto node = resources.Get<RenderGraphNodeData>(localUid);
	ASSERT_TRUE(node && node->Pass() && node->Pass()->shader);
	const auto ownedShader = node->Pass()->shader.shared();
	ASSERT_TRUE(ownedShader);
	const int localShaderUid = ownedShader->GetObjectID();
	EXPECT_NE(localShaderUid, shaderUid) << "provider UID collides with the consumer node";
	EXPECT_EQ(resources.GetLive(localShaderUid), ownedShader)
		<< "first read must import the nested shader into the consumer pool";
	EXPECT_TRUE(resources.IsReadOnly(localShaderUid));
	const auto referenced = consumer / "referenced.neurus.json";
	ASSERT_NO_THROW(document.Save(referenced.string()));
	const auto referenceRecords = Read(referenced).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(referenceRecords.size(), 1u);
	EXPECT_EQ(referenceRecords.at(0).at("external"), "nodes:node");
	EXPECT_EQ(resources.ExternalId(localUid), "nodes:node");
	ASSERT_NO_THROW(resources.SetExternalIdentity(localUid, {}));
	EXPECT_EQ(resources.GetLive(localUid), node);
	EXPECT_EQ(node->GetObjectID(), localUid);
	ASSERT_TRUE(node->Pass() && node->Pass()->shader);
	EXPECT_EQ(node->Pass()->shader->GetObjectID(), localShaderUid);
	EXPECT_EQ(resources.GetLive(localShaderUid), node->Pass()->shader.shared());
	EXPECT_EQ(node->Pass()->shader.shared(), ownedShader);
	EXPECT_FALSE(resources.IsReadOnly(localShaderUid));
	EXPECT_TRUE(resources.ExternalId(localUid).empty());
	EXPECT_TRUE(resources.ExternalId(localShaderUid).empty());
	const auto localized = consumer / "localized.neurus.json";
	ASSERT_NO_THROW(document.Save(localized.string()));
	const auto records = Read(localized).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 2u) << "local node and owned shader must be persisted, without provider aliases";
	for (const auto& record : records)
		EXPECT_FALSE(record.contains("external"));
	session.reset();
	ASSERT_GT(fs::remove_all(provider), 0u);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(localized.string()));
	const auto restored = reopened.Get<RenderGraphNodeData>(localUid);
	ASSERT_TRUE(restored && restored->Pass() && restored->Pass()->shader);
	const auto restoredShader = reopened.Get<ComputeShader>(localShaderUid);
	ASSERT_TRUE(restoredShader);
	EXPECT_EQ(restored->Pass()->shader, restoredShader);
	const auto stage = restoredShader->GetStage(ShaderType::COMPUTE);
	ASSERT_TRUE(fs::is_regular_file(stage.path.Resolve()));
	std::ifstream sourceFile(stage.path.Resolve());
	EXPECT_EQ(std::string(std::istreambuf_iterator<char>(sourceFile), std::istreambuf_iterator<char>()), sourceBytes);
}

TEST(ResourceImportTest, LocalizationReplayRejectsOrRestoresDifferentOwnedShaderBytesAtomically)
{
	ImportDocuments files;
	const auto provider = files.root / "provider";
	ASSERT_TRUE(fs::create_directory(provider));
	const std::string includes = "#include \"left/common.glsl\"\n#include \"right/common.glsl\"\n";
	const std::string includeBytes = "// identical include in a distinct directory\n";
	const std::string v1 = "#version 450\n" + includes +
		"layout(local_size_x=1) in; void main() { uint version = 1u; }\n";
	const std::string v2 = "#version 450\n" + includes +
		"layout(local_size_x=1) in; void main() { uint version = 2u; }\n";
	const auto readBytes = [](const fs::path& path) {
		std::ifstream input(path, std::ios::binary);
		if (!input) throw std::runtime_error("Missing owned shader source: " + path.string());
		return std::string(std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{});
	};
	const auto writeProvider = [&](const std::string& revision, const std::string& bytes) {
		const auto revisionDir = provider / revision;
		fs::create_directory(revisionDir);
		for (const auto* directory : {"left", "right"})
		{
			fs::create_directory(revisionDir / directory);
			std::ofstream include(revisionDir / directory / "common.glsl", std::ios::binary);
			include << includeBytes;
			if (!include) throw std::runtime_error("Cannot write provider include");
		}
		const auto sourcePath = revisionDir / "shared.comp.glsl";
		{
			std::ofstream output(sourcePath, std::ios::binary);
			output << bytes;
			if (!output) throw std::runtime_error("Cannot write provider shader");
		}
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>("provider node");
		const auto shader = resources.Load<ComputeShader>("provider shader",
			(revisionDir / "shared.comp.glsl").string());
		if (!shader->ParseAndGenerate() || !shader->CompileToSpv())
			throw std::runtime_error("Cannot prepare provider shader");
		node->payload = PassNode{"CustomComputePass", shader};
		const auto path = revisionDir / "node.neurus.json";
		project::ExportComponent exports(resources);
		exports.Mark(node->GetObjectID(), "node");
		Library(resources, exports).Save(path.string());
		return std::pair{path, CaptureReference(resources, node->GetObjectID(),
			std::vector<int>{node->GetObjectID(), shader->GetObjectID()})};
	};
	const auto [v1Path, historical] = writeProvider("v1", v1);
	const auto v2Path = writeProvider("v2", v2).first;
	ASSERT_EQ(historical.uids.size(), 2u);
	ASSERT_FALSE(historical.files.empty());
	for (const auto* directory : {"left", "right"})
	{
		const auto include = std::find_if(historical.files.begin(), historical.files.end(),
			[&](const auto& file) {
				const auto path = fs::path(file.path);
				return path.filename() == "common.glsl" && path.parent_path().filename() == directory;
			});
		ASSERT_NE(include, historical.files.end()) << directory;
		EXPECT_EQ(include->contents, includeBytes);
	}
	{
		auto malformed = historical;
		const auto shaderRecord = std::find_if(malformed.records.begin(), malformed.records.end(),
			[](const auto& record) { return record.type == "neurus::ComputeShader"; });
		ASSERT_NE(shaderRecord, malformed.records.end());
		auto body = Json::parse(shaderRecord->body);
		body["data"]["m_compPath"] = "missing.comp.glsl";
		shaderRecord->body = body.dump(); // Keep the stage path, embedded code and owned files intact.
		ResourceManager destination;
		const auto beforeIds = destination.RegisteredIds();
		const auto beforeNextId = destination.NextId();
		EXPECT_THROW(RestoreLocalAsset(destination, malformed), std::exception);
		EXPECT_EQ(destination.RegisteredIds(), beforeIds);
		EXPECT_EQ(destination.NextId(), beforeNextId);
	}
	int rootUid = 0;
	const auto consumer = files.root / "consumer.neurus.json";
	{
		ResourceManager resources;
		rootUid = resources.Load<RenderGraphNodeData>("external node")->GetObjectID();
		project::Project document;
		document.Register<project::ResourceComponent>(resources);
		document.Save(consumer.string());
		auto saved = Read(consumer);
		auto& record = saved["project"]["m_resources"]["resources_"][0];
		record.erase("data");
		record["external"] = "nodes:node";
		Write(consumer, saved);
	}
	ASSERT_EQ(rootUid, historical.rootUid);
	{
		ResourceManager destination;
		project::Project document;
		document.Register<project::ResourceComponent>(destination);
		ASSERT_NO_THROW(document.Load(consumer.string()));
		auto session = std::make_shared<PinnedResourceSession>(
			std::vector<PinnedResourceDocument>{{"v1-rev", AssetStore::Open(v1Path.parent_path()).Bind(v1Path.filename().string()),
				std::make_shared<const Json>(Read(v1Path))}},
			std::vector<PinnedResourceExport>{{"nodes:node", "neurus::RenderGraphNodeData", rootUid, "v1-rev"}});
		session->Bind(destination);
		const auto node = destination.Get<RenderGraphNodeData>(rootUid);
		ASSERT_TRUE(node && node->Pass() && node->Pass()->shader);
		ASSERT_NO_THROW(ApplyLocalization(destination, historical, "nodes:node", true, false));
		EXPECT_TRUE(destination.ExternalId(rootUid).empty());
		EXPECT_EQ(destination.ReferenceClosureUids(rootUid), historical.uids);
		EXPECT_EQ(readBytes(node->Pass()->shader->GetStage(ShaderType::COMPUTE).path.Resolve()), v1);
	}
	for (const bool changedUid : {false, true})
	{
		SCOPED_TRACE(changedUid ? "new transient UID" : "same transient UID");
		ResourceManager destination;
		project::Project document;
		document.Register<project::ResourceComponent>(destination);
		ASSERT_NO_THROW(document.Load(consumer.string()));
		if (changedUid)
		{
			const auto unused = destination.Load<UID>();
			ASSERT_EQ(unused->GetObjectID(), historical.uids[1]);
			ASSERT_TRUE(destination.Remove(unused->GetObjectID()));
		}
		auto session = std::make_shared<PinnedResourceSession>(
			std::vector<PinnedResourceDocument>{{"v2-rev", AssetStore::Open(v2Path.parent_path()).Bind(v2Path.filename().string()),
				std::make_shared<const Json>(Read(v2Path))}},
			std::vector<PinnedResourceExport>{{"nodes:node", "neurus::RenderGraphNodeData", rootUid, "v2-rev"}});
		session->Bind(destination);
		const auto node = destination.Get<RenderGraphNodeData>(rootUid);
		ASSERT_TRUE(node && node->Pass() && node->Pass()->shader);
		const auto shader = node->Pass()->shader.shared();
		const auto beforeUids = destination.ReferenceClosureUids(rootUid);
		ASSERT_EQ(beforeUids.size(), 2u);
		EXPECT_EQ(beforeUids == historical.uids, !changedUid);
		const auto sourcePath = shader->GetStage(ShaderType::COMPUTE).path.Resolve();
		ASSERT_EQ(readBytes(sourcePath), v2);
		const auto beforeFiles = CaptureLocalization(destination, rootUid).files;
		ASSERT_FALSE(beforeFiles.empty());
		const auto beforeIds = destination.RegisteredIds();
		const auto beforeSize = destination.Size();
		const auto beforeNextId = destination.NextId();
		bool rejected = false;
		try { ApplyLocalization(destination, historical, "nodes:node", true, false); }
		catch (const std::exception&) { rejected = true; }
		EXPECT_EQ(destination.GetLive(rootUid), node) << "replay must retain the root pointer";
		if (rejected)
		{
			EXPECT_EQ(destination.RegisteredIds(), beforeIds);
			EXPECT_EQ(destination.Size(), beforeSize);
			EXPECT_EQ(destination.NextId(), beforeNextId);
			EXPECT_EQ(destination.ReferenceClosureUids(rootUid), beforeUids);
			EXPECT_EQ(destination.ExternalId(rootUid), "nodes:node");
			ASSERT_TRUE(node->Pass() && node->Pass()->shader);
			EXPECT_EQ(node->Pass()->shader.shared(), shader);
			EXPECT_EQ(shader->GetObjectID(), beforeUids[1]);
			EXPECT_EQ(destination.GetLive(beforeUids[1]), shader);
			EXPECT_EQ(readBytes(sourcePath), v2);
			const auto afterFiles = CaptureLocalization(destination, rootUid).files;
			ASSERT_EQ(afterFiles.size(), beforeFiles.size());
			for (size_t i = 0; i < beforeFiles.size(); ++i)
			{
				EXPECT_EQ(afterFiles[i].path, beforeFiles[i].path);
				EXPECT_EQ(afterFiles[i].contents, beforeFiles[i].contents);
			}
		}
		else
		{
			EXPECT_EQ(destination.ReferenceClosureUids(rootUid), historical.uids);
			EXPECT_TRUE(destination.ExternalId(rootUid).empty());
			ASSERT_TRUE(node->Pass() && node->Pass()->shader);
			const auto restored = node->Pass()->shader.shared();
			EXPECT_EQ(restored->GetObjectID(), historical.uids[1]);
			EXPECT_EQ(destination.GetLive(historical.uids[1]), restored);
			EXPECT_EQ(readBytes(restored->GetStage(ShaderType::COMPUTE).path.Resolve()), v1)
				<< "success must restore the archived v1 file, not silently localize v2";
			const auto after = CaptureReference(destination, rootUid, historical.uids);
			ASSERT_EQ(after.files.size(), historical.files.size());
			for (const auto& file : historical.files)
			{
				const auto found = std::find_if(after.files.begin(), after.files.end(),
					[&](const auto& candidate) { return candidate.path == file.path; });
				ASSERT_NE(found, after.files.end()) << file.path;
				EXPECT_EQ(found->contents, file.contents) << file.path;
			}
		}
	}
}

TEST(ResourceImportTest, DebugMeshLocalizationReplayRemapsUnchangedGeometryToHistoricalUid)
{
	ImportDocuments files;
	const auto provider = files.root / "provider";
	ASSERT_TRUE(fs::create_directory(provider));
	const auto obj = provider / "triangle.obj";
	const std::string geometryBytes = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
	{
		std::ofstream output(obj, std::ios::binary);
		output << geometryBytes;
		ASSERT_TRUE(output);
	}
	const auto providerPath = provider / "debug.neurus.json";
	int providerUid = 0;
	{
		ResourceManager resources;
		const auto data = resources.Load<MeshData>(AssetStore::Open(provider).Bind("triangle.obj"));
		ASSERT_EQ(data->GetVertexCount(), 3u);
		const auto mesh = resources.Load<DebugMesh>(data);
		providerUid = mesh->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(providerUid, "debug");
		Library(resources, exports).Save(providerPath.string());
	}
	const auto consumer = files.root / "consumer.neurus.json";
	int rootUid = 0;
	{
		ResourceManager resources;
		rootUid = resources.Load<DebugMesh>()->GetObjectID();
		project::Project document;
		document.Register<project::ResourceComponent>(resources);
		document.Save(consumer.string());
		auto saved = Read(consumer);
		auto& record = saved["project"]["m_resources"]["resources_"][0];
		record.erase("data");
		record["external"] = "shapes:debug";
		Write(consumer, saved);
	}
	const auto makeSession = [&] {
		return std::make_shared<PinnedResourceSession>(
			std::vector<PinnedResourceDocument>{{"debug-rev",
				AssetStore::Open(provider).Bind(providerPath.filename().string()),
				std::make_shared<const Json>(Read(providerPath))}},
			std::vector<PinnedResourceExport>{{"shapes:debug", "neurus::DebugMesh", providerUid, "debug-rev"}});
	};
	ReferenceArchive historical;
	{
		ResourceManager original;
		project::Project document;
		document.Register<project::ResourceComponent>(original);
		ASSERT_NO_THROW(document.Load(consumer.string()));
		auto session = makeSession();
		session->Bind(original);
		const auto mesh = original.Get<DebugMesh>(rootUid);
		ASSERT_TRUE(mesh && mesh->o_mesh);
		historical = CaptureLocalization(original, rootUid);
	}
	ASSERT_EQ(historical.uids.size(), 2u);
	ResourceManager destination;
	project::Project document;
	document.Register<project::ResourceComponent>(destination);
	ASSERT_NO_THROW(document.Load(consumer.string()));
	const auto unused = destination.Load<UID>();
	ASSERT_EQ(unused->GetObjectID(), historical.uids[1]);
	ASSERT_TRUE(destination.Remove(unused->GetObjectID()));
	auto session = makeSession();
	session->Bind(destination);
	const auto mesh = destination.Get<DebugMesh>(rootUid);
	ASSERT_TRUE(mesh && mesh->o_mesh);
	const auto data = mesh->o_mesh.shared();
	const auto transientUid = data->GetObjectID();
	ASSERT_NE(transientUid, historical.uids[1]);
	ASSERT_EQ(destination.GetLive(transientUid), data);
	ASSERT_EQ(data->GetVertexCount(), 3u);
	ASSERT_EQ(data->GetIndexCount(), 3u);
	ASSERT_NO_THROW(ApplyLocalization(destination, historical, "shapes:debug", true, false));
	EXPECT_EQ(destination.GetLive(rootUid), mesh);
	EXPECT_EQ(mesh->GetObjectID(), rootUid);
	EXPECT_TRUE(destination.ExternalId(rootUid).empty());
	EXPECT_EQ(destination.ReferenceClosureUids(rootUid), historical.uids);
	ASSERT_TRUE(mesh->o_mesh);
	EXPECT_EQ(mesh->o_mesh.shared(), data);
	EXPECT_EQ(mesh->o_mesh.id(), historical.uids[1]);
	EXPECT_EQ(destination.GetLive(historical.uids[1]), data);
	EXPECT_FALSE(destination.Contains(transientUid));
	EXPECT_EQ(data->GetVertexCount(), 3u);
	EXPECT_EQ(data->GetIndexCount(), 3u);
	const auto localized = CaptureReference(destination, rootUid, historical.uids);
	ASSERT_EQ(localized.files.size(), historical.files.size());
	ASSERT_EQ(localized.files.size(), 1u);
	EXPECT_EQ(localized.files.front().contents, geometryBytes);
	EXPECT_EQ(localized.files.front().contents, historical.files.front().contents);
}

TEST(ResourceImportTest, BoundExternalMeshOwnsGeometryOnFirstReadAndLocalizesInPlace)
{
	ImportDocuments files;
	const auto provider = files.root / "provider";
	const auto consumer = files.root / "consumer";
	ASSERT_TRUE(fs::create_directory(provider));
	ASSERT_TRUE(fs::create_directory(consumer));
	const auto obj = provider / "triangle.obj";
	{
		std::ofstream output(obj);
		output << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
		ASSERT_TRUE(output);
	}
	const auto providerPath = provider / "mesh.neurus.json";
	const auto consumerPath = consumer / "consumer.neurus.json";
	int meshUid = 0, geometryUid = 0;
	{
		ResourceManager resources;
		const auto geometry = resources.Load<MeshData>(AssetStore::Open(provider).Bind("triangle.obj"));
		ASSERT_EQ(geometry->GetVertexCount(), 3u);
		const auto mesh = resources.Load<Mesh>(geometry);
		meshUid = mesh->GetObjectID();
		geometryUid = geometry->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(meshUid, "mesh");
		Library(resources, exports).Save(providerPath.string());
	}
	int localUid = 0;
	{
		ResourceManager resources;
		resources.Load<UID>(); // Collides with the provider's geometry UID.
		localUid = resources.Load<Mesh>()->GetObjectID();
		project::Project document;
		document.Register<project::ResourceComponent>(resources);
		document.Save(consumerPath.string());
		auto saved = Read(consumerPath);
		for (auto& record : saved["project"]["m_resources"]["resources_"])
			if (record.at("key") == localUid)
			{
				record.erase("data");
				record["external"] = "shapes:mesh";
			}
		Write(consumerPath, saved);
	}
	auto session = std::make_shared<PinnedResourceSession>(
		std::vector<PinnedResourceDocument>{{"mesh-rev", AssetStore::Open(provider).Bind("mesh.neurus.json"),
			std::make_shared<const Json>(Read(providerPath))}},
		std::vector<PinnedResourceExport>{{"shapes:mesh", "neurus::Mesh", meshUid, "mesh-rev"}});
	ResourceManager resources;
	project::Project document;
	document.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(document.Load(consumerPath.string()));
	session->Bind(resources);
	const auto mesh = resources.Get<Mesh>(localUid);
	ASSERT_TRUE(mesh && mesh->o_mesh);
	const auto geometry = mesh->o_mesh.shared();
	const int ownedUid = mesh->o_mesh.id();
	EXPECT_NE(ownedUid, geometryUid);
	EXPECT_EQ(resources.GetLive(ownedUid), geometry);
	EXPECT_TRUE(resources.IsReadOnly(localUid));
	EXPECT_TRUE(resources.IsReadOnly(ownedUid));
	const auto referencePath = consumer / "reference.neurus.json";
	ASSERT_NO_THROW(document.Save(referencePath.string()));
	const auto referenced = Read(referencePath).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(referenced.size(), 2u) << "only the sentinel and external mesh are persistent";
	for (const auto& record : referenced)
		if (record.at("key") == localUid) EXPECT_EQ(record.at("external"), "shapes:mesh");
	ASSERT_NO_THROW(resources.SetExternalIdentity(localUid, {}));
	EXPECT_EQ(resources.GetLive(localUid), mesh);
	EXPECT_EQ(mesh->GetObjectID(), localUid);
	EXPECT_EQ(mesh->o_mesh.id(), ownedUid);
	EXPECT_EQ(resources.GetLive(ownedUid), geometry);
	EXPECT_FALSE(resources.IsReadOnly(ownedUid));
	const auto localized = consumer / "localized.neurus.json";
	ASSERT_NO_THROW(document.Save(localized.string()));
	const auto records = Read(localized).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 3u);
	for (const auto& record : records) EXPECT_FALSE(record.contains("external"));
	session.reset();
	ASSERT_GT(fs::remove_all(provider), 0u);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(localized.string()));
	const auto restored = reopened.Get<Mesh>(localUid);
	ASSERT_TRUE(restored && restored->o_mesh);
	EXPECT_EQ(restored->o_mesh.id(), ownedUid);
	EXPECT_EQ(reopened.GetLive(ownedUid), restored->o_mesh.shared());
	EXPECT_EQ(restored->o_mesh->GetVertexCount(), 3u);
}

TEST(ResourceImportTest, SaveAsDoesNotRequestUnusedUnavailableExternalShader)
{
	ImportDocuments files;
	const auto original = files.root / "original.neurus.json";
	const auto relocated = files.root / "other" / "saved.neurus.json";
	ASSERT_TRUE(fs::create_directory(relocated.parent_path()));
	const auto sourcePath = files.root / "unused.comp.glsl";
	{
		std::ofstream output(sourcePath);
		output << "#version 450\nlayout(local_size_x=1) in; void main() {}\n";
		ASSERT_TRUE(output);
	}
	int shaderUid = 0, nodeUid = 0;
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>("unused local node");
		nodeUid = node->GetObjectID();
		const auto shader = resources.Load<ComputeShader>("unavailable", sourcePath.string());
		shaderUid = shader->GetObjectID();
		node->payload = PassNode{"CustomComputePass", shader};
		project::Project document;
		document.Register<project::ResourceComponent>(resources);
		document.Save(original.string());
		auto saved = Read(original);
		for (auto& record : saved["project"]["m_resources"]["resources_"])
			if (record.at("key") == shaderUid)
			{
				record.erase("data");
				record["external"] = "unavailable:shader";
			}
		Write(original, saved);
	}
	ResourceManager resources;
	project::Project document;
	document.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(document.Load(original.string()));
	int requests = 0;
	resources.SetExternalResolver([&](int, std::type_index, const std::string&) -> std::shared_ptr<UID>
	{
		++requests;
		throw ExternalResolutionError("provider unavailable");
	});
	ASSERT_FALSE(resources.GetLive(nodeUid));
	ASSERT_FALSE(resources.GetLive(shaderUid));
	ASSERT_NO_THROW(document.Save(relocated.string()));
	EXPECT_EQ(requests, 0);
	EXPECT_FALSE(resources.GetLive(nodeUid));
	EXPECT_FALSE(resources.GetLive(shaderUid));
	const auto records = Read(relocated).at("project").at("m_resources").at("resources_");
	ASSERT_EQ(records.size(), 2u);
	bool sawLocalNode = false, sawExternalShader = false;
	for (const auto& record : records)
	{
		if (record.at("key") == nodeUid)
		{
			sawLocalNode = true;
			EXPECT_TRUE(record.contains("data"));
			EXPECT_FALSE(record.contains("external"));
			EXPECT_NE(record.at("data").dump().find(std::to_string(shaderUid)), std::string::npos)
				<< "the local node must retain its unresolved external shader UID";
		}
		if (record.at("key") == shaderUid)
		{
			sawExternalShader = true;
			EXPECT_EQ(record.at("external"), "unavailable:shader");
			EXPECT_FALSE(record.contains("data"));
		}
	}
	EXPECT_TRUE(sawLocalNode);
	EXPECT_TRUE(sawExternalShader);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(relocated.string()));
	EXPECT_TRUE(reopened.Contains(nodeUid));
	EXPECT_FALSE(reopened.GetLive(nodeUid));
	EXPECT_EQ(reopened.ExternalId(shaderUid), "unavailable:shader");
	EXPECT_FALSE(reopened.GetLive(shaderUid));
}

TEST(ResourceImportTest, CrossDocumentCycleRetryAndDiagnostics)
{
	ResourceManager first, second;
	first.RegisterExternal(1, typeid(RenderGraphNodeData), "first:node");
	second.RegisterExternal(1, typeid(RenderGraphNodeData), "second:node");
	int firstCalls = 0, secondCalls = 0;
	first.SetExternalResolver([&](int, std::type_index, const std::string&) -> std::shared_ptr<UID>
	{
		++firstCalls;
		return second.Get<RenderGraphNodeData>(1);
	});
	second.SetExternalResolver([&](int, std::type_index, const std::string&) -> std::shared_ptr<UID>
	{
		++secondCalls;
		return first.Get<RenderGraphNodeData>(1);
	});
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		try
		{
			(void)first.Get<RenderGraphNodeData>(1);
			FAIL() << "Cross-document reference cycle was accepted";
		}
		catch (const std::exception& error)
		{
			const std::string message = error.what();
			EXPECT_NE(message.find("first:node"), std::string::npos) << message;
			EXPECT_NE(message.find("second:node"), std::string::npos) << message;
		}
		EXPECT_TRUE(first.Contains(1));
		EXPECT_TRUE(second.Contains(1));
		EXPECT_FALSE(first.GetLive(1));
		EXPECT_FALSE(second.GetLive(1));
	}
	EXPECT_EQ(firstCalls, 2);
	EXPECT_EQ(secondCalls, 2);

	// A missing nested provider must report the entire chain and be retryable.
	second.SetExternalResolver([&](int, std::type_index, const std::string&) -> std::shared_ptr<UID>
	{
		throw std::runtime_error("Missing provider third:missing via second:node");
	});
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		try
		{
			(void)first.Get<RenderGraphNodeData>(1);
			FAIL() << "Missing nested provider was accepted";
		}
		catch (const std::exception& error)
		{
			const std::string message = error.what();
			for (const std::string& id : {"first:node", "second:node", "third:missing"})
				EXPECT_NE(message.find(id), std::string::npos) << message;
		}
		EXPECT_TRUE(first.Contains(1));
		EXPECT_TRUE(second.Contains(1));
	}
	// A provider returning the wrong registered type must never cache an object.
	second.SetExternalResolver([](int, std::type_index, const std::string&) -> std::shared_ptr<UID>
	{
		return std::make_shared<RenderGraphData>();
	});
	EXPECT_THROW((void)first.Get<RenderGraphNodeData>(1), std::exception);
	EXPECT_FALSE(first.GetLive(1));
	EXPECT_FALSE(second.GetLive(1));
	EXPECT_EQ(first.ExternalId(1), "first:node");
	EXPECT_EQ(second.ExternalId(1), "second:node");
}

TEST(ResourceImportTest, PinnedTransitiveMissingOrWrongTypeReportsChainAndRetriesCleanly)
{
	ImportDocuments files;
	const auto nodePath = files.root / "node.neurus.json";
	const auto graphPath = files.root / "graph.neurus.json";
	const auto wrongPath = files.root / "wrong.neurus.json";
	int nodeUid = 0, graphUid = 0, wrongUid = 0;
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>("provider node");
		node->payload = DataNode{"Camera"};
		node->outputs.push_back({"camera", PortDirection::Output, "CameraUBO", 0, 0,
			GraphOutputTag{GraphFormat::None, GraphUsage::Logical}});
		nodeUid = node->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(nodeUid, "node");
		Library(resources, exports).Save(nodePath.string());
	}
	{
		ResourceManager resources;
		const auto node = resources.Load<RenderGraphNodeData>("provider node");
		node->payload = DataNode{"Camera"};
		node->outputs.push_back({"camera", PortDirection::Output, "CameraUBO", 0, 0,
			GraphOutputTag{GraphFormat::None, GraphUsage::Logical}});
		const auto graph = resources.Load<RenderGraphData>();
		ASSERT_TRUE(graph->Mount(node));
		graphUid = graph->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(graphUid, "graph");
		Library(resources, exports).Save(graphPath.string());
		auto document = Read(graphPath);
		for (auto& record : document["project"]["m_resources"]["resources_"])
			if (record.at("key") == node->GetObjectID())
			{
				record.erase("data");
				record["external"] = "nodes:node";
			}
		Write(graphPath, document);
	}
	{
		ResourceManager resources;
		const auto wrong = resources.Load<RenderGraphData>();
		wrongUid = wrong->GetObjectID();
		project::ExportComponent exports(resources);
		exports.Mark(wrongUid, "wrong");
		Library(resources, exports).Save(wrongPath.string());
		ASSERT_EQ(Read(wrongPath).at("project").at("m_resources").at("resources_").at(0).at("type"),
			"neurus::RenderGraphData") << "the nested node must target an actual wrong registered type";
	}
	const auto pinned = [&](const fs::path& path, const std::string& revision)
	{
		return PinnedResourceDocument{revision, AssetStore::Open(files.root).Bind(path.filename().string()),
			std::make_shared<const Json>(Read(path))};
	};
	const auto makeSession = [&](bool healthy)
	{
		std::vector<PinnedResourceDocument> documents{pinned(graphPath, "graph-rev"),
			pinned(nodePath, "node-rev"), pinned(wrongPath, "wrong-rev")};
		std::vector<PinnedResourceExport> exports{
			{"consumer:graph", "neurus::RenderGraphData", graphUid, "graph-rev"},
			{"nodes:node", "neurus::RenderGraphNodeData", nodeUid, "node-rev"},
			{"wrong:wrong", "neurus::RenderGraphData", wrongUid, "wrong-rev"}};
		if (!healthy) exports.erase(exports.begin() + 1);
		return std::make_shared<PinnedResourceSession>(std::move(documents), std::move(exports));
	};
	const auto consumerPath = files.root / "consumer.neurus.json";
	int consumerUid = 0;
	{
		ResourceManager resources;
		consumerUid = resources.Load<RenderGraphData>()->GetObjectID();
		project::Project document;
		document.Register<project::ResourceComponent>(resources);
		document.Save(consumerPath.string());
		auto saved = Read(consumerPath);
		auto& record = saved["project"]["m_resources"]["resources_"][0];
		record.erase("data");
		record["external"] = "consumer:graph";
		Write(consumerPath, saved);
	}
	for (const bool wrongType : {false, true})
	{
		ResourceManager destination;
		project::Project document;
		document.Register<project::ResourceComponent>(destination);
		ASSERT_NO_THROW(document.Load(consumerPath.string()));
		if (wrongType)
		{
			auto graph = Read(graphPath);
			for (auto& record : graph["project"]["m_resources"]["resources_"])
				if (record.contains("external")) record["external"] = "wrong:wrong";
			Write(graphPath, graph);
		}
		auto failing = makeSession(wrongType);
		failing->Bind(destination);
		for (int attempt = 0; attempt < 2; ++attempt)
		{
			try
			{
				(void)destination.Get<RenderGraphData>(consumerUid);
				FAIL() << "Transitive pinned reference unexpectedly resolved";
			}
			catch (const std::exception& error)
			{
				const std::string diagnostic = error.what();
				EXPECT_NE(diagnostic.find("consumer:graph"), std::string::npos) << diagnostic;
				EXPECT_NE(diagnostic.find(wrongType ? "wrong:wrong" : "nodes:node"),
					std::string::npos) << diagnostic;
				if (wrongType)
					EXPECT_NE(diagnostic.find("type"), std::string::npos) << diagnostic;
			}
			EXPECT_EQ(destination.Size(), 1u);
			EXPECT_FALSE(destination.GetLive(consumerUid));
			EXPECT_EQ(destination.ExternalId(consumerUid), "consumer:graph");
		}
		if (wrongType)
		{
			auto graph = Read(graphPath);
			for (auto& record : graph["project"]["m_resources"]["resources_"])
				if (record.contains("external")) record["external"] = "nodes:node";
			Write(graphPath, graph);
		}
		auto healthy = makeSession(true);
		healthy->Bind(destination);
		const auto restored = destination.Get<RenderGraphData>(consumerUid);
		ASSERT_TRUE(restored);
		ASSERT_EQ(restored->members.size(), 1u);
		EXPECT_EQ(destination.GetLive(restored->members[0].id()), restored->members[0].shared());
		EXPECT_EQ(destination.Size(), 2u);
	}
}
} // namespace
