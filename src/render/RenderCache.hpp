#pragma once

#include "Image.hpp"
#include "buffers/Buffer.hpp"
#include "resources/ShaderGPU.hpp"
#include "asset/data/render_graph/GraphOutputTag.hpp"
#include "resources/MeshGPU.hpp"
#include "resources/EnvironmentGPU.hpp"
#include "resources/LightGPU.hpp"
#include "resources/LightingCache.hpp"
#include "resources/CameraGPU.hpp"
#include "resources/DebugCache.hpp"
#include "resources/GizmoCache.hpp"
#include "resources/PipelineCache.hpp"
#include "neurus_bridge/ExternalMemory.hpp"

#include <vulkan/vulkan_raii.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace neurus {

class BuiltInRenderData;
struct DebugDrawList;
struct GizmoDrawList;

/**
 * @brief The mesh table a frame draws from: object id to its GPU geometry.
 *
 * Always handled through @c shared_ptr and copied on every write, so a frame
 * that is still reading the table it drew with keeps that exact table - and the
 * meshes in it - alive while an upload installs the cache's next one.
 */
using MeshTable = std::unordered_map<int, std::shared_ptr<const MeshGPU>>;

/**
 * @brief The environment table a frame draws from: environment id to its IBL
 *        cubemaps. Refcounted for the same reason as MeshTable.
 */
using EnvironmentTable = std::unordered_map<int, std::shared_ptr<const EnvironmentGPU>>;

/**
 * @brief Named attachment identifiers for G-Buffer and post-FX framebuffer attachments.
 */
enum class AttachmentName
{
	// --- G-Buffer ---
	Position,           ///< World-space position (RGBA16_SFLOAT)
	Normal,             ///< World-space normal (RGBA16_SFLOAT)
	Albedo,             ///< Base color (RGBA8_SRGB)
	MetallicRoughness,  ///< Packed metallic + roughness (RGBA8_UNORM)
	Depth,              ///< Depth attachment (D32_SFLOAT)

	// --- Post-FX ---
	HDRColor,           ///< HDR color output (RGBA16F)
	SSAO,               ///< Screen-space ambient occlusion (R8)
	SSR,                ///< Screen-space reflections (RGBA16F)

	// --- ID ---
	IDBuffer,           ///< Per-pixel object ID (R32_UINT)

	// --- Selection ---
	SelectionOutline,   ///< Selected-object edge highlight (R8_UNORM)

	// --- Composite ---
	ComposedOutput,     ///< Final composed output before swapchain blit (RGBA16F)

	// --- Anti-Aliasing ---
	FXAAOutput,         ///< FXAA anti-aliased output (RGBA16F)
	FXAAOffsets,        ///< FXAA edge subpixel offsets (RG16F, 2-channel)

	// --- Overlay ---
	OverlayOutput,      ///< Scene tail copy + overlays, the swapchain blit source (RGBA16F)

	// --- Shadow ---
	// Logical shadow resources. Unlike the single-image attachments above,
	// these are resolved specially by their owning pass and are NOT fetched
	// through GetAttachment(): ShadowDepth is a per-light bundle in LightGPU,
	// ShadowIntensity a 2D array via GetShadowIntensityArray().
	ShadowDepth,        ///< Per-light shadow depth maps (logical bundle).
	ShadowIntensity,    ///< Unified shadow-intensity 2D array.

	// Linear emission channels.
	EmissionColor,     ///< Linear RGB emission color (RGBA16F; alpha unused)
	EmissionStrength,  ///< Emission multiplier (R32F)
	// Count sentinel
	Count,
};

/**
 * @brief Cross-frame resource pool for G-Buffer and post-FX framebuffer attachments.
 *
 * Each attachment is an Image with a preconfigured format and usage flags.
 * Attachments are created lazily via GetAttachment(name, extent) on first access.
 *
 * Non-copyable, movable.
 *
 * @note Images are created with ImageState::Undefined CPU tracking.
 *       Callers that need a specific layout should use Barrier::Transition().
 */
class RenderCache
{
public:
	/** @brief Current uploaded project shader, or null before upload. */
	std::shared_ptr<const ShaderGPU> GetShader(int id) const;
	/** @brief Installs an upload and advances the GPU cache generation. */
	void UseShader(std::shared_ptr<const ShaderGPU> shader);
	/** @brief Changes when project shader uploads are installed or cleared. */
	uint64_t ShaderGeneration() const { return m_shaderGeneration; }
	/** @brief Resolves a CPU built-in recipe through the uploader and caches its GPU modules. */
	std::shared_ptr<const ShaderGPU> EnsureDefaultShader(std::string_view name);

