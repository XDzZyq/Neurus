#include "asset/Project.hpp"
#include "asset/AssetCopyContext.hpp"
#include "asset/detail/ProjectSaveIO.hpp"
#include "asset/AssetStore.hpp"
#include "asset/Serializable.hpp"
#include "asset/components/ResourceComponent.hpp"
#include "asset/data/MeshData.hpp"
#include "asset/ResourceManager.hpp"
#include "scene/Camera.hpp"
#include "scene/Light.hpp"
#include "scene/Mesh.hpp"
#include "scene/Sprite.hpp"
#include "shader/BuiltInRenderData.hpp"
#include "shader/ComputeShader.hpp"
#include "shader/RenderShader.hpp"
#include "shader/registrations/ShaderRegistration.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>

namespace
{
using namespace neurus;
using Json = nlohmann::ordered_json;
namespace fs = std::filesystem;

TEST(ProjectRoundtrip, MeshShaderReferenceRoundTripsAsScalarUid)
{

	ResourceManager source;
	const auto first = source.Load<Mesh>();
	const auto second = source.Load<Mesh>();
	const auto unbound = source.Load<Mesh>();
	const auto shader = source.Load<RenderShader>("Shared",
		ShaderData::ResolveSourcePath("res/shaders/render/gbuffer.vert.glsl"),
		ShaderData::ResolveSourcePath("res/shaders/render/gbuffer.frag.glsl"));
	ASSERT_TRUE(shader->ParseAndGenerate());
	ASSERT_TRUE(shader->CompileToSpv());
	first->o_shader = shader;
	second->o_shader = shader;

	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	auto& records = document.at("m_resources").at("resources_");
	const int shaderId = shader->GetObjectID();
	auto shaderRecord = std::find_if(records.begin(), records.end(),
		[&](const Json& entry) { return entry.at("key") == shaderId; });
	ASSERT_NE(shaderRecord, records.end());
	// Place the shader after the meshes that reference it.
	std::rotate(shaderRecord, std::next(shaderRecord), records.end());
	for (auto record = records.begin(); record != std::prev(records.end()); ++record)
	{
		const auto& data = record->at("data");
		if (record->at("key") == unbound->GetObjectID())
			EXPECT_FALSE(data.contains("o_shaderId"));
		else
			EXPECT_EQ(data.at("o_shaderId"), shaderId);
	}
	const std::string saved = document.dump();
	auto check = [&](const ResourceManager& pool)
	{
		const auto a = pool.Get<Mesh>(first->GetObjectID());
		const auto b = pool.Get<Mesh>(second->GetObjectID());
		const auto c = pool.Get<Mesh>(unbound->GetObjectID());
		ASSERT_TRUE(a && b && c);
		ASSERT_NE(a->GetShader(), nullptr);
		EXPECT_EQ(a->GetShader(), b->GetShader());
		EXPECT_EQ(a->GetShader(), pool.Get<RenderShader>(shaderId).get());
		EXPECT_EQ(c->GetShader(), nullptr);
	};
	ResourceManager indexed;
	project::ResourceComponent(indexed).LoadJson(saved);
	EXPECT_FALSE(indexed.GetLive(shaderId));
	check(indexed);

}

TEST(ProjectRoundtrip, SaveAsPreservesLiveEditsAndUnloadedRecords)
{
	const fs::path directory = "mixed-pool-" +
		std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
	ASSERT_TRUE(fs::create_directory(directory));
	struct Cleanup
	{
		fs::path directory;
		~Cleanup() { std::error_code ec; fs::remove_all(directory, ec); }
	} cleanup{directory};
	const auto original = directory / "original.neurus.json";
	const auto copy = directory / "copies" / "edited.neurus.json";
	fs::create_directory(copy.parent_path());
	const auto obj = directory / "triangle.obj";
	{
		std::ofstream file(obj);
		file << "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
		ASSERT_TRUE(file);
	}

	int editedId, renamedId, removedLiveId, removedDeferredId, firstMeshId, secondMeshId, geometryId, plainId;
	{
		ResourceManager source;
		editedId = source.Load<Camera>()->GetObjectID();
		renamedId = source.Load<Camera>()->GetObjectID();
		removedLiveId = source.Load<Camera>()->GetObjectID();
		removedDeferredId = source.Load<Camera>()->GetObjectID();
		const auto geometry = source.Load<MeshData>(obj.generic_string());
		ASSERT_EQ(geometry->GetVertexCount(), 3u);
		geometryId = geometry->GetObjectID();
		const auto firstMesh = source.Load<Mesh>();
		firstMesh->o_mesh = geometry;
		firstMeshId = firstMesh->GetObjectID();
		secondMeshId = source.Load<Mesh>(geometry)->GetObjectID();
		plainId = source.Load<UID>()->GetObjectID();
		project::Project writer;
		writer.Register<project::ResourceComponent>(source);
		writer.Save(original.string());
	}
	ResourceManager pool;
	{
		project::Project reader;
		reader.Register<project::ResourceComponent>(pool);
		reader.Load(original.string());
	}
	ASSERT_TRUE(fs::remove(original));
	const auto edited = pool.Get<Camera>(editedId);
	ASSERT_TRUE(edited);
	edited->cam_pers = 37.0f;
	EXPECT_EQ(pool.SetName(renamedId, "Inspection camera"), "Inspection camera");
	ASSERT_TRUE(pool.Get<Camera>(removedLiveId));
	ASSERT_FALSE(pool.GetLive(removedDeferredId));
	ASSERT_TRUE(pool.Remove(removedLiveId));
	ASSERT_TRUE(pool.Remove(removedDeferredId));
	for (int id : {renamedId, firstMeshId, secondMeshId, geometryId, plainId})
		EXPECT_FALSE(pool.GetLive(id));
	{
		project::Project writer;
		writer.Register<project::ResourceComponent>(pool);
		writer.Save(copy.string());
	}
	for (int id : {renamedId, firstMeshId, secondMeshId, geometryId, plainId})
		EXPECT_FALSE(pool.GetLive(id));

	auto checkRestored = [&](const ResourceManager& restored)
	{
		ASSERT_EQ(restored.Size(), 6u);
		EXPECT_FALSE(restored.Contains(removedLiveId));
		EXPECT_FALSE(restored.Contains(removedDeferredId));
		const auto camera = restored.Get<Camera>(editedId);
		ASSERT_TRUE(camera);
		EXPECT_FLOAT_EQ(camera->cam_pers, 37.0f);
		const auto named = restored.GetByName<Camera>("Inspection camera");
		ASSERT_TRUE(named);
		EXPECT_EQ(named->o_name, "Inspection camera");
		EXPECT_EQ(named->GetObjectID(), renamedId);
		EXPECT_EQ(named, restored.Get<Camera>(renamedId));
		const auto first = restored.Get<Mesh>(firstMeshId);
		const auto second = restored.Get<Mesh>(secondMeshId);
		ASSERT_TRUE(first && second);
		ASSERT_TRUE(first->o_mesh);
		EXPECT_EQ(first->o_mesh.get(), second->o_mesh.get());
		EXPECT_EQ(first->o_mesh.shared(), restored.Get<MeshData>(geometryId));
		EXPECT_EQ(first->o_mesh->GetVertexCount(), 3u);
		ASSERT_TRUE(restored.Get<UID>(plainId));
	};
	ResourceManager reopened;
	{
		project::Project reader;
		reader.Register<project::ResourceComponent>(reopened);
		reader.Load(copy.string());
	}
	checkRestored(reopened);

	Json saved;
	std::ifstream(copy) >> saved;
	const auto& component = saved.at("project");
	std::set<int> keys;
	for (const auto& entry : component.at("m_resources").at("resources_"))
	{
		EXPECT_EQ(entry.size(), 3u);
		EXPECT_TRUE(entry.at("type").is_string());
		EXPECT_EQ(entry.at("data").dump().find("\"o_id\""), std::string::npos);
		EXPECT_TRUE(keys.insert(entry.at("key").get<int>()).second);
	}
}

TEST(ProjectRoundtrip, RecursiveLookupRejectsSelfReferenceAndKeepsIndependentResource)
{
	ResourceManager source;
	const auto mesh = source.Load<Mesh>();
	const auto camera = source.Load<Camera>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	const int meshId = mesh->GetObjectID();
	for (auto& record : document.at("m_resources").at("resources_"))
		if (record.at("key") == meshId)
			record.at("data")["o_meshDataId"] = meshId;

	ResourceManager restored;
	project::ResourceComponent(restored).LoadJson(document.dump());
	ASSERT_TRUE(restored.Contains(meshId));
	EXPECT_FALSE(restored.Get<Mesh>(meshId));
	EXPECT_FALSE(restored.Contains(meshId));
	EXPECT_TRUE(restored.Get<Camera>(camera->GetObjectID()));
}

TEST(ProjectRoundtrip, DuplicateUidsFailTheLoad)
{
	ResourceManager source;
	const auto camera = source.Load<Camera>();
	camera->cam_pers = 37.0f;
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	auto& records = document.at("m_resources").at("resources_");
	auto duplicate = records.front();
	duplicate["data"]["cam_pers"] = 54.0f;
	records.push_back(std::move(duplicate));

	ResourceManager restored;
	try
	{
		project::ResourceComponent(restored).LoadJson(document.dump());
		FAIL() << "a duplicate UID must fail the load";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("duplicate resource UID"), std::string::npos)
			<< error.what();
	}
}

