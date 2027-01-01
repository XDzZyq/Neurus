/**
 * @file ControllerContext.hpp
 * @brief Bundle of the three controller-facing interfaces + editor singleton access.
 *
 * Controllers depend ONLY on this context: events through IEventQueue, pooled
 * objects through IResourceLookup, undoable operations through IOperationSink -
 * never on the concrete EventQueue, ResourceManager or OperationManager. Pool
 * writes stay in the Editor, which emits a typed event for the controller-side
 * document mutation.
 *
 * It additionally carries providers for the Editor-owned singletons that are not
 * pooled objects: the current Scene (re-queried per use, because New/Load swaps
 * it), the live RenderConfig, and the viewport (its screen space AND its gizmo -
 * the viewport owns the gizmo, so there is no second provider for it).
 *
 * `viewport` is handed over mutable so Gizmo() is reachable; its own mutators
 * remain the Editor's alone. Every query a controller needs is const, so a
 * read-only handler should still bind `const EditorViewport*`.
 *
 * Lifetime: the Editor constructs the context once, before the controller list,
 * so it outlives the event subscriptions that capture it by reference.
 */

#pragma once

#include <functional>
#include <cstdint>
#include <memory>
#include <string_view>

#include "core/IResourceLookup.hpp"
#include "editor/events/IEventQueue.hpp"
#include "editor/operations/IOperationSink.hpp"
#include "asset/ReferenceArchive.hpp"
#include "asset/data/NeuralManifest.hpp"

namespace neurus {

/// Compile-time neural manifest extraction supplied by the Application layer.
using NeuralManifestExtractor = std::function<NeuralManifest(std::string_view source)>;

struct PluginImport
{
	ReferenceArchive archive;
	std::string type;
};

struct PluginSource
{
	std::shared_ptr<class ResourceManager> resources;
	std::shared_ptr<class PinnedResourceSession> session;
	int uid = 0;
	std::string type;
};

struct PluginLocalization
{
	ReferenceArchive archive;
	std::string external;
	bool wasDeferred = false;
};

class Scene;
class RenderConfig;
class EditorViewport;
class RenderManager;
namespace project { struct ExportState; class ExportComponent; }

/**
 * @brief The three controller-facing interfaces plus editor singleton access.
 */
struct ControllerContext
{
	/** @brief Typed event dispatch: Subscribe / Emit. */
	IEventQueue& events;

	/** @brief Fetch/lookup plus the name registry for pooled UID objects by integer id. */
	IResourceLookup& resources;

	/** @brief Sink for recording undoable operations at mutation time. */
	IOperationSink& ops;

	/** @brief Returns the current Scene (re-queried per use; may swap on New/Load). */
	std::function<Scene*()> scene;

	/** @brief Returns the live Editor-owned RenderConfig to mutate. */
	std::function<RenderConfig*()> config;

	/**
	 * @brief Returns the Editor's viewport: its screen space and its gizmo.
	 *
	 * May return a viewport whose IsValid() is false (no camera, or zero size);
	 * callers must check rather than assume.
	 *
	 * Mutable only so that `Gizmo()` is reachable - see the file comment.
	 */
	std::function<EditorViewport*()> viewport;
	/// Nullable stored config; queried without materializing, replaced on edits.
	std::function<std::shared_ptr<RenderConfig>&()> configData;
	/// Editor-owned render document and its resource publication service.
	RenderManager* render = nullptr;
	/// Editor-owned project export records; identity is stable across load/reset.
	std::function<project::ExportState&()> exports;
	/// Editor binds its pool to the export validator without exposing pool writes.
	std::function<project::ExportComponent(project::ExportState&)> exportComponent;
	/// Editor-owned protection for reference roots and their dependencies.
	std::function<bool(int)> isReadOnly;
	/// Whether a resource is a resolution-only member of a referenced closure.
	std::function<bool(int)> isTransientDependency;
	/// Editor owns the pool and scope engine; controllers own intent policy/history.
	std::function<PluginSource(const std::string&, const std::string&, std::uint64_t, bool)> openPlugin;
	std::function<PluginImport(const PluginSource&, const std::string&, bool)> importPlugin;
	std::function<void(const ReferenceArchive&)> discardPluginImport;
	std::function<PluginLocalization(int)> preparePluginLocalization;
	std::function<void(int)> resetPluginDeferred;
	std::function<bool()> hasOpenScope;
	std::function<bool(const std::string&)> beginPluginScope;
	std::function<std::string(bool)> endPluginScope;
	/// Application-owned Python-backed extractor for compiled neural port manifests.
	NeuralManifestExtractor neuralManifestExtractor;
};

} // namespace neurus