	/**
	 * @brief Constructs the render cache with its always-present GPU resources.
	 *
	 * The shared camera UBO and the debug-overlay buffers are created here
	 * (neither needs a queue), so their accessors never return null. The
	 * LightingCache is the exception: it uploads through a queue, so it is
	 * built externally and handed over with SetLightingCache().
	 *
	 * @param device            Logical device (retained reference).
	 * @param physicalDevice    Physical device (retained reference, used for format/memory queries).
	 * @param renderDefaults    Shared CPU defaults, or null for a local provider.
	 */
	RenderCache(const vk::raii::Device& device,
	            const vk::raii::PhysicalDevice& physicalDevice,
	            std::shared_ptr<const BuiltInRenderData> renderDefaults = {},
	            vk::ExternalMemoryHandleTypeFlagBits externalMemoryHandleType = {});
	~RenderCache();

	/**
	 * @brief Sets the LightingCache (light SSBO storage) for this cache.
	 *
	 * Must be called before any UpdateLighting() calls.
	 *
	 * @param lightingCache  Fully constructed LightingCache (moved in).
	 */
	void SetLightingCache(std::unique_ptr<LightingCache> lightingCache);

	/**
	 * @brief Switches the lighting SSBO storage strategy.
	 *
	 * Forwards to the attached LightingCache, recreating its arrays and
	 * re-uploading the retained light vectors. The caller must drain in-flight
	 * frames and synchronize any accelerator consumer before switching.
	 *
	 * @param mode  Target storage mode for all four light SSBOs.
	 */
	void SetLightingStorageMode(StorageBufferMode mode);


	// --- Non-copyable, movable ---
	RenderCache(const RenderCache&) = delete;
	RenderCache& operator=(const RenderCache&) = delete;
	RenderCache(RenderCache&&) noexcept = default;
	RenderCache& operator=(RenderCache&&) noexcept = default;

	/**
	 * @brief Returns (or lazily creates) the Image for a named attachment.
	 *
	 * If the attachment does not exist, it is created at the given extent.
	 * If it already exists, the extent parameter is ignored and the existing
	 * attachment is returned unchanged. Call CleanScreenSpace() first to
	 * force re-creation at a new extent.
	 *
	 * Newly created images start in ImageState::Undefined.
	 *
	 * @param name   Attachment identifier.
	 * @param extent Image dimensions for lazy creation.
	 * @return Non-owning reference to the attachment image.
	 */
	Image& GetAttachment(AttachmentName name, vk::Extent2D extent);

	/** @brief Complete image declarations and attachment bindings for one compiled scene. */
	struct ResourcePlan
	{
		std::unordered_map<std::string, GraphOutputTag> tags;
		std::unordered_map<std::string, AttachmentName> aliases;
		std::unordered_map<AttachmentName, std::string> attachments;

		void Alias(AttachmentName attachment, std::string key);
	};

	/// Replaces screen images and their declarations together after validating a candidate graph.
	void InstallResourcePlan(ResourcePlan plan);

	/**
	 * @brief Records one output port's resource plan.
	 *
	 * The tag is the only source of format, usage, extent policy and layer
	 * policy; `ConfigFor` is not consulted for a planned resource. Planning does
	 * not allocate: the image is created on the first GetResource() at the
	 * current extent, so a resize does not recompile the graph.
	 *
	 * @param key  "node/port" identity, see ResourceKey().
	 * @param tag  Output tag the port was declared with.
	 */
	void PlanResource(std::string key, GraphOutputTag tag);


	/// @brief True when a resource with this key has been planned.
	bool HasResource(std::string_view key) const;

	/// @brief Returns the created image for a key, or nullptr when not created yet.
	Image* FindPlannedResource(std::string_view key);

	/**
	 * @brief Returns (or lazily creates) the image for a planned key.
	 * @throws std::invalid_argument when the key is unplanned or logical.
	 */
	Image& GetResource(std::string_view key, vk::Extent2D extent);

	/// @brief Returns the tag a key was planned with, or nullptr when absent.
	const GraphOutputTag* GetResourceTag(std::string_view key) const;