TEST(ProjectRoundtrip, InvalidKeyFailsTheLoad)
{

	ResourceManager source;
	const int broken = source.Load<Camera>()->GetObjectID();
	const int valid = source.Load<Camera>()->GetObjectID();
	std::ostringstream original;
	{
		cereal::JSONOutputArchive archive(original);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(original.str());
	for (auto& entry : document.at("m_resources").at("resources_"))
		if (entry.at("key") == broken)
			entry.at("key") = -1;

	ResourceManager pool;
	project::ResourceComponent restored(pool);
	EXPECT_THROW(restored.LoadJson(document.dump()), std::runtime_error);
	EXPECT_FALSE(pool.Contains(valid));
}

TEST(ProjectRoundtrip, RecordWithKeyZeroFailsTheLoad)
{

	ResourceManager source;
	const int valid = source.Load<Camera>()->GetObjectID();
	std::ostringstream original;
	{
		cereal::JSONOutputArchive archive(original);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(original.str());
	for (auto& entry : document.at("m_resources").at("resources_"))
		if (entry.at("key") == valid)
			entry.at("key") = 0;

	ResourceManager pool;
	project::ResourceComponent restored(pool);
	EXPECT_THROW(restored.LoadJson(document.dump()), std::runtime_error);
	EXPECT_FALSE(pool.Contains(valid));
}

TEST(ProjectRoundtrip, LegacyKeyValueRecordFailsTheLoad)
{
	ResourceManager source;
	source.Load<Camera>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	auto& records = document.at("m_resources").at("resources_");
	Json legacy = Json::object();
	legacy["key"] = records.front().at("key");
	legacy["value"] = Json::object();
	records.front() = legacy;

	ResourceManager restored;
	try
	{
		project::ResourceComponent(restored).LoadJson(document.dump());
		FAIL() << "a legacy {key, value} record must fail the load";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("legacy"), std::string::npos) << error.what();
	}
}

TEST(ProjectRoundtrip, UnknownResourceTypeFailsTheLoad)
{
	ResourceManager source;
	source.Load<Camera>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	for (auto& record : document.at("m_resources").at("resources_"))
		record.at("type") = "neurus::NoSuchType";

	ResourceManager restored;
	try
	{
		project::ResourceComponent(restored).LoadJson(document.dump());
		FAIL() << "an unknown pooled type must fail the load";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("unknown resource type"), std::string::npos)
			<< error.what();
	}
}

TEST(ProjectRoundtrip, RecordWithoutSavedNameRegistersItsDefaultName)
{
	ResourceManager source;
	const auto firstMesh = source.Load<Mesh>();
	const auto camera = source.Load<Camera>();
	const auto light = source.Load<Light>();
	const auto sprite = source.Load<Sprite>();
	const auto secondMesh = source.Load<Mesh>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	for (auto& record : document.at("m_resources").at("resources_"))
		record.at("data").at("value0").erase("o_name");

	ResourceManager restored;
	project::ResourceComponent(restored).LoadJson(document.dump());

	// Defaults claim names in ascending UID order without materializing anything.
	const int firstId = firstMesh->GetObjectID();
	const int secondId = secondMesh->GetObjectID();
	EXPECT_EQ(restored.RegisteredName(firstId), "Mesh");
	EXPECT_EQ(restored.RegisteredName(secondId), "Mesh.001");
	EXPECT_EQ(restored.RegisteredName(camera->GetObjectID()), "Camera");
	EXPECT_EQ(restored.RegisteredName(light->GetObjectID()), "Light");
	EXPECT_EQ(restored.RegisteredName(sprite->GetObjectID()), "Object");
	for (const int id : { firstId, secondId, camera->GetObjectID(), light->GetObjectID(),
		     sprite->GetObjectID() })
		EXPECT_FALSE(restored.GetLive(id)) << id;

	const auto resolved = restored.GetByName<Mesh>("Mesh");
	ASSERT_TRUE(resolved);
	EXPECT_EQ(resolved->GetObjectID(), firstId);
	EXPECT_EQ(resolved->o_name, restored.RegisteredName(firstId));
	EXPECT_EQ(resolved->o_name, "Mesh");
}

TEST(ProjectRoundtrip, ResavingNamelessDeferredRecordWritesItsDefaultName)
{
	ResourceManager source;
	const auto mesh = source.Load<Mesh>();
	source.Load<Camera>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	for (auto& record : document.at("m_resources").at("resources_"))
		record.at("data").at("value0").erase("o_name");

	ResourceManager restored;
	project::ResourceComponent(restored).LoadJson(document.dump());

	// Re-save without materializing: the deferred record must carry the default.
	std::ostringstream resaved;
	{
		cereal::JSONOutputArchive archive(resaved);
		project::ResourceComponent(restored).Save(archive);
	}
	const Json roundTrip = Json::parse(resaved.str());
	const int meshId = mesh->GetObjectID();
	for (const auto& record : roundTrip.at("m_resources").at("resources_"))
		if (record.at("key") == meshId)
		{
			EXPECT_EQ(record.at("data").at("value0").at("o_name").get<std::string>(), "Mesh");
			return;
		}
	FAIL() << "the mesh record must survive the resave";
}

/**
 * @test Save persists the allocator, so a key removed before the save is never
 *       handed out again after the document is reopened into a fresh manager.
 */
TEST(ProjectRoundtrip, SavedNextUidPreventsReuseOfRemovedKey)
{
	ResourceManager source;
	const int keptId = source.Load<Camera>()->GetObjectID();
	const int removedId = source.Load<Camera>()->GetObjectID();
	EXPECT_LT(keptId, removedId);
	ASSERT_TRUE(source.Remove(removedId));

	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	const auto document = Json::parse(output.str());
	EXPECT_EQ(document.at("m_resources").at("next_uid").get<int>(), removedId + 1);

	ResourceManager reopened;
	project::ResourceComponent(reopened).LoadJson(document.dump());
	EXPECT_GT(reopened.Load<Camera>()->GetObjectID(), removedId);
}

/**
 * @test A record rejected on first load disappears from the pool, but the
 *       persisted allocator still excludes its key after a resave and reopen.
 */
TEST(ProjectRoundtrip, RejectedRecordKeyIsNotReusedAfterResave)
{
	ResourceManager source;
	const int cameraId = source.Load<Camera>()->GetObjectID();
	// A never-compiled shader is unusable, so Get rejects its record.
	const int brokenId = source.Load<RenderShader>("Broken")->GetObjectID();
	EXPECT_LT(cameraId, brokenId);

	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}

	ResourceManager pool;
	project::ResourceComponent(pool).LoadJson(output.str());
	EXPECT_FALSE(pool.Get<RenderShader>(brokenId))
		<< "an uncompiled shader must be rejected on first load";
	EXPECT_FALSE(pool.Contains(brokenId));

	std::ostringstream resaved;
	{
		cereal::JSONOutputArchive archive(resaved);
		project::ResourceComponent(pool).Save(archive);
	}
	const auto document = Json::parse(resaved.str());
	EXPECT_GT(document.at("m_resources").at("next_uid").get<int>(), brokenId);

	ResourceManager reopened;
	project::ResourceComponent(reopened).LoadJson(document.dump());
	EXPECT_GT(reopened.Load<Camera>()->GetObjectID(), brokenId);
}

/**
 * @test A pool without next_uid fails the open instead of falling back to one.
 */
TEST(ProjectRoundtrip, MissingNextUidFailsTheLoad)
{
	ResourceManager source;
	source.Load<Camera>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	document.at("m_resources").erase("next_uid");

	ResourceManager pool;
	const int kept = pool.Load<Camera>()->GetObjectID();
	try
	{
		project::ResourceComponent(pool).LoadJson(document.dump());
		FAIL() << "a pool without next_uid must fail the load";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("next_uid"), std::string::npos) << error.what();
	}
	EXPECT_TRUE(pool.Contains(kept));
}

/**
 * @test A next_uid that does not exceed the highest saved key fails the open,
 *       so reopening can never reuse a key already present in the file.
 */
TEST(ProjectRoundtrip, NextUidBelowAKeyFailsTheLoad)
{
	ResourceManager source;
	source.Load<Camera>();
	source.Load<Camera>();
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(source).Save(archive);
	}
	auto document = Json::parse(output.str());
	int maxKey = 0;
	for (const auto& record : document.at("m_resources").at("resources_"))
		maxKey = std::max(maxKey, record.at("key").get<int>());
	document.at("m_resources")["next_uid"] = maxKey;

	ResourceManager pool;
	const int kept = pool.Load<Camera>()->GetObjectID();
	try
	{
		project::ResourceComponent(pool).LoadJson(document.dump());
		FAIL() << "next_uid equal to the highest key must fail the load";
	}
	catch (const std::runtime_error& error)
	{
		EXPECT_NE(std::string(error.what()).find("next_uid"), std::string::npos) << error.what();
	}
	EXPECT_TRUE(pool.Contains(kept));
}