	/**
	 * @brief Stage 1 bridge: make an AttachmentName return this planned resource.
	 *
	 * The overlay graph and the legacy attachment accessors keep working while
	 * the scene graph is port-keyed. Removed when Stage 3 replaces the overlay's
	 * AttachmentName sockets.
	 */
	void AliasResourceToAttachment(AttachmentName name, std::string key);

	// --- Per-light shadow resources (lazily created) ---

	/// Maximum number of shadow-casting lights (array layers in the intensity image).
	static constexpr uint32_t MAX_SHADOW_LAYERS = 4;

	// --- Mesh GPU resources (refcounted, copy on write) ---

	/**
	 * @brief Returns the cached MeshGPU for an object, or nullptr.
	 *
	 * Read-only lookup - does NOT create and does not copy the table.
	 *
	 * @param objectId Unique object ID of the mesh.
	 * @return Non-owning pointer, or nullptr if not found. It stays valid only
	 *         until the mesh table is next written, so a frame that draws from
	 *         it must also hold Meshes() until the GPU is done with it.
	 */
	const MeshGPU* GetMeshGPU(int objectId) const;

	/**
	 * @brief Returns the live mesh table, so a frame can keep it alive.
	 *
	 * Only the pointer is copied, never the table. Writes install a new table
	 * rather than mutating this one, so a caller holding it keeps seeing exactly
	 * the meshes that were there when it asked.
	 *
	 * @return The live table; never null.
	 */
	std::shared_ptr<const MeshTable> Meshes() const;

	/**
	 * @brief Returns (or lazily creates) the shadow intensity image array.
	 *
	 * A single 2D_ARRAY image (R8_UNORM, MAX_SHADOW_LAYERS layers) shared
	 * by all shadow-casting point lights.  Each light gets a unique layer
	 * index via GetShadowIntensityLayer().
	 *
	 * @param extent Image dimensions (should match the current render extent).
	 * @return Non-owning reference to the layered intensity Image.
	 */
	Image& GetShadowIntensityArray(vk::Extent2D extent);

	/**
	 * @brief Returns the layer index for a light's shadow intensity.
	 *
	 * Before the first UpdateLighting(), standalone pass contexts may lazily
	 * allocate the lowest free layer. After a lighting upload, this is lookup-only:
	 * non-casters and overflow lights must stay unshadowed even with free slots.
	 *
	 * A scene may hold more shadow-casting lights than there are layers. Lights
	 * UpdateLighting() could not give a layer to (their SSBO @c shadowMapIndex is
	 * @c -1, so the shader applies no shadow) have no layer here either, and this
	 * returns @c std::nullopt - that is a normal user state, not an error.
	 *
	 * @param lightUID Unique identifier of the light (int).
	 * @param extent   Image dimensions (must match GetShadowIntensityArray's extent).
	 * @return Layer index (0 … MAX_SHADOW_LAYERS-1), or @c std::nullopt if the light
	 *         has none.
	 */
	std::optional<uint32_t> GetShadowIntensityLayer(int lightUID, vk::Extent2D extent);

	/**
	 * @brief Returns the shadow intensity layer index for a light (lookup only, no allocation).
	 *
	 * @param lightUID Unique identifier of the light (int).
	 * @return Layer index, or @c std::nullopt if the light has no layer.
	 */
	std::optional<uint32_t> GetShadowIntensityLayerIndex(int lightUID) const;

	/**
	 * @brief Returns all light UIDs that currently have LightGPU entries.
	 *
	 * @return Vector of light UID integers.
	 */
	std::vector<int> GetShadowMapUIDs() const;

	/**
	 * @brief Returns the shadow intensity array image, or nullptr if not yet created.
	 *
	 * @return Non-owning pointer, or nullptr.
	 */
	Image* GetShadowIntensityArray() const;

	/**
	 * @brief Removes all per-light shadow resources for the given light.
	 *
	 * Recycles the intensity layer index and clears shadow maps
	 * within the LightGPU for this lightUID.
	 * Safe to call for lights that have no resources yet.
	 *
	 * @param lightUID Unique identifier of the point light (int).
	 */
	void RemoveLight(int lightUID);

	// --- Per-light GPU resources (registration/query) ---

	/**
	 * @brief Register a LightGPU into the cache.
	 * Takes ownership via move semantics.  Overwrites any existing
	 * entry for the same lightUID.
	 * @param lightUID Unique light identifier.
	 * @param lightGPU Constructed LightGPU to cache (moved in).
	 */
	void UseLightGPU(int lightUID, LightGPU lightGPU);

	/**
	 * @brief Returns the cached LightGPU for a light UID, or nullptr.
	 * @param lightUID Unique light identifier.
	 * @return Non-owning pointer, or nullptr if not found.
	 */
	LightGPU* GetLightGPU(int lightUID);

	/** @brief const overload of GetLightGPU(). */
	const LightGPU* GetLightGPU(int lightUID) const;

	/**
	 * @brief Removes the cached LightGPU for a given light UID.
	 * Safe to call for lights with no GPU resources yet.
	 * @param lightUID Light UID to remove.
	 */
	void RemoveLightGPU(int lightUID);

	/** @brief const overload of GetAttachment() - returns existing only, throws if missing. */
	const Image& GetAttachment(AttachmentName name) const;

	/**
	 * @brief Checks whether the specified attachment has been created.
	 *
	 * @param name Attachment identifier.
	 * @return true if the attachment exists.
	 */
	bool HasAttachment(AttachmentName name) const;

	/**
	 * @brief Full teardown of ALL cached resources.
	 *
	 * Clears every attachment, shadow cubemap, shadow intensity entry, and
	 * pooled external-memory buffer. Equivalent to a fresh RenderCache. The
	 * external pool drops its entries and their allocations; the next
	 * AcquireExternalBuffer() starts a new generation.
	 *
	 * @note Call on application shutdown or when the device is lost.
	 * @note The caller must have drained the graphics queue and synchronized any
	 *       accelerator consumer first - the entries own vk::raii resources and
	 *       external handles.
	 */
	void Clean();

	/**
	 * @brief Drops project meshes, lights, environments, shader pipelines and
	 *        the shadow bookkeeping derived from them.
	 *
	 * Called when the scene is replaced. The caches are keyed by object UID and
	 * UIDs are restored from the project file (the pool restores its saved keys), so
	 * an entry left behind shadows whatever returns under the same id: load
	 * project A, then project B, and B draws A's geometry, shadow maps and
	 * cubemaps while B's own properties are displayed correctly beside them.
	 *
	 * Project pipeline UIDs and versions may also repeat across files. Built-in
	 * pass pipelines live in PassFactory and survive. Screen-space attachments
	 * and the LightingCache survive; attachments are recreated at the live extent.
	 *
	 * @note The caller must have drained the device first - the entries own
	 *       vk::raii resources.
	 */
	void RemoveSceneResources();

	/**
	 * @brief Removes the cached MeshGPU for a given object ID.
	 *
	 * Safe to call for objects with no MeshGPU yet: the table is copied only
	 * when the entry is actually there. The entry itself lives on in any table a
	 * submitted frame still holds.
	 *
	 * @param objectId Object ID to remove.
	 */
	void RemoveMeshGPU(int objectId);

	/**
	 * @brief Register a previously-constructed MeshGPU into the cache.
	 *
	 * Takes ownership via move semantics and installs a fresh table (the old one
	 * is left untouched for whoever still holds it), so it overwrites any
	 * existing entry for the same objectId.
	 *
	 * @param objectId  Unique object identifier.
	 * @param meshGPU   Constructed MeshGPU to cache (moved in). Never written
	 *                  after it enters the table.
	 */
	void UseMeshGPU(int objectId, MeshGPU meshGPU);

	// --- Environment GPU resources (refcounted, copy on write) ---

	/**
	 * @brief Register a previously-constructed EnvironmentGPU into the cache.
	 *
	 * Takes ownership via move semantics and installs a fresh table, so it
	 * overwrites any existing entry for the same envId while leaving the
	 * replaced cubemaps alive for any frame that still holds the old table.
	 *
	 * @param envId   Unique environment identifier.
	 * @param envGPU  Constructed EnvironmentGPU to cache (moved in). Never
	 *                written after it enters the table.
	 */
	void UseEnvironmentGPU(int envId, EnvironmentGPU envGPU);