// A regular file at the asset bundle path makes copying a referenced mesh fail
// without relying on filesystem permissions (which vary across CI runners).
struct SaveFailureDirectory
{
	fs::path path;
	SaveFailureDirectory()
	{
		const auto prefix = "save-failure-" +
			std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		for (int index = 0;; ++index)
		{
			const auto candidate = fs::path(prefix + "-" + std::to_string(index));
			std::error_code error;
			if (fs::create_directory(candidate, error))
			{
				path = candidate;
				break;
			}
			if (error) throw fs::filesystem_error("Cannot create save failure fixture", candidate, error);
		}
	}
	~SaveFailureDirectory() { std::error_code error; fs::remove_all(path, error); }
};

std::string ReadSaveFailureBytes(const fs::path& path)
{
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void WriteSaveFailureBytes(const fs::path& path, const std::string& bytes)
{
	std::ofstream file(path, std::ios::binary);
	file << bytes;
	ASSERT_TRUE(file) << path;
}

std::map<fs::path, std::string> SnapshotSaveFailureAssets(const fs::path& root)
{
	std::map<fs::path, std::string> snapshot;
	for (const auto& entry : fs::recursive_directory_iterator(root))
		if (entry.is_regular_file())
			snapshot.emplace(entry.path().lexically_relative(root), ReadSaveFailureBytes(entry.path()));
	return snapshot;
}

std::set<fs::path> SnapshotSaveFailureEntries(const fs::path& root)
{
	std::set<fs::path> entries;
	for (const auto& entry : fs::directory_iterator(root))
		entries.insert(entry.path().filename());
	return entries;
}

TEST(ProjectSaveTest, RepeatedSaveAsReusesManagedAssets)
{
	SaveFailureDirectory directory;
	const auto document = (directory.path / "shadow.neurus.json").string();
	const auto bundle = fs::path(document + ".assets");
	struct Snapshot
	{
		std::set<fs::path> groups;
		std::map<fs::path, std::size_t> hashes;
		std::uintmax_t bytes = 0;
	};
	const auto snapshot = [&]()
	{
		Snapshot result;
		result.groups = SnapshotSaveFailureEntries(bundle);
		for (const auto& [path, contents] : SnapshotSaveFailureAssets(bundle))
		{
			EXPECT_EQ(contents.size(), fs::file_size(bundle / path)) << path;
			result.hashes.emplace(path, std::hash<std::string>{}(contents));
			result.bytes += contents.size();
		}
		return result;
	};
	Snapshot first;
	const auto expectUnchanged = [&]()
	{
		const auto current = snapshot();
		EXPECT_EQ(current.groups, first.groups) << "unexpected source-N group";
		EXPECT_EQ(current.hashes.size(), first.hashes.size());
		EXPECT_EQ(current.hashes, first.hashes);
		EXPECT_EQ(current.bytes, first.bytes);
	};
	{
		ResourceManager resources;
		project::Project writer;
		writer.Register<project::ResourceComponent>(resources);
		const auto source = AssetStore::Open(fs::u8path(TEST_SOURCE_DIR) / "res");
		writer.Load(source.Bind("shadow.neurus.json"));
		writer.Save(document);
		ASSERT_TRUE(fs::is_directory(bundle));
		first = snapshot();
		ASSERT_GT(first.bytes, 0u);
		std::set<fs::path> meshes;
		for (const auto& [path, hash] : first.hashes)
			if (path.extension() == ".obj") meshes.insert(path.filename());
		ASSERT_EQ(meshes, (std::set<fs::path>{"grid1.obj", "grid2.obj", "ground.obj"}));

		writer.Save(document);
		expectUnchanged();
	}
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	reader.Load(document);
	for (int save = 0; save < 2; ++save)
	{
		SCOPED_TRACE("save after reopening: " + std::to_string(save + 1));
		reader.Save(document);
		expectUnchanged();
	}
}

TEST(ProjectSaveTest, PublicationRebindsLiveAndDeferredAssetsAcrossProjectWrappers)
{
	SaveFailureDirectory directory;
	const auto original = directory.path / "original.neurus.json";
	const auto copy = directory.path / "copy.neurus.json";
	const auto bundle = fs::path(copy.string() + ".assets");
	const std::string triangle = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
	int deferredId;
	{
		ResourceManager seed;
		const auto source = AssetStore::CreateTransient();
		WriteSaveFailureBytes(source.Root() / "deferred.obj", triangle);
		WriteSaveFailureBytes(source.Root() / "dependency.txt", "dependency");
		source.RestoreDependencies({{"deferred.obj", {"dependency.txt"}}});
		deferredId = seed.Load<MeshData>(source.Bind("deferred.obj"))->GetObjectID();
		project::Project writer;
		writer.Register<project::ResourceComponent>(seed);
		writer.Save(original.string());
	}
	ResourceManager resources;
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	writer.Load(original.string());
	const auto before = resources.ArchivedRecord(deferredId);
	ASSERT_TRUE(before);
	auto source = AssetStore::CreateTransient();
	const auto temporary = source.Root();
	WriteSaveFailureBytes(temporary / "live.obj", triangle);
	const auto live = resources.Load<MeshData>(source.Bind("live.obj"));
	source = {};
	ASSERT_TRUE(fs::create_directory(copy));
	EXPECT_THROW(writer.Save(copy.string()), fs::filesystem_error);
	EXPECT_EQ(resources.ArchivedRecord(deferredId), before);
	EXPECT_EQ(live->GetPath(), "live.obj");
	EXPECT_TRUE(fs::is_regular_file(temporary / "live.obj"));
	ASSERT_TRUE(fs::remove(copy));
	writer.Save(copy.string());
	EXPECT_FALSE(fs::exists(temporary));
	EXPECT_FALSE(resources.GetLive(deferredId));
	ASSERT_TRUE(fs::is_regular_file(directory.path / live->GetPath()));
	const auto first = SnapshotSaveFailureAssets(bundle);
	ASSERT_EQ(first.size(), 3u);
	fs::remove_all(fs::path(original.string() + ".assets"));
	project::Project fresh;
	fresh.Register<project::ResourceComponent>(resources);
	fresh.Save(copy.string());
	EXPECT_EQ(SnapshotSaveFailureAssets(bundle), first);
	EXPECT_FALSE(resources.GetLive(deferredId));
	const auto deferred = resources.Get<MeshData>(deferredId);
	ASSERT_TRUE(deferred);
	EXPECT_EQ(deferred->GetVertexCount(), 3u);
	EXPECT_EQ(ReadSaveFailureBytes((directory.path / deferred->GetPath()).parent_path() / "dependency.txt"),
	          "dependency");
	live->ReloadContent();
	EXPECT_EQ(live->GetVertexCount(), 3u);
}

TEST(ProjectSaveTest, OrdinarySaveKeepsAuthoredTree)
{
	SaveFailureDirectory directory;
	const auto document = directory.path / "authored.neurus.json";
	ASSERT_TRUE(fs::create_directory(directory.path / "models"));
	WriteSaveFailureBytes(directory.path / "models/triangle.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	ResourceManager resources;
	const auto mesh = resources.Load<MeshData>(AssetStore::Open(directory.path).Bind("models/triangle.obj"));
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	writer.Save(document.string());
	EXPECT_EQ(mesh->GetPath(), "models/triangle.obj");
	writer.Load(document.string());
	writer.Save(document.string());
	EXPECT_FALSE(fs::exists(fs::path(document.string() + ".assets")));
	EXPECT_NE(ReadSaveFailureBytes(document).find("models/triangle.obj"), std::string::npos);
}

Json UnindexedShaderDocument(ResourceManager& seed)
{
	std::ostringstream output;
	{
		cereal::JSONOutputArchive archive(output);
		project::ResourceComponent(seed).Save(archive);
	}
	Json document;
	document["project"] = Json::parse(output.str());
	return document;
}

void CheckRelocatedInclude(const fs::path& root, int id, const char* field,
	const std::string& literal, const std::string& bytes)
{
	const auto saved = Json::parse(ReadSaveFailureBytes(root / "B.json"));
	for (const auto& record : saved.at("project").at("m_resources").at("resources_"))
	{
		if (record.at("key") != id) continue;
		const auto path = record.at("data").at(field).get<std::string>();
		const auto main = AssetStore::Open(root).Bind(path);
		const auto text = ReadSaveFailureBytes(main.Resolve());
		ASSERT_NE(text.find("#include \"" + literal + "\""), std::string::npos) << path;
		// Follow the directive on disk independently of dependency metadata and
		// AssetPath::Relative. A copied canonical target alone is insufficient.
		const auto included = main.Resolve().parent_path() / fs::u8path(literal);
		EXPECT_EQ(ReadSaveFailureBytes(included), bytes) << included;
		const auto expanded = ShaderData::ReadSource(main);
		ASSERT_TRUE(expanded);
		EXPECT_NE(expanded->find(bytes), std::string::npos);
		return;
	}
	FAIL() << "Missing saved shader UID " << id;
}

void CheckSharedDeferredInclude(bool managedFirst)
{
	SaveFailureDirectory directory;
	const auto source = directory.path / "source";
	const auto destination = directory.path / "destination";
	const auto relocated = directory.path / "relocated";
	ASSERT_TRUE(fs::create_directories(source / "A.json.assets/source-1"));
	ASSERT_TRUE(fs::create_directory(source / "shared"));
	ASSERT_TRUE(fs::create_directory(destination));
	const std::string managed = "A.json.assets/source-1/common.glsl";
	const std::string shared = "shared/main.glsl";
	const std::string literal = "../" + managed;
	const std::string bytes = "layout(local_size_x=1) in; void main() {}\n";
	// Including the complete managed source also supplies the sibling's #version.
	WriteSaveFailureBytes(source / managed, "#version 450\n" + bytes);
	WriteSaveFailureBytes(source / shared, "#include \"" + literal + "\"\n");
	ResourceManager seed;
	const auto a = seed.Load<ComputeShader>("Managed", managed);
	seed.Load<ComputeShader>("Shared", shared);
	auto document = UnindexedShaderDocument(seed);
	ASSERT_FALSE(document.at("project").contains("asset_dependencies"));
	const auto original = source / "A.json";
	WriteSaveFailureBytes(original, document.dump());
	// Loading indexes by UID; reversing JSON array order need not affect the
	// actual export walk. Probe it and assign the two roles to the observed IDs.
	ResourceManager probe;
	project::Project inspect;
	inspect.Register<project::ResourceComponent>(probe);
	inspect.Load(original.string());
	const auto order = probe.RegisteredIds();
	ASSERT_EQ(order.size(), 2u);
	const int managedId = order[managedFirst ? 0 : 1];
	const int sharedId = order[managedFirst ? 1 : 0];
	for (auto& record : document.at("project").at("m_resources").at("resources_"))
	{
		const bool isManaged = record.at("key") == a->GetObjectID();
		record.at("key") = isManaged ? managedId : sharedId;
	}
	WriteSaveFailureBytes(original, document.dump());
	{
		ResourceManager resources;
		project::Project writer;
		writer.Register<project::ResourceComponent>(resources);
		writer.Load(original.string());
		ASSERT_EQ(resources.RegisteredIds(), order);
		ASSERT_EQ(resources.RegisteredName(order.front()), managedFirst ? "Managed" : "Shared");
		ASSERT_EQ(resources.RegisteredName(order.back()), managedFirst ? "Shared" : "Managed");
		ASSERT_TRUE(resources.ArchivedRecord(managedId));
		ASSERT_TRUE(resources.ArchivedRecord(sharedId));
		writer.Save((destination / "B.json").string());
		EXPECT_FALSE(resources.GetLive(managedId));
		EXPECT_FALSE(resources.GetLive(sharedId));
	}
	fs::remove_all(source);
	fs::rename(destination, relocated);
	CheckRelocatedInclude(relocated, sharedId, "m_compPath", literal, "#version 450\n" + bytes);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	reader.Load((relocated / "B.json").string());
	for (int id : {managedId, sharedId})
	{
		const auto shader = reopened.Get<ComputeShader>(id);
		ASSERT_TRUE(shader) << id;
		EXPECT_EQ(shader->GetStage(ShaderType::COMPUTE).code, "#version 450\n" + bytes);
	}
}

TEST(ProjectSaveTest, SharedDeferredIncludeManagedVisitedFirst)
{
	CheckSharedDeferredInclude(true);
}

TEST(ProjectSaveTest, SharedDeferredIncludeSiblingVisitedFirst)
{
	CheckSharedDeferredInclude(false);
}

TEST(ProjectSaveTest, PackageDirectoryAliasSurvivesDeferredRelocation)
{
	SaveFailureDirectory directory;
	const auto package = directory.path / "package";
	const auto destination = directory.path / "destination";
	const auto relocated = directory.path / "relocated";
	ASSERT_TRUE(fs::create_directories(package / "shaders"));
	ASSERT_TRUE(fs::create_directory(package / "shared"));
	ASSERT_TRUE(fs::create_directory(destination));
	const std::string bytes = "const uint packageValue = 283u;\n";
	WriteSaveFailureBytes(package / "shared/common.glsl", bytes);
	WriteSaveFailureBytes(package / "shaders/main.glsl", "#version 450\n#include \"alias/common.glsl\"\n"
		"layout(local_size_x=1) in; void main() {}\n");
	std::error_code error;
	fs::create_directory_symlink("../shared", package / "shaders/alias", error);
	if (error == std::errc::operation_not_permitted || error == std::errc::permission_denied
	    || error == std::errc::operation_not_supported)
		GTEST_SKIP() << error.message();
	ASSERT_FALSE(error) << error.message();
	ASSERT_EQ(ReadSaveFailureBytes(package / "shaders/alias/common.glsl"), bytes);
	ResourceManager seed;
	const int id = seed.Load<ComputeShader>("Alias", "shaders/main.glsl")->GetObjectID();
	WriteSaveFailureBytes(package / "A.json", UnindexedShaderDocument(seed).dump());
	{
		ResourceManager resources;
		project::Project writer;
		writer.Register<project::ResourceComponent>(resources);
		writer.Load(AssetStore::Open(package).Bind("A.json"));
		ASSERT_TRUE(resources.ArchivedRecord(id));
		writer.Save((destination / "B.json").string());
		ASSERT_FALSE(resources.GetLive(id));
	}
	fs::remove_all(package);
	fs::rename(destination, relocated);
	CheckRelocatedInclude(relocated, id, "m_compPath", "alias/common.glsl", bytes);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	reader.Load((relocated / "B.json").string());
	ASSERT_TRUE(reopened.Get<ComputeShader>(id));
}

TEST(ProjectSaveTest, DeferredPackageAliasParentCollisionRejectsRelocation)
{
	SaveFailureDirectory directory;
	const auto package = directory.path / "package";
	const auto destination = directory.path / "destination";
	const auto target = destination / "B.json";
	ASSERT_TRUE(fs::create_directories(package / "shaders"));
	ASSERT_TRUE(fs::create_directories(package / "shared/sub"));
	ASSERT_TRUE(fs::create_directory(destination));
	std::error_code error;
	fs::create_directory_symlink("../shared/sub", package / "shaders/alias", error);
	if (error == std::errc::operation_not_permitted || error == std::errc::permission_denied
	    || error == std::errc::operation_not_supported)
		GTEST_SKIP() << error.message();
	ASSERT_FALSE(error) << error.message();

	const std::string local = "const uint localValue = 3u;\n";
	const std::string shared = "const uint sharedValue = 7u;\n";
	const std::string body = "layout(local_size_x=1) in; void main() { uint sum = localValue + sharedValue; }\n";
	WriteSaveFailureBytes(package / "shaders/common.glsl", local);
	WriteSaveFailureBytes(package / "shared/common.glsl", shared);
	WriteSaveFailureBytes(package / "shaders/main.glsl",
		"#version 450\n#include \"common.glsl\"\n#include \"alias/../common.glsl\"\n" + body);
	// The filesystem follows the link before '..', unlike lexical normalization.
	const auto direct = package / "shaders/common.glsl";
	const auto viaAlias = package / "shaders/alias/../common.glsl";
	ASSERT_EQ(viaAlias.lexically_normal(), direct);
	ASSERT_FALSE(fs::equivalent(direct, viaAlias));
	ASSERT_TRUE(fs::equivalent(viaAlias, package / "shared/common.glsl"));
	ASSERT_EQ(ReadSaveFailureBytes(direct), local);
	ASSERT_EQ(ReadSaveFailureBytes(viaAlias), shared);

	ResourceManager seed;
	const int id = seed.Load<ComputeShader>("AliasParent", "shaders/main.glsl")->GetObjectID();
	const auto document = UnindexedShaderDocument(seed);
	ASSERT_FALSE(document.at("project").contains("asset_dependencies"));
	WriteSaveFailureBytes(package / "A.json", document.dump());
	WriteSaveFailureBytes(target, "previous destination bytes\n");
	const auto before = SnapshotSaveFailureAssets(destination);
	ResourceManager resources;
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	writer.Load(AssetStore::Open(package).Bind("A.json"));
	const auto backing = resources.ArchivedRecord(id);
	ASSERT_TRUE(backing);
	ASSERT_FALSE(resources.GetLive(id));
	try
	{
		writer.Save(target.string());
		ADD_FAILURE() << "Save As published two distinct includes at one normalized location";
	}
	catch (const std::exception& failure)
	{
		const std::string message = failure.what();
		EXPECT_NE(message.find("alias"), std::string::npos) << message;
		EXPECT_NE(message.find("common.glsl"), std::string::npos) << message;
	}
	EXPECT_EQ(ReadSaveFailureBytes(target), "previous destination bytes\n");
	EXPECT_EQ(SnapshotSaveFailureAssets(destination), before);
	EXPECT_FALSE(fs::exists(destination / "B.json.assets"));
	EXPECT_EQ(resources.ArchivedRecord(id), backing);
	EXPECT_FALSE(resources.GetLive(id));
	const auto shader = resources.Get<ComputeShader>(id);
	ASSERT_TRUE(shader);
	const auto& stage = shader->GetStage(ShaderType::COMPUTE);
	EXPECT_EQ(stage.path.Resolve(), fs::canonical(package / "shaders/main.glsl"));
	EXPECT_EQ(stage.code, "#version 450\n" + local + shared + body);
	EXPECT_FALSE(stage.spv.empty());
}

void CheckDeferredPrimaryShaderPaths(bool compute)
{
	SaveFailureDirectory directory;
	const auto source = directory.path / "source";
	const auto destination = directory.path / "destination";
	const auto relocated = directory.path / "relocated";
	ASSERT_TRUE(fs::create_directories(source / "shaders"));
	ASSERT_TRUE(fs::create_directory(destination));
	ResourceManager seed;
	const std::string comp = "shaders/main.comp.glsl";
	const std::string vert = "shaders/main.vert.glsl";
	const std::string frag = "shaders/main.frag.glsl";
	const std::string compBytes = "layout(local_size_x=1) in; void main() {}\n";
	const std::string vertBytes = "void main() { gl_Position = vec4(0.0); }\n";
	const std::string fragBytes = "layout(location=0) out vec4 o;\nvoid main() { o = vec4(1.0); }\n";
	const auto writeStage = [&](const std::string& path, const std::string& literal, const std::string& bytes) {
		WriteSaveFailureBytes(source / path, "#version 450\n#include \"" + literal + "\"\n");
		WriteSaveFailureBytes(source / "shaders" / literal, bytes);
	};
	int id;
	if (compute)
	{
		writeStage(comp, "compute.glsl", compBytes);
		id = seed.Load<ComputeShader>("Compute", comp)->GetObjectID();
	}
	else
	{
		writeStage(vert, "vertex.glsl", vertBytes);
		writeStage(frag, "fragment.glsl", fragBytes);
		id = seed.Load<RenderShader>("Render", vert, frag)->GetObjectID();
	}
	auto document = UnindexedShaderDocument(seed);
	ASSERT_FALSE(document.at("project").contains("asset_dependencies"));
	auto& data = document.at("project").at("m_resources").at("resources_").at(0).at("data");
	ASSERT_EQ(data.at("stages").size(), compute ? 1u : 2u);
	for (auto& stage : data.at("stages"))
	{
		auto& unit = stage.at("value");
		ASSERT_EQ(unit.at("code"), "");
		unit.at("path") = "";
	}
	WriteSaveFailureBytes(source / "A.json", document.dump());
	{
		ResourceManager resources;
		project::Project writer;
		writer.Register<project::ResourceComponent>(resources);
		writer.Load((source / "A.json").string());
		ASSERT_TRUE(resources.ArchivedRecord(id));
		writer.Save((destination / "B.json").string());
		ASSERT_FALSE(resources.GetLive(id));
	}
	fs::remove_all(source);
	fs::rename(destination, relocated);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	reader.Load((relocated / "B.json").string());
	ASSERT_FALSE(reopened.GetLive(id));
	if (compute)
	{
		CheckRelocatedInclude(relocated, id, "m_compPath", "compute.glsl", compBytes);
		const auto shader = reopened.Get<ComputeShader>(id);
		ASSERT_TRUE(shader);
		EXPECT_TRUE(shader->IsValid());
	}
	else
	{
		CheckRelocatedInclude(relocated, id, "m_vertPath", "vertex.glsl", vertBytes);
		CheckRelocatedInclude(relocated, id, "m_fragPath", "fragment.glsl", fragBytes);
		const auto shader = reopened.Get<RenderShader>(id);
		ASSERT_TRUE(shader);
		EXPECT_TRUE(shader->IsValid());
	}
}

TEST(ProjectSaveTest, DeferredComputeIncludesUsePrimaryPathWhenStagePathIsEmpty)
{
	CheckDeferredPrimaryShaderPaths(true);
}

TEST(ProjectSaveTest, DeferredRenderIncludesUsePrimaryPathsWhenStagePathsAreEmpty)
{
	CheckDeferredPrimaryShaderPaths(false);
}

TEST(ProjectSaveTest, MissingUnboundMeshCannotRebaseOntoDestinationFile)
{
	SaveFailureDirectory directory;
	const auto source = directory.path / "source";
	const auto destination = directory.path / "destination";
	const auto original = source / "A.json";
	const auto target = destination / "B.json";
	const auto relative = directory.path / "model.obj";
	ASSERT_TRUE(relative.is_relative());
	ASSERT_TRUE(fs::create_directory(source));
	ASSERT_TRUE(fs::create_directories((destination / relative).parent_path()));
	const std::string triangle = "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n";
	const std::string quad = triangle + "v 1 1 0\nf 2 4 3\n";
	WriteSaveFailureBytes(relative, triangle);
	WriteSaveFailureBytes(destination / relative, quad);
	WriteSaveFailureBytes(target, "previous destination bytes\n");
	WriteSaveFailureBytes(source / "prior.obj", triangle);
	int priorId;
	{
		ResourceManager seed;
		priorId = seed.Load<MeshData>(AssetStore::Open(source).Bind("prior.obj"))->GetObjectID();
		project::Project initial;
		initial.Register<project::ResourceComponent>(seed);
		initial.Save(original.string());
	}
	ResourceManager resources;
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	writer.Load(original.string());
	const auto prior = resources.ArchivedRecord(priorId);
	ASSERT_TRUE(prior);
	const auto live = resources.Load<MeshData>(AssetPath(relative.generic_string()));
	ASSERT_EQ(live->GetVertexCount(), 3u);
	ASSERT_TRUE(fs::remove(relative));
	const auto before = SnapshotSaveFailureAssets(directory.path);
	EXPECT_THROW(writer.Save(target.string()), std::runtime_error);
	EXPECT_EQ(SnapshotSaveFailureAssets(directory.path), before);
	EXPECT_FALSE(fs::exists(destination / "B.json.assets"));
	EXPECT_EQ(resources.ArchivedRecord(priorId), prior);
	EXPECT_FALSE(resources.GetLive(priorId));
	EXPECT_EQ(live->GetPath(), relative.generic_string());
	EXPECT_EQ(live->GetVertexCount(), 3u);
	// Recreate the original, then remove the entire destination. Both live and
	// deferred reloads must still read their pre-save sources.
	WriteSaveFailureBytes(relative, triangle);
	fs::remove_all(destination);
	live->ReloadContent();
	EXPECT_EQ(live->GetVertexCount(), 3u);
	const auto restored = resources.Get<MeshData>(priorId);
	ASSERT_TRUE(restored);
	EXPECT_EQ(restored->GetVertexCount(), 3u);
}

Json ManagedComputeDocument(const fs::path& root)
{
	const std::string path = "A.json.assets/source-1/main.glsl";
	fs::create_directories((root / path).parent_path());
	fs::create_directories(root / "shared");
	WriteSaveFailureBytes(root / path, "#version 450\n#include \"../../shared/common.glsl\"\n"
	                                  "layout(local_size_x=1) in; void main() {}\n");
	WriteSaveFailureBytes(root / "shared/common.glsl", "const uint sharedValue = 37u;\n");
	ResourceManager seed;
	seed.Load<ComputeShader>("Managed", path);
	auto document = UnindexedShaderDocument(seed);
	document["project"]["asset_dependencies"] = Json::array({
		{{"path", path}, {"dependencies", Json::array({"shared/common.glsl"})}}});
	return document;
}

TEST(ProjectSaveTest, DeferredIncludesAfterRelocation)
{
	SaveFailureDirectory directory;
	const auto source = directory.path / "source";
	const auto destination = directory.path / "destination";
	const auto relocated = directory.path / "relocated";
	ASSERT_TRUE(fs::create_directory(destination));
	auto document = ManagedComputeDocument(source);
	// A hand-authored document has not yet discovered any dependency edges.
	document.at("project").erase("asset_dependencies");
	const int id = document.at("project").at("m_resources").at("resources_").at(0).at("key").get<int>();
	const std::string bytes = "const uint relocatedValue = 137u;\n";
	WriteSaveFailureBytes(source / "shared/common.glsl", "#include \"色彩.glsl\"\n");
	WriteSaveFailureBytes(source / "shared" / fs::u8path(u8"色彩.glsl"), bytes);
	WriteSaveFailureBytes(source / "A.json", document.dump());
	{
		ResourceManager resources;
		project::Project project;
		project.Register<project::ResourceComponent>(resources);
		project.Load((source / "A.json").string());
		ASSERT_TRUE(resources.ArchivedRecord(id));
		ASSERT_FALSE(resources.GetLive(id));
		project.Save((destination / "B.json").string());
		EXPECT_FALSE(resources.GetLive(id));
	}
	fs::remove_all(source);
	fs::rename(destination, relocated);
	ResourceManager reopened;
	{
		project::Project reader;
		reader.Register<project::ResourceComponent>(reopened);
		reader.Load((relocated / "B.json").string());
	}
	ASSERT_FALSE(reopened.GetLive(id));
	const auto shader = reopened.Get<ComputeShader>(id);
	ASSERT_TRUE(shader);
	const auto& stage = shader->GetStage(ShaderType::COMPUTE);
	EXPECT_FALSE(stage.spv.empty());
	EXPECT_EQ(stage.code, "#version 450\n" + bytes + "layout(local_size_x=1) in; void main() {}\n");
	const auto leaf = stage.path.Relative("../../shared/common.glsl").Relative("色彩.glsl");
	EXPECT_EQ(ReadSaveFailureBytes(leaf.Resolve()), bytes);
}

TEST(ProjectSaveTest, MissingDeferredNestedIncludeDoesNotPublishOrChangeSource)
{
	SaveFailureDirectory directory;
	const auto root = directory.path / "source";
	auto document = ManagedComputeDocument(root);
	document.at("project").erase("asset_dependencies");
	const int id = document.at("project").at("m_resources").at("resources_").at(0).at("key").get<int>();
	WriteSaveFailureBytes(root / "shared/common.glsl", "#include \"missing.glsl\"\n");
	WriteSaveFailureBytes(root / "A.json", document.dump());
	const auto target = directory.path / "B.json";
	WriteSaveFailureBytes(target, "previous document");
	ResourceManager resources;
	project::Project project;
	project.Register<project::ResourceComponent>(resources);
	project.Load((root / "A.json").string());
	const auto before = resources.ArchivedRecord(id);
	ASSERT_TRUE(before);
	try
	{
		project.Save(target.string());
		FAIL() << "Save As must not silently omit a nested include";
	}
	catch (const std::runtime_error& failure)
	{
		const std::string message = failure.what();
		EXPECT_NE(message.find("missing.glsl"), std::string::npos) << message;
		EXPECT_NE(message.find("A.json"), std::string::npos) << message;
	}
	EXPECT_EQ(ReadSaveFailureBytes(target), "previous document");
	EXPECT_FALSE(fs::exists(directory.path / "B.json.assets"));
	EXPECT_EQ(resources.ArchivedRecord(id), before);
	EXPECT_FALSE(resources.GetLive(id));
	WriteSaveFailureBytes(root / "shared/missing.glsl", "const uint repaired = 1u;\n");
	EXPECT_NO_THROW(project.Save(target.string()));
	EXPECT_FALSE(resources.GetLive(id));
}

TEST(ProjectSaveTest, SameDirectorySaveAsRejectsUnreadableManagedShader)
{
	SaveFailureDirectory directory;
	const auto original = directory.path / "A.json";
	const auto target = directory.path / "B.json";
	auto document = ManagedComputeDocument(directory.path);
	auto& record = document.at("project").at("m_resources").at("resources_").at(0);
	const int id = record.at("key").get<int>();
	auto& data = record.at("data");
	ASSERT_TRUE(data.contains("stages"));
	ASSERT_EQ(data.at("m_compPath"), "A.json.assets/source-1/main.glsl");
	ASSERT_EQ(data.erase("m_defaults"), 1u); // Passes indexing, fails metadata reconstruction.
	WriteSaveFailureBytes(original, document.dump());
	{
		const auto source = AssetStore::CreateTransient();
		WriteSaveFailureBytes(source.Root() / "existing.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
		ResourceManager existing;
		existing.Load<MeshData>(source.Bind("existing.obj"));
		project::Project writer;
		writer.Register<project::ResourceComponent>(existing);
		writer.Save(target.string());
	}
	ASSERT_FALSE(SnapshotSaveFailureAssets(directory.path / "B.json.assets").empty());
	const auto before = SnapshotSaveFailureAssets(directory.path);
	ResourceManager resources;
	project::Project project;
	project.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(project.Load(original.string()));
	const auto backing = resources.ArchivedRecord(id);
	ASSERT_TRUE(backing);
	ASSERT_FALSE(resources.GetLive(id));
	EXPECT_THROW(project.Save(target.string()), std::runtime_error);
	EXPECT_EQ(SnapshotSaveFailureAssets(directory.path), before);
	EXPECT_EQ(resources.ArchivedRecord(id), backing);
	EXPECT_FALSE(resources.GetLive(id));
}

TEST(ProjectSaveTest, SaveAsPreservesLiteralIncludeOutsideManagedBundle)
{
	for (const bool sameDirectory : {false, true})
	{
		SCOPED_TRACE(sameDirectory ? "same directory" : "different directory");
		SaveFailureDirectory directory;
		const auto source = directory.path / "source";
		const auto destination = sameDirectory ? source : directory.path / "destination";
		fs::create_directories(destination);
		const auto original = source / "A.json";
		const auto target = destination / "B.json";
		const auto document = ManagedComputeDocument(source);
		WriteSaveFailureBytes(original, document.dump());
		const auto expected = ReadSaveFailureBytes(source / "shared/common.glsl");
		ASSERT_FALSE(expected.empty());
		ResourceManager resources;
		project::Project project;
		project.Register<project::ResourceComponent>(resources);
		project.Load(original.string());
		project.Save(target.string());
		if (sameDirectory)
		{
			fs::remove(original);
			fs::remove_all(source / "A.json.assets");
			fs::remove_all(source / "shared");
		}
		else fs::remove_all(source);

		const auto saved = Json::parse(ReadSaveFailureBytes(target));
		const auto& record = saved.at("project").at("m_resources").at("resources_").at(0);
		EXPECT_FALSE(resources.GetLive(record.at("key").get<int>()));
		const auto path = record.at("data").at("m_compPath").get<std::string>();
		const auto main = AssetStore::Open(destination).Bind(path);
		const auto code = ReadSaveFailureBytes(main.Resolve());
		const std::string prefix = "#include \"";
		const auto directive = code.find(prefix);
		ASSERT_NE(directive, std::string::npos);
		const auto start = directive + prefix.size();
		const auto end = code.find('"', start);
		ASSERT_NE(end, std::string::npos);
		const auto literal = code.substr(start, end - start);
		const auto include = main.Relative(literal).Resolve();
		EXPECT_EQ(ReadSaveFailureBytes(include), expected) << include;
	}
}

class FailAfterResourceSave final : public project::Serializable
{
public:
	const char* Key() const noexcept override { return "save_failure"; }
	void Save(cereal::JSONOutputArchive&) const override
	{
		if (fail) throw std::runtime_error("injected failure after asset copy");
	}
	void LoadJson(const std::string&) override {}
	bool fail = true;
};

TEST(ProjectSaveTest, FailedPublicationPreservesLastGoodDocument)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	const auto original = directory.path / "original.neurus.json";
	const auto document = directory.path / "edited.neurus.json";
	const auto firstObj = sourceRoot / "first.obj";
	const auto secondObj = sourceRoot / "second.obj";
	const auto unrelated = directory.path / "unrelated.txt";
	const auto blocker = fs::path(document.string() + ".assets");
	WriteSaveFailureBytes(firstObj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	WriteSaveFailureBytes(secondObj, "v 0 0 0\nv 2 0 0\nv 0 2 0\nf 1 2 3\n");
	WriteSaveFailureBytes(unrelated, "not an asset; do not touch\n");

	ResourceManager resources;
	const auto sourceAssets = AssetStore::Open(sourceRoot);
	const int firstId = resources.Load<MeshData>(sourceAssets.Bind("first.obj"))->GetObjectID();
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(writer.Save(original.string()));
	// The copied document is valid: its references still point at the original
	// bundle. Only the destination's bundle path is obstructed.
	fs::copy_file(original, document);
	const auto before = ReadSaveFailureBytes(document);
	const auto originalBefore = ReadSaveFailureBytes(original);
	const auto assetRoot = fs::path(original.string() + ".assets");
	ASSERT_TRUE(fs::is_directory(assetRoot));
	const auto assetsBefore = SnapshotSaveFailureAssets(assetRoot);
	ASSERT_FALSE(assetsBefore.empty());
	const auto firstBefore = ReadSaveFailureBytes(firstObj);
	const auto unrelatedBefore = ReadSaveFailureBytes(unrelated);
	WriteSaveFailureBytes(blocker, "block asset copy\n");
	const auto blockerBefore = ReadSaveFailureBytes(blocker);
	const int secondId = resources.Load<MeshData>(sourceAssets.Bind("second.obj"))->GetObjectID();
	const auto sourceDependenciesBefore = sourceAssets.Dependencies();
	const auto poolSizeBefore = resources.Size();
	EXPECT_THROW(writer.Save(document.string()), std::exception);
	EXPECT_EQ(sourceAssets.Dependencies(), sourceDependenciesBefore);
	EXPECT_EQ(resources.Size(), poolSizeBefore);
	EXPECT_EQ(ReadSaveFailureBytes(document), before);
	EXPECT_EQ(ReadSaveFailureBytes(original), originalBefore);
	EXPECT_EQ(SnapshotSaveFailureAssets(assetRoot), assetsBefore);
	EXPECT_EQ(ReadSaveFailureBytes(firstObj), firstBefore);
	EXPECT_EQ(ReadSaveFailureBytes(unrelated), unrelatedBefore);
	EXPECT_EQ(ReadSaveFailureBytes(blocker), blockerBefore);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(document.string()));
	ASSERT_TRUE(reopened.Get<MeshData>(firstId));
	EXPECT_EQ(reopened.Get<MeshData>(firstId)->GetVertexCount(), 3u);
	EXPECT_FALSE(reopened.Contains(secondId));

	ASSERT_TRUE(fs::remove(blocker));
	ASSERT_NO_THROW(writer.Save(document.string()));
	ResourceManager retried;
	project::Project retryReader;
	retryReader.Register<project::ResourceComponent>(retried);
	ASSERT_NO_THROW(retryReader.Load(document.string()));
	ASSERT_TRUE(retried.Get<MeshData>(firstId));
	ASSERT_TRUE(retried.Get<MeshData>(secondId));
	EXPECT_EQ(retried.Get<MeshData>(secondId)->GetVertexCount(), 3u);
}

TEST(ProjectSaveTest, FailedFirstSaveLeavesNoDocument)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	const auto document = directory.path / "new.neurus.json";
	const auto blocker = fs::path(document.string() + ".assets");
	const auto obj = sourceRoot / "triangle.obj";
	const auto unrelated = directory.path / "unrelated.txt";
	WriteSaveFailureBytes(obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	WriteSaveFailureBytes(unrelated, "keep this file\n");
	WriteSaveFailureBytes(blocker, "block asset copy\n");
	const auto objBefore = ReadSaveFailureBytes(obj);
	const auto unrelatedBefore = ReadSaveFailureBytes(unrelated);
	const auto blockerBefore = ReadSaveFailureBytes(blocker);
	ResourceManager resources;
	const auto sourceAssets = AssetStore::Open(sourceRoot);
	const int meshId = resources.Load<MeshData>(sourceAssets.Bind("triangle.obj"))->GetObjectID();
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	ASSERT_FALSE(fs::exists(document));
	EXPECT_THROW(writer.Save(document.string()), std::exception);
	EXPECT_FALSE(fs::exists(document)) << "a failed first save must not publish partial JSON";
	EXPECT_EQ(ReadSaveFailureBytes(obj), objBefore);
	EXPECT_EQ(ReadSaveFailureBytes(unrelated), unrelatedBefore);
	EXPECT_EQ(ReadSaveFailureBytes(blocker), blockerBefore);

	ASSERT_TRUE(fs::remove(blocker));
	ASSERT_NO_THROW(writer.Save(document.string()));
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(document.string()));
	ASSERT_TRUE(reopened.Get<MeshData>(meshId));
	EXPECT_EQ(reopened.Get<MeshData>(meshId)->GetVertexCount(), 3u);
}

TEST(ProjectSaveTest, FailedReplacementRollsBackPublishedAssets)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	const auto original = directory.path / "original.neurus.json";
	const auto target = directory.path / "replace.neurus.json";
	const auto obj = sourceRoot / "triangle.obj";
	WriteSaveFailureBytes(obj, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	ResourceManager resources;
	const auto sourceAssets = AssetStore::Open(sourceRoot);
	const int meshId = resources.Load<MeshData>(sourceAssets.Bind("triangle.obj"))->GetObjectID();
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	ASSERT_NO_THROW(writer.Save(original.string()));
	const auto before = ReadSaveFailureBytes(original);
	const auto originalAssets = fs::path(original.string() + ".assets");
	const auto assetsBefore = SnapshotSaveFailureAssets(originalAssets);
	ASSERT_FALSE(assetsBefore.empty());
	const auto sourceDependenciesBefore = sourceAssets.Dependencies();
	const auto poolSizeBefore = resources.Size();
	// An existing directory prevents the final rename after asset copying.
	ASSERT_TRUE(fs::create_directory(target));
	const auto entriesBefore = SnapshotSaveFailureEntries(directory.path);
	EXPECT_THROW(writer.Save(target.string()), fs::filesystem_error);
	EXPECT_TRUE(fs::is_directory(target));
	EXPECT_TRUE(fs::is_empty(target));
	EXPECT_FALSE(fs::exists(fs::path(target.string() + ".assets")));
	EXPECT_EQ(SnapshotSaveFailureEntries(directory.path), entriesBefore);
	EXPECT_EQ(ReadSaveFailureBytes(original), before);
	EXPECT_EQ(SnapshotSaveFailureAssets(originalAssets), assetsBefore);
	EXPECT_EQ(sourceAssets.Dependencies(), sourceDependenciesBefore);
	EXPECT_EQ(resources.Size(), poolSizeBefore);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(original.string()));
	ASSERT_TRUE(reopened.Get<MeshData>(meshId));
	EXPECT_EQ(reopened.Get<MeshData>(meshId)->GetVertexCount(), 3u);

	ASSERT_TRUE(fs::remove(target));
	ASSERT_NO_THROW(writer.Save(target.string()));
	ResourceManager retried;
	project::Project retryReader;
	retryReader.Register<project::ResourceComponent>(retried);
	ASSERT_NO_THROW(retryReader.Load(target.string()));
	ASSERT_TRUE(retried.Get<MeshData>(meshId));
}