	/**
	 * @brief Returns the cached EnvironmentGPU for an environment, or nullptr.
	 *
	 * Read-only lookup - does NOT create and does not copy the table.
	 *
	 * @param envId Unique object ID of the environment.
	 * @return Non-owning pointer, or nullptr if not yet created. It stays valid
	 *         only until the environment table is next written, so a frame that
	 *         draws from it must also hold Environments() until the GPU is done
	 *         with it.
	 */
	const EnvironmentGPU* GetEnvironmentGPU(int envId) const;

	/** @brief Returns the live environment table; never null. @see Meshes(). */
	std::shared_ptr<const EnvironmentTable> Environments() const;

	/**
	 * @brief Returns (or lazily creates) the fallback environment cube.
	 *
	 * A 1x1x6 black cube with sampled and transfer-dst usage. It serves IBL
	 * bindings when a frame publishes no environment and starts in
	 * ImageState::Undefined; the graph clears and transitions it when sampled.
	 */
	Texture& GetFallbackEnvironmentCube();

	// --- External-memory buffer pool ---

	/**
	 * @brief Non-owning lease on one pooled external-memory buffer.
	 *
	 * The lease identifies the exact allocation by @c generation. Split-phase
	 * consumers acquire their leases during render-thread frame preparation and
	 * rely on the pool invariant that an acquired entry must not be recreated or
	 * cleared until that frame's recording completes.
	 */
	struct ExternalBufferLease
	{
		Buffer* buffer = nullptr;
		bridge::ExternalMemoryView view;
		vk::DeviceSize size = 0;
		vk::ExternalMemoryHandleTypeFlagBits handleType = {};
		bool hostVisible = false;
		std::uint64_t generation = 0;

		explicit operator bool() const noexcept { return buffer != nullptr; }
	};

	/**
	 * @brief Returns (creating or recreating as needed) a pooled external buffer.
	 *
	 * The pool key is @p key; byte size, memory mode and (for device-external
	 * entries) handle type are keyed metadata. A change to any of them recreates
	 * the buffer and advances its generation, dropping the previous allocation.
	 *
	 * Host-visible entries are permanently mapped, coherent @c CPUBuffer
	 * instances with transfer-source/transfer-destination usage and expose an
	 * @c ExternalMemoryKind::HostPointer view whose handle is the stable mapped
	 * address. Device-external entries are device-local @c InteropBuffer
	 * instances exported with @p handleType and expose an
	 * @c ExternalMemoryKind::OpaqueHandle view.
	 *
	 * Entries acquired during render-thread frame preparation must not be
	 * recreated or cleared until that frame's recording completes.
	 *
	 * @pre No in-flight GPU or accelerator work still references an entry being
	 *      recreated; the renderer drains the frame slot before recording.
	 *
	 * @param key         Role/name key (for example "NeuralPass::Input").
	 * @param size        Required size in bytes; must be non-zero.
	 * @param hostVisible True for host-visible mapped memory, false for
	 *                    device-local exported memory.
	 * @param handleType  External-memory handle type for device-external
	 *                    entries; required when @p hostVisible is false and
	 *                    ignored otherwise.
	 * @param debugName   Optional debug name for a newly created buffer.
	 * @return Non-owning lease to the live entry.
	 */
	ExternalBufferLease AcquireExternalBuffer(std::string_view key,
	                                          vk::DeviceSize size,
	                                          bool hostVisible,
	                                          vk::ExternalMemoryHandleTypeFlagBits handleType,
	                                          const char* debugName);

	/**
	 * @brief Convenience accessor returning the pooled buffer itself.
	 *
	 * Same behavior as AcquireExternalBuffer(); obtain the matching view and
	 * generation with ExternalBufferView()/ExternalBufferGeneration().
	 */
	Buffer& GetExternalBuffer(std::string_view key,
	                          vk::DeviceSize size,
	                          bool hostVisible,
	                          vk::ExternalMemoryHandleTypeFlagBits handleType,
	                          const char* debugName);

	/**
	 * @brief Returns the external-memory view of the live entry for @p key.
	 * @throws std::out_of_range when no pooled entry exists for @p key.
	 */
	bridge::ExternalMemoryView ExternalBufferView(std::string_view key) const;

	/** @brief Returns the generation of the live entry for @p key, or 0 when absent. */
	std::uint64_t ExternalBufferGeneration(std::string_view key) const;

	/** @brief Returns the live entry for @p key without creating it, or an empty lease. */
	ExternalBufferLease FindExternalBuffer(std::string_view key) const;

	/** @brief True when @p key names a live entry with exactly @p generation. */
	bool IsExternalBufferCurrent(std::string_view key, std::uint64_t generation) const;

	/**
	 * @brief Removes the cached EnvironmentGPU for a given env ID.
	 *
	 * Safe to call for environments with no GPU resources yet: the table is
	 * copied only when the entry is actually there. The cubemaps live on in any
	 * table a submitted frame still holds.
	 *
	 * @param envId Environment object ID to remove.
	 */
	void RemoveEnvironmentGPU(int envId);

	// --- Pipeline cache ---

	/**
	 * @brief Returns the cross-frame pipeline cache.
	 *
	 * Pipelines are keyed by shader UID (int) — created lazily via
	 * UsePipeline and queried via GetPipeline.
	 *
	 * @return Reference to the internal PipelineCache.
	 */
	PipelineCache& GetPipelineCache();

	/**
	 * @brief Returns a cached pipeline by shader UID, or nullptr.
	 *
	 * Read-only lookup — does NOT create.
	 *
	 * @param uid Unique shader/object identifier for the pipeline.
	 * @return Non-owning pointer, or nullptr if not found.
	 */
	Pipeline* GetPipeline(int uid);

	/**
	 * @brief Version-aware pipeline lookup.
	 *
	 * Returns nullptr if the entry is not found or the version does not match.
	 *
	 * @param uid     Unique shader/object identifier.
	 * @param version Expected version of the pipeline.
	 * @return Non-owning pointer, or nullptr if missing/stale.
	 */
	Pipeline* GetPipeline(int uid, int version);

	/**
	 * @brief Register a previously-constructed Pipeline into the cache.
	 *
	 * Takes ownership via move semantics.  Overwrites any existing
	 * entry for the same uid.
	 *
	 * @param uid      Unique shader/object identifier.
	 * @param pipeline Fully constructed Pipeline to cache (moved in).
	 */
	void UsePipeline(int uid, Pipeline pipeline);

	/**
	 * @brief Register a pipeline with version tracking.
	 *
	 * Takes ownership via move semantics.  Overwrites any existing
	 * entry for the same uid.
	 *
	 * @param uid      Unique shader/object identifier.
	 * @param pipeline Fully constructed Pipeline to cache (moved in).
	 * @param version  Shader version to associate with the pipeline.
	 */
	void UsePipeline(int uid, Pipeline pipeline, int version);

	/**
	 * @brief Removes the cached Pipeline for a given UID.
	 * Safe to call for UIDs with no pipeline yet.
	 * @param uid Shader/object UID to remove.
	 */
	void RemovePipeline(int uid);

	// --- Lighting GPU resources (SSBO owner) ---

	/**
	 * @brief Returns the cached LightingCache, or nullptr if not yet initialized.
	 * @return Non-owning pointer, or nullptr.
	 */
	LightingCache* GetLightingCache();

	/** @brief const overload of GetLightingCache(). */
	const LightingCache* GetLightingCache() const;

	/**
	 * @brief Updates the point / sun / spot light SSBOs from a variant dict.
	 *
	 * Separates entries by type, sorts by UID, assigns shadow map indices,
	 * and uploads to LightingCache.  Point and spot lights share the
	 * cubemap shadow atlas.  Maintains internal uid→SSBO-index and
	 * uid→shadow-index maps for later per-light updates.
	 * Eligible casters retain their layers; new casters fill free slots by UID.
	 *
	 * @param lightDict Visible light uploads with shadow eligibility outside the SSBO data.
	 */
	void UpdateLighting(const std::unordered_map<int, LightUpload>& lightDict);

	/**
	 * @brief True when UpdateLighting(lightDict) would replace an existing light SSBO.
	 *
	 * A kind grows when its count exceeds the SSBO's capacity, and ArrayBuffer
	 * only resizes on growth - so that is the only path that destroys a buffer.
	 * A kind whose capacity is still zero has no buffer to destroy: its first
	 * allocation replaces nothing.
	 *
	 * Read-only: it partitions @a lightDict exactly as UpdateLighting does and
	 * compares the per-kind counts against the live SSBO state, so it answers
	 * for the same upload the full rebuild would perform.
	 *
	 * @param lightDict Visible light uploads with shadow eligibility outside the SSBO data.
	 * @return true if the rebuild would resize (and so free) at least one SSBO.
	 */
	bool UpdateLightingReallocates(const std::unordered_map<int, LightUpload>& lightDict) const;