TEST(ProjectSaveTest, ThrowAfterAssetCopyPreservesExistingDocumentAndRetries)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	const auto document = directory.path / "saved.neurus.json";
	WriteSaveFailureBytes(sourceRoot / "first.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	WriteSaveFailureBytes(sourceRoot / "second.obj", "v 0 0 0\nv 2 0 0\nv 0 2 0\nf 1 2 3\n");
	const auto source = AssetStore::Open(sourceRoot);
	ResourceManager resources;
	const int firstId = resources.Load<MeshData>(source.Bind("first.obj"))->GetObjectID();
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	auto& failure = writer.Register<FailAfterResourceSave>();
	failure.fail = false;
	ASSERT_NO_THROW(writer.Save(document.string()));
	const auto before = ReadSaveFailureBytes(document);
	const auto assetRoot = fs::path(document.string() + ".assets");
	const auto assetsBefore = SnapshotSaveFailureAssets(assetRoot);
	const auto sourceBefore = source.Dependencies();
	const int secondId = resources.Load<MeshData>(source.Bind("second.obj"))->GetObjectID();
	const auto poolSizeBefore = resources.Size();
	const auto entriesBefore = SnapshotSaveFailureEntries(directory.path);
	failure.fail = true;
	EXPECT_THROW(writer.Save(document.string()), std::runtime_error);
	EXPECT_EQ(ReadSaveFailureBytes(document), before);
	EXPECT_EQ(SnapshotSaveFailureAssets(assetRoot), assetsBefore);
	EXPECT_EQ(SnapshotSaveFailureEntries(directory.path), entriesBefore);
	EXPECT_EQ(source.Dependencies(), sourceBefore);
	EXPECT_EQ(resources.Size(), poolSizeBefore);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(document.string()));
	ASSERT_TRUE(reopened.Get<MeshData>(firstId));
	EXPECT_FALSE(reopened.Contains(secondId));
	failure.fail = false;
	ASSERT_NO_THROW(writer.Save(document.string()));
	ResourceManager retried;
	project::Project retryReader;
	retryReader.Register<project::ResourceComponent>(retried);
	ASSERT_NO_THROW(retryReader.Load(document.string()));
	ASSERT_TRUE(retried.Get<MeshData>(firstId));
	ASSERT_TRUE(retried.Get<MeshData>(secondId));
}