	/**
	 * @brief Updates a single light in the SSBO without rebuilding the array.
	 *
	 * Looks up @a lightUID in the internal uid -> index maps, restores the
	 * light's shadowMapIndex, and writes the entry.  No-op if the uid is not
	 * found (a light added after the last full rebuild - call UpdateLighting
	 * first).
	 *
	 * @param lightUID  Unique light identifier.
	 * @param light     Variant containing the updated GPU struct.
	 */
	void UpdateLight(int lightUID,
	                 const std::variant<PointLightStruct, SunLightStruct, AreaLightStruct, SpotLightStruct>& light);

	/**
	 * @brief Returns the shadow map index for a light UID.
	 *
	 * Looks up the UID in the shadow index map populated by
	 * UpdateLighting(variant).  Returns 0 if the UID is not found.
	 *
	 * @param lightUID  Unique light identifier.
	 * @return Shadow map index (0-based), or 0 if not found.
	 */
	uint32_t GetShadowIndex(int lightUID) const;

	// --- Shared camera UBO (owned) ---

	/**
	 * @brief Uploads this frame's camera matrices into the shared camera UBO.
	 *
	 * The one writer of the camera buffer: called once per frame before the
	 * graph executes, so every pass that reads it sees the same camera
	 * regardless of pass order. Takes matrices rather than a Camera so this
	 * layer stays free of scene types.
	 *
	 * @param proj  Projection matrix (already Y-flipped for Vulkan NDC).
	 * @param view  View matrix.
	 */
	void UpdateCamera(const glm::mat4& proj, const glm::mat4& view);

	/**
	 * @brief The shared camera UBO. Always present; check IsValid() before reading.
	 */
	CameraGPU& GetCameraGPU() { return *rc_cameraGPU; }

	/** @brief const overload of GetCameraGPU(). */
	const CameraGPU& GetCameraGPU() const { return *rc_cameraGPU; }

	// --- Debug overlay geometry (owned) ---

	/**
	 * @brief Uploads this frame's debug geometry, if it changed since last frame.
	 *
	 * Cheap when nothing moved: the list's revision is compared against what
	 * the frame's slot already holds and an unchanged list copies nothing.
	 *
	 * @param frameIndex  Frame-in-flight index being recorded.
	 * @param list        Flattened debug geometry.
	 */
	void UpdateDebugDraw(uint32_t frameIndex, const DebugDrawList& list);

	/** @brief The debug overlay's per-frame buffers, as DebugPass reads them. */
	DebugCache& GetDebugCache() { return *rc_debugCache; }

	/** @brief const overload of GetDebugCache(). */
	const DebugCache& GetDebugCache() const { return *rc_debugCache; }

	// --- Transform gizmo guide geometry (owned) ---

	/**
	 * @brief Uploads this frame's gizmo guide geometry.
	 *
	 * Unconditional: GizmoDrawList carries no revision, because a live gesture
	 * rebuilds its geometry on every cursor and camera change and the payload
	 * is a few dozen segments at peak.
	 *
	 * @param frameIndex  Frame-in-flight index being recorded.
	 * @param list        Guide geometry.
	 */
	void UpdateGizmoDraw(uint32_t frameIndex, const GizmoDrawList& list);

	/** @brief The gizmo overlay's per-frame buffers, as GizmoPass reads them. */
	GizmoCache& GetGizmoCache() { return *rc_gizmoCache; }

	/** @brief const overload of GetGizmoCache(). */
	const GizmoCache& GetGizmoCache() const { return *rc_gizmoCache; }

	/**
	 * @brief Clear screen-space attachments (G-Buffer), shadow intensities and
	 *        pooled external-memory buffers.
	 *
	 * Shadow cubemaps survive (they retain their fixed resolution); the
	 * discarded attachments are re-created lazily on the next frame. The
	 * external-memory pool is cleared so a new extent allocates matching
	 * buffers.
	 *
	 * @note Call on swapchain resize.
	 * @note The caller must have drained in-flight frames and synchronized any
	 *       accelerator consumer first, because the cleared entries own
	 *       vk::raii resources and external handles.
	 */
	void CleanScreenSpace();

private:
	std::shared_ptr<const BuiltInRenderData> m_renderDefaults;
	std::unordered_map<int, std::shared_ptr<const ShaderGPU>> m_shaders;
	std::unordered_map<std::string, std::shared_ptr<const ShaderGPU>> m_defaultShaders;
	uint64_t m_shaderGeneration = 0;