TEST(ProjectSaveTest, RollbackLeavesUnrelatedFileInsideCreatedGroup)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	const auto destinationRoot = directory.path / "destination";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	ASSERT_TRUE(fs::create_directory(destinationRoot));
	ASSERT_TRUE(fs::create_directories(sourceRoot / "nested"));
	const auto sourceFile = sourceRoot / "nested" / "mesh.obj";
	WriteSaveFailureBytes(sourceFile, "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	const auto source = AssetStore::Open(sourceRoot);
	const auto destination = AssetStore::Open(destinationRoot);
	const auto sourceDependencies = source.Dependencies();
	const auto destinationDependencies = destination.Dependencies();
	fs::path unrelated;
	fs::path copied;
	{
		AssetCopyContext copies(destination, "project.assets", true);
		copied = copies.Copy(source.Bind("nested/mesh.obj")).Resolve();
		ASSERT_EQ(ReadSaveFailureBytes(copied), ReadSaveFailureBytes(sourceFile));
		unrelated = copied.parent_path().parent_path() / "unrelated.txt";
		WriteSaveFailureBytes(unrelated, "written by another owner\n");
		ASSERT_TRUE(fs::exists(unrelated));
	} // rollback must not remove files it did not create
	EXPECT_EQ(ReadSaveFailureBytes(unrelated), "written by another owner\n");
	EXPECT_FALSE(fs::exists(copied));
	EXPECT_FALSE(fs::exists(copied.parent_path()));
	EXPECT_EQ(source.Dependencies(), sourceDependencies);
	EXPECT_EQ(destination.Dependencies(), destinationDependencies);
}

TEST(ProjectSaveTest, MissingSecondStrictCopyRollsBackFirst)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	const auto destinationRoot = directory.path / "destination";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	ASSERT_TRUE(fs::create_directory(destinationRoot));
	WriteSaveFailureBytes(sourceRoot / "exists.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	const auto source = AssetStore::Open(sourceRoot);
	const auto destination = AssetStore::Open(destinationRoot);
	const auto sourceDependencies = source.Dependencies();
	const auto destinationDependencies = destination.Dependencies();
	fs::path copied;
	{
		AssetCopyContext copies(destination, "project.assets", true);
		copied = copies.Copy(source.Bind("exists.obj")).Resolve();
		ASSERT_TRUE(fs::is_regular_file(copied));
		EXPECT_THROW(copies.Copy(source.Bind("missing.obj")), std::runtime_error);
	}
	EXPECT_FALSE(fs::exists(copied));
	EXPECT_FALSE(fs::exists(destinationRoot / "project.assets"));
	EXPECT_EQ(source.Dependencies(), sourceDependencies);
	EXPECT_EQ(destination.Dependencies(), destinationDependencies);
}

TEST(ProjectSaveTest, ReplacesExistingUtf8DocumentWithOwnAssets)
{
	SaveFailureDirectory directory;
	const auto sourceRoot = directory.path / "source";
	ASSERT_TRUE(fs::create_directory(sourceRoot));
	const auto document = directory.path / fs::u8path(u8"项目-é.neurus.json");
	WriteSaveFailureBytes(sourceRoot / "first.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
	WriteSaveFailureBytes(sourceRoot / "second.obj", "v 0 0 0\nv 2 0 0\nv 0 2 0\nf 1 2 3\n");
	const auto source = AssetStore::Open(sourceRoot);
	ResourceManager resources;
	const int firstId = resources.Load<MeshData>(source.Bind("first.obj"))->GetObjectID();
	project::Project writer;
	writer.Register<project::ResourceComponent>(resources);
	const auto utf8 = document.u8string();
	const std::string path(utf8.begin(), utf8.end());
	ASSERT_NO_THROW(writer.Save(path));
	const auto before = ReadSaveFailureBytes(document);
	const auto assetRoot = fs::u8path(path + ".assets");
	const auto assetsBefore = SnapshotSaveFailureAssets(assetRoot);
	ASSERT_FALSE(assetsBefore.empty());
	const auto sourceDependencies = source.Dependencies();
	const int secondId = resources.Load<MeshData>(source.Bind("second.obj"))->GetObjectID();
	ASSERT_NO_THROW(writer.Save(path));
	EXPECT_NE(ReadSaveFailureBytes(document), before);
	const auto assetsAfter = SnapshotSaveFailureAssets(assetRoot);
	for (const auto& [asset, bytes] : assetsBefore)
	{
		const auto found = assetsAfter.find(asset);
		ASSERT_NE(found, assetsAfter.end()) << asset;
		EXPECT_EQ(found->second, bytes) << asset;
	}
	EXPECT_EQ(source.Dependencies(), sourceDependencies);
	ResourceManager reopened;
	project::Project reader;
	reader.Register<project::ResourceComponent>(reopened);
	ASSERT_NO_THROW(reader.Load(path));
	ASSERT_TRUE(reopened.Get<MeshData>(firstId));
	ASSERT_TRUE(reopened.Get<MeshData>(secondId));
	EXPECT_EQ(reopened.Get<MeshData>(secondId)->GetVertexCount(), 3u);
}

// Per-save I/O delegates to the filesystem except at the selected boundary.
class FailingProjectFiles final : public project::detail::ProjectSaveIO
{
public:
	enum class Fault { Write, Flush, Close, Replace, CopyCollision, ForeignOnDenied, OwnedPartial };
	explicit FailingProjectFiles(Fault fault) : fault(fault) {}

	std::FILE* CreateOutput(const fs::path& target) override
	{
		if (target.filename() == "second.obj" &&
		    (fault == Fault::CopyCollision || fault == Fault::ForeignOnDenied))
		{
			collision = target;
			WriteSaveFailureBytes(target, "another writer's file\n");
			reached = true;
			if (fault == Fault::ForeignOnDenied)
				throw fs::filesystem_error("access denied before creation", target,
					std::make_error_code(std::errc::permission_denied));
		}
		return ProjectSaveIO::CreateOutput(target);
	}

	void CopyFile(const fs::path& source, const fs::path& target, std::FILE* output) override
	{
		if (source.filename() == "second.obj" && fault == Fault::OwnedPartial)
		{
			copied = target;
			ASSERT_GE(std::fputs("partial output\n", output), 0);
			ASSERT_EQ(std::fflush(output), 0);
			EXPECT_GT(fs::file_size(target), 0u);
			reached = true;
			throw fs::filesystem_error("copy interrupted after creation", source, target,
				std::make_error_code(std::errc::permission_denied));
		}
		ProjectSaveIO::CopyFile(source, target, output);
		if (source.filename() == "second.obj") copied = target;
	}

	void Flush(std::ofstream& stream) override
	{
		if (fault == Fault::Write)
		{
			stream.close();
			stream.put('!'); // A real failed write to a closed filebuf.
			EXPECT_TRUE(stream.bad());
			reached = true;
		}
		if (fault == Fault::Flush)
		{
			struct FailedSync final : std::streambuf { int sync() override { return -1; } } buffer;
			std::ostream& output = stream;
			auto* original = output.rdbuf(&buffer);
			output.flush();
			const auto state = output.rdstate();
			output.rdbuf(original); // Restoring the filebuf clears the stream state.
			output.clear(state);
			EXPECT_TRUE(stream.bad());
			reached = true;
		}
		else stream.flush();
	}

	void Close(std::ofstream& stream) override
	{
		EXPECT_TRUE(stream.good()) << "failed output must be rejected before close";
		stream.close();
		if (fault == Fault::Close)
		{
			stream.close(); // Closing an already closed ofstream sets failbit.
			EXPECT_TRUE(stream.fail());
			reached = true;
		}
	}

	void Replace(const fs::path& staged, const fs::path& document) override
	{
		EXPECT_EQ(fault, Fault::Replace) << "failed stream must never reach replacement";
		EXPECT_TRUE(fs::is_regular_file(staged));
		EXPECT_TRUE(fs::is_regular_file(document));
		EXPECT_TRUE(fs::is_regular_file(copied));
		reached = true;
		throw fs::filesystem_error("replacement rejected", staged, document,
			std::make_error_code(std::errc::permission_denied));
	}

	const Fault fault;
	bool reached = false;
	fs::path copied, collision;
};

TEST(ProjectSaveTest, LateFailurePreservesRegularDocumentAndRetries)
{
	using Fault = FailingProjectFiles::Fault;
	for (const auto fault : {Fault::Write, Fault::Flush, Fault::Close, Fault::Replace,
	                         Fault::CopyCollision, Fault::ForeignOnDenied, Fault::OwnedPartial})
	{
		SCOPED_TRACE(static_cast<int>(fault));
		SaveFailureDirectory directory;
		const auto sourceRoot = directory.path / "source";
		ASSERT_TRUE(fs::create_directory(sourceRoot));
		const auto document = directory.path / "saved.neurus.json";
		const auto bundle = fs::path(document.string() + ".assets");
		WriteSaveFailureBytes(sourceRoot / "first.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
		WriteSaveFailureBytes(sourceRoot / "second.obj", "v 0 0 0\nv 2 0 0\nv 0 2 0\nf 1 2 3\n");
		const auto source = AssetStore::Open(sourceRoot);
		ResourceManager initial;
		const int firstId = initial.Load<MeshData>(source.Bind("first.obj"))->GetObjectID();
		project::Project seed;
		seed.Register<project::ResourceComponent>(initial);
		seed.Save(document.string());
		ResourceManager resources;
		project::Project writer;
		writer.Register<project::ResourceComponent>(resources);
		writer.Load(document.string());
		ASSERT_FALSE(resources.GetLive(firstId));
		const auto second = resources.Load<MeshData>(source.Bind("second.obj"));
		const auto secondId = second->GetObjectID();
		const auto livePath = second->GetPath();
		const auto before = ReadSaveFailureBytes(document);
		const auto siblings = SnapshotSaveFailureEntries(directory.path);
		auto groups = SnapshotSaveFailureEntries(bundle);
		auto assets = SnapshotSaveFailureAssets(bundle);
		ASSERT_FALSE(assets.empty());

		FailingProjectFiles files(fault);
		EXPECT_THROW(project::detail::SaveProjectFile(writer, document.string(), files), std::runtime_error);
		ASSERT_TRUE(files.reached);
		const bool competing = fault == Fault::CopyCollision || fault == Fault::ForeignOnDenied;
		if (competing)
		{
			EXPECT_EQ(ReadSaveFailureBytes(files.collision), "another writer's file\n");
			const auto relative = files.collision.lexically_relative(fs::canonical(bundle));
			ASSERT_FALSE(relative.empty());
			groups.insert(*relative.begin());
			assets.emplace(relative, "another writer's file\n");
		}
		else
		{
			ASSERT_FALSE(files.copied.empty());
			EXPECT_FALSE(fs::exists(files.copied));
		}
		EXPECT_EQ(ReadSaveFailureBytes(document), before);
		EXPECT_EQ(SnapshotSaveFailureEntries(directory.path), siblings);
		EXPECT_EQ(SnapshotSaveFailureEntries(bundle), groups);
		EXPECT_EQ(SnapshotSaveFailureAssets(bundle), assets);
		EXPECT_FALSE(resources.GetLive(firstId));
		EXPECT_EQ(second->GetPath(), livePath);
		ResourceManager reopened;
		project::Project reader;
		reader.Register<project::ResourceComponent>(reopened);
		reader.Load(document.string());
		ASSERT_TRUE(reopened.Get<MeshData>(firstId));
		EXPECT_FALSE(reopened.Contains(secondId));

		ASSERT_NO_THROW(writer.Save(document.string()));
		reader.Load(document.string());
		ASSERT_TRUE(reopened.Get<MeshData>(firstId));
		ASSERT_TRUE(reopened.Get<MeshData>(secondId));
		if (competing)
			EXPECT_EQ(ReadSaveFailureBytes(files.collision), "another writer's file\n");
	}
}
} // namespace