	/** @brief Configuration record for each attachment type. */
	struct AttachmentConfig
	{
		vk::Format format;
		vk::ImageUsageFlags usage;
		Image::ImageType imageType;
	};

	/** @brief Returns the preconfigured format, usage, and type for a named attachment. */
	static AttachmentConfig ConfigFor(AttachmentName name);

	/** @brief Creates a single attachment at the given extent and inserts it into the map. */
	void createAttachment(AttachmentName name, vk::Extent2D extent);

	/** @brief Creates a planned resource image at the given extent and inserts it. */
	Image& createResource(const std::string& key, vk::Extent2D extent);

	/** @brief One pooled external-memory allocation and its keyed metadata. */
	struct ExternalBufferEntry
	{
		std::unique_ptr<Buffer> buffer;
		bridge::ExternalMemoryView view;
		vk::DeviceSize size = 0;
		vk::ExternalMemoryHandleTypeFlagBits handleType = {};
		bool hostVisible = false;
		std::uint64_t generation = 0;
	};

	// --- References (non-owning) ---
	const vk::raii::Device* rc_device;
	const vk::raii::PhysicalDevice* rc_physicalDevice;

	// --- State ---
	std::unordered_map<AttachmentName, Image> rc_attachments;

	std::unique_ptr<Image> rc_shadowIntensityArray;

	ResourcePlan rc_graphPlan;
	std::unordered_map<std::string, Image> rc_resources;

	// --- Per-mesh GPU resources (key = object UID as int) ---
	// Copy on write: a write installs a new table instead of mutating this one,
	// so a frame holding the old table keeps its meshes alive while it draws.
	std::shared_ptr<const MeshTable> rc_meshGPUs = std::make_shared<const MeshTable>();

	// --- Per-environment GPU resources (key = environment UID as int) ---
	// Copy on write, for the same reason: a regenerated environment replaces the
	// table entry without destroying cubemaps a submitted frame still samples.
	std::shared_ptr<const EnvironmentTable> rc_environmentGPUs = std::make_shared<const EnvironmentTable>();

	// --- Fallback environment cube (lazy, serves Environment data-node fallback) ---
	std::unique_ptr<Texture> rc_fallbackEnvironmentCube;

	// --- Per-light GPU resources (key = light UID as int) ---
	std::unordered_map<int, LightGPU> rc_lightGPUs;

	// --- Pipeline cache (keyed by shader UID int) ---
	PipelineCache rc_pipelineCache;

	// --- Lighting SSBO storage (owned) ---
	std::unique_ptr<LightingCache> rc_lightingCache;
	vk::ExternalMemoryHandleTypeFlagBits rc_externalMemoryHandleType = {};
	StorageBufferMode rc_lightingStorageMode = StorageBufferMode::DeviceLocal;
	bool rc_lightingStorageModeConfigured = false;

	// --- Shared camera UBO (owned, created eagerly: every frame writes it) ---
	std::unique_ptr<CameraGPU> rc_cameraGPU;

	// --- Debug overlay geometry (owned; allocates nothing until first Update) ---
	std::unique_ptr<DebugCache> rc_debugCache;

	// --- Gizmo guide geometry (owned; allocates nothing until first Update) ---
	std::unique_ptr<GizmoCache> rc_gizmoCache;

	// --- Pooled external-memory buffers (keyed by role/name) ---
	std::unordered_map<std::string, ExternalBufferEntry> rc_externalBuffers;
	std::uint64_t rc_nextExternalBufferGeneration = 0;

	// --- Light UID → SSBO index / shadow index maps (populated by UpdateLighting) ---
	std::unordered_map<int, uint32_t> rc_uidToSSBOIdx;     ///< uid → SSBO element index
	std::unordered_map<int, uint32_t> rc_uidToShadowLayer; ///< uid → shadow intensity layer
	bool rc_hasLightingAssignments = false;

};

/**
 * @brief Converts an AttachmentName to its string representation.
 * @param name Attachment identifier.
 * @return String name (e.g., "Position", "Normal", "Depth").
 */
const char* AttachmentNameToString(AttachmentName name);

} // namespace neurus
